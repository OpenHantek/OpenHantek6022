// SPDX-License-Identifier: GPL-2.0-or-later

#include <QCoreApplication>
#include <QDebug>
#include <QList>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>
#include <memory>
#include <vector>

#include "scopedevice.h"

#include "hantekdso/dsomodel.h"
#include "hantekprotocol/controlStructs.h"
#include "hantekprotocol/controlcode.h"
#include "models/modelDEMO.h"

// Returns a constant QString with a short description of the given error code,
// this description is intended for displaying to the end user and will be
// in the language set by libusb_setlocale().
// Supported languages:
// libusb-1.0.21 (Win):    "en", "nl", "fr", "ru"
// libusb-1.0.22 (Linux):  "en", "nl", "fr", "ru"
// libusb-1.0.23 (MacOSX): "en", "nl", "fr", "ru", "de", "hu"
const QString libUsbErrorString( int error ) { return QString( libusb_strerror( libusb_error( error ) ) ); }


UniqueUSBid ScopeDevice::computeUSBdeviceID( libusb_device *device ) {
    // Returns a 64-bit value that uniquely identifies a device on the bus
    // bus/ports define a constant plug position
    // VID/FW changes with FW upload
    // bpppppppVVVVFFFF
    //             ^^^^-- Firmware version (16bit)(can change after upload of new FW over old FW)
    //         ^^^^------ Vendor ID (16 bit)(changes with FW upload to device w/o FW)
    //  ^^^^^^^---------- USB ports tree (as shown by "lsusb -t"), max 7 ports, port = 1..15, 0 = none
    // ^----------------- USB bus, bus = 1..15

    // Get device descriptor
    struct libusb_device_descriptor descriptor;
    libusb_get_device_descriptor( device, &descriptor );
    // collect values and arrange them
    UniqueUSBid uid = libusb_get_bus_number( device ) & 0x0F; // typically no more than 15 busses
    const int treeSize = 7;                                   // port tree max size is 7
    uint8_t ports[ treeSize ];
    int nPorts = libusb_get_port_numbers( device, ports, sizeof( ports ) );
    for ( int iii = 0; iii < treeSize; ++iii ) {
        uid <<= 4;
        if ( iii < nPorts )
            uid |= ports[ iii ] & 0x0F;
    }
    uid <<= 16;
    uid |= descriptor.idVendor;
    uid <<= 16;
    uid |= descriptor.bcdDevice;
    return uid;
}


ScopeDevice::ScopeDevice( DSOModel *model, libusb_device *device, libusb_context *context, unsigned findIteration,
                          int verboseLevel )
    : model( model ), device( device ), context( context ), findIteration( findIteration ), verboseLevel( verboseLevel ),
      uniqueUSBdeviceID( computeUSBdeviceID( device ) ) {
    libusb_ref_device( device );
    libusb_get_device_descriptor( device, &descriptor );
}


ScopeDevice::ScopeDevice( int verboseLevel )
    : model( new ModelDEMO ), device( nullptr ), verboseLevel( verboseLevel ), uniqueUSBdeviceID( 0 ), realHW( false ) {}


bool ScopeDevice::connectDevice( QString &errorMessage ) {
    if ( isDemoDevice() )
        return true;
    if ( !device ) {
        errorMessage = QCoreApplication::translate( "ScopeDevice", "Couldn't open device: device is no longer available" );
        return false;
    }
    if ( needsFirmware() )
        return false;
    if ( isConnected() )
        return true;

    // Open device
    int errorCode = libusb_open( device, &( handle ) );
    if ( errorCode != LIBUSB_SUCCESS ) {
        handle = nullptr;
        errorMessage =
            QCoreApplication::translate( "ScopeDevice", "Couldn't open device: %1" ).arg( libUsbErrorString( errorCode ) );
            qDebug() << "  Couldn't open device: " << libUsbErrorString( errorCode );
        return false;
    }
    serialNumber = readUSBdescriptor( handle, descriptor.iSerialNumber );
    // Find and claim interface
    errorCode = LIBUSB_ERROR_NOT_FOUND;
    libusb_config_descriptor *configDescriptor;
    libusb_get_config_descriptor( device, 0, &configDescriptor );
    for ( int interfaceIndex = 0; interfaceIndex < int( configDescriptor->bNumInterfaces ); ++interfaceIndex ) {
        const libusb_interface *pInterface = &configDescriptor->interface[ interfaceIndex ];
        if ( pInterface->num_altsetting < 1 )
            continue;

        const libusb_interface_descriptor *interfaceDescriptor = &pInterface->altsetting[ 0 ];
        if ( interfaceDescriptor->bInterfaceClass == LIBUSB_CLASS_VENDOR_SPEC && interfaceDescriptor->bInterfaceSubClass == 0 &&
             interfaceDescriptor->bInterfaceProtocol == 0 ) {
            errorCode = claimInterface( interfaceDescriptor );
            break;
        }
    }

    libusb_free_config_descriptor( configDescriptor );

    if ( errorCode != LIBUSB_SUCCESS ) {
        errorMessage = QString( "%1 (%2:%3)" )
                           .arg( libUsbErrorString( errorCode ) )
                           .arg( libusb_get_bus_number( device ), 3, 10, QLatin1Char( '0' ) )
                           .arg( libusb_get_device_address( device ), 3, 10, QLatin1Char( '0' ) );
        return false;
    }
    disconnected = false;
    return true;
}


ScopeDevice::~ScopeDevice() {
    disconnectFromDevice( true );
    if ( device != nullptr )
        libusb_unref_device( device );
    device = nullptr;
}


int ScopeDevice::claimInterface( const libusb_interface_descriptor *interfaceDescriptor ) {
    int errorCode = libusb_claim_interface( handle, interfaceDescriptor->bInterfaceNumber );
    if ( errorCode < 0 )
        return errorCode;

    nInterface = interfaceDescriptor->bInterfaceNumber;

    // Check the maximum endpoint packet size
    const libusb_endpoint_descriptor *endpointDescriptor;
    outPacketLength = 0;
    inPacketLength = 0;
    for ( int endpoint = 0; endpoint < interfaceDescriptor->bNumEndpoints; ++endpoint ) {
        endpointDescriptor = &( interfaceDescriptor->endpoint[ endpoint ] );
        if ( endpointDescriptor->bEndpointAddress == HANTEK_EP_OUT ) {
            outPacketLength = endpointDescriptor->wMaxPacketSize;
        } else if ( endpointDescriptor->bEndpointAddress == HANTEK_EP_IN ) {
            inPacketLength = endpointDescriptor->wMaxPacketSize;
        }
    }
    return LIBUSB_SUCCESS;
}


void ScopeDevice::disconnectFromDevice( bool expected ) {
    expectedDisconnect |= expected;
    if ( disconnected && !handle )
        return;

    disconnected = true;
    if ( !device )
        return;

    if ( handle ) {
        // Release claimed interface
        if ( nInterface != -1 )
            libusb_release_interface( handle, nInterface );
        nInterface = -1;

        // Close device handle
        libusb_close( handle );
    }
    handle = nullptr;

    emit deviceDisconnected( expectedDisconnect );
}


bool ScopeDevice::isConnected() { return isDemoDevice() || ( !disconnected && handle != nullptr ); }


bool ScopeDevice::needsFirmware() {
    return descriptor.idProduct != model->productID || descriptor.idVendor != model->vendorID ||
           descriptor.bcdDevice < model->firmwareVersion;
}


int ScopeDevice::bulkTransfer( unsigned char endpoint, const unsigned char *data, unsigned int length, int attempts,
                               unsigned int timeout ) {
    std::lock_guard< std::mutex > locker( usbLock );
    if ( !handle )
        return LIBUSB_ERROR_NO_DEVICE;

    int errorCode = LIBUSB_ERROR_TIMEOUT;
    int transferred = 0;
    for ( int attempt = 0; ( attempt < attempts || attempts == -1 ) && errorCode == LIBUSB_ERROR_TIMEOUT; ++attempt )
        errorCode =
            libusb_bulk_transfer( handle, endpoint, const_cast< unsigned char * >( data ), int( length ), &transferred, timeout );

    if ( errorCode == LIBUSB_ERROR_NO_DEVICE )
        disconnectFromDevice();
    if ( errorCode < 0 )
        return errorCode;
    else
        return transferred;
}


// Queued asynchronous bulk reads for the normal (non-roll) path.
//
// A single big bulk transfer can leave the FX2 FIFO without an IN token now
// and then, so samples are lost at packet boundaries (OpenHantek6022 issue
// #485). Keeping a pool of small transfers in flight keeps the endpoint fed.
// anarsoul measured with 64 x 2 KB queued that the later gaps disappear; the
// first 4 KB after a start are lost anyway and are dropped by the caller, so
// the transfers are sent after the start command and the head of the block is
// not treated specially here. How much this helps depends on the host
// controller: on the xHCI controller used for the measurements below the one
// big transfer was already clean at 30 MB/s.
//
// Set OH6022_QUEUED_BULK_READS=0 to fall back to one big transfer.
static bool queuedBulkReadsEnabled() {
    static const bool enabled = qEnvironmentVariableIsSet( "OH6022_QUEUED_BULK_READS" )
                                    ? qEnvironmentVariableIntValue( "OH6022_QUEUED_BULK_READS" ) != 0
                                    : true;
    return enabled;
}

namespace {

constexpr unsigned ASYNC_READ_CHUNK = 2048;     ///< Bytes per queued transfer
constexpr unsigned ASYNC_READ_TRANSFERS = 64;   ///< Maximum transfers in flight

struct AsyncReadState;

struct AsyncReadChunk {
    libusb_transfer *transfer = nullptr;
    unsigned char *buffer = nullptr;
    AsyncReadState *state = nullptr;
    size_t sequence = 0;      ///< Position of this chunk in the block
    unsigned actualLength = 0;
    bool inFlight = false;
    bool ready = false;       ///< Completed, waiting to be copied in order
};

struct AsyncReadState {
    libusb_device_handle *handle = nullptr;
    unsigned char *data = nullptr;
    size_t length = 0;
    size_t received = 0;
    size_t nextSequence = 0; ///< Next chunk number to submit
    size_t nextCopy = 0;     ///< Next chunk number to copy to the block
    size_t totalChunks = 0;  ///< Chunks needed for the whole block
    unsigned inFlight = 0;
    int error = 0;
    bool cancelling = false;
    AsyncReadChunk *chunks = nullptr;
    size_t chunkCount = 0;
};

struct LibusbTransferDeleter {
    void operator()( libusb_transfer *transfer ) const { libusb_free_transfer( transfer ); }
};

struct AsyncReadContext {
    AsyncReadState state;
    std::vector< AsyncReadChunk > chunks;
    std::vector< unsigned char > buffers;
    std::vector< std::unique_ptr< libusb_transfer, LibusbTransferDeleter > > transfers;
};

void LIBUSB_CALL asyncReadCallback( libusb_transfer *transfer );

int transferStatusToError( libusb_transfer_status status ) {
    switch ( status ) {
    case LIBUSB_TRANSFER_NO_DEVICE:
        return LIBUSB_ERROR_NO_DEVICE;
    case LIBUSB_TRANSFER_TIMED_OUT:
        return LIBUSB_ERROR_TIMEOUT;
    case LIBUSB_TRANSFER_OVERFLOW:
        return LIBUSB_ERROR_OVERFLOW;
    case LIBUSB_TRANSFER_STALL:
        return LIBUSB_ERROR_PIPE;
    case LIBUSB_TRANSFER_ERROR:
    case LIBUSB_TRANSFER_CANCELLED:
    case LIBUSB_TRANSFER_COMPLETED:
        break;
    }
    return LIBUSB_ERROR_IO;
}

void requestCancel( AsyncReadState *state ) {
    if ( state->cancelling )
        return;
    state->cancelling = true;
    for ( size_t i = 0; i < state->chunkCount; ++i ) {
        if ( state->chunks[ i ].inFlight )
            libusb_cancel_transfer( state->chunks[ i ].transfer );
    }
}

bool submitChunk( AsyncReadState *state, AsyncReadChunk *chunk ) {
    chunk->sequence = state->nextSequence++;
    chunk->ready = false;
    chunk->actualLength = 0;
    libusb_fill_bulk_transfer( chunk->transfer, state->handle, HANTEK_EP_IN, chunk->buffer, ASYNC_READ_CHUNK,
                               asyncReadCallback, chunk, 0 );
    chunk->inFlight = true;
    ++state->inFlight;
    int errorCode = libusb_submit_transfer( chunk->transfer );
    if ( errorCode < 0 ) {
        chunk->inFlight = false;
        --state->inFlight;
        --state->nextSequence;
        state->error = errorCode;
        requestCancel( state );
        return false;
    }
    return true;
}

void LIBUSB_CALL asyncReadCallback( libusb_transfer *transfer ) {
    auto *chunk = static_cast< AsyncReadChunk * >( transfer->user_data );
    AsyncReadState *state = chunk->state;

    chunk->inFlight = false;
    if ( state->inFlight > 0 )
        --state->inFlight;

    if ( state->cancelling )
        return;

    if ( transfer->status != LIBUSB_TRANSFER_COMPLETED || transfer->actual_length == 0 ) {
        state->error = transferStatusToError( transfer->status );
        requestCancel( state );
        return;
    }

    chunk->actualLength = transfer->actual_length;
    chunk->ready = true;

    // Copy finished chunks in submission order. Chunk n is always in slot
    // n % chunkCount because a slot is resubmitted only after its chunk was
    // copied, so a reordered completion cannot shift the block.
    while ( state->error == 0 && state->received < state->length ) {
        AsyncReadChunk &next = state->chunks[ state->nextCopy % state->chunkCount ];
        if ( !next.ready )
            break;
        const size_t room = state->length - state->received;
        const size_t bytes = next.actualLength < room ? size_t( next.actualLength ) : room;
        std::memcpy( state->data + state->received, next.buffer, bytes );
        state->received += bytes;
        next.ready = false;
        ++state->nextCopy;
        if ( state->received >= state->length )
            return;
        // Only read ahead while the block still needs data. Reading past the
        // end would leave transfers in flight that have to be cancelled and
        // drained at every block boundary.
        if ( state->nextSequence < state->totalChunks && !submitChunk( state, &next ) )
            return;
    }
}

} // namespace


int ScopeDevice::bulkReadAsync( unsigned char *data, unsigned length, unsigned &received ) {
    std::lock_guard< std::mutex > locker( usbLock );
    received = 0;
    if ( !handle || !context || disconnected )
        return LIBUSB_ERROR_NO_DEVICE;
    if ( length == 0 )
        return 0;
    if ( hasStopped() )
        return 0;

    const size_t chunksNeeded = ( size_t( length ) + ASYNC_READ_CHUNK - 1 ) / ASYNC_READ_CHUNK;
    const size_t chunkCount = std::min< size_t >( ASYNC_READ_TRANSFERS, std::max< size_t >( 1, chunksNeeded ) );

    std::unique_ptr< AsyncReadContext > contextData( new AsyncReadContext );
    AsyncReadState &state = contextData->state;
    contextData->chunks.resize( chunkCount );
    contextData->buffers.resize( chunkCount * ASYNC_READ_CHUNK );
    contextData->transfers.reserve( chunkCount );

    for ( size_t i = 0; i < chunkCount; ++i ) {
        contextData->transfers.emplace_back( libusb_alloc_transfer( 0 ) );
        if ( !contextData->transfers.back() ) {
            qWarning() << "ScopeDevice::bulkReadAsync(): out of memory for USB transfers";
            return LIBUSB_ERROR_NO_MEM;
        }
        AsyncReadChunk &chunk = contextData->chunks[ i ];
        chunk.transfer = contextData->transfers.back().get();
        chunk.buffer = contextData->buffers.data() + i * ASYNC_READ_CHUNK;
        chunk.state = &state;
    }

    state.handle = handle;
    state.data = data;
    state.length = length;
    state.chunks = contextData->chunks.data();
    state.chunkCount = chunkCount;
    state.totalChunks = chunksNeeded;

    // Queue as much of the block as the pool can hold. At the rates where
    // the gaps matter this is the whole block (11 or 22 chunks).
    for ( size_t i = 0; i < chunkCount; ++i ) {
        if ( !submitChunk( &state, &contextData->chunks[ i ] ) )
            break;
    }

    const unsigned long long timeout =
        static_cast< unsigned long long >( HANTEK_TIMEOUT_MULTI ) * length / std::max( 1u, inPacketLength );
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds( static_cast< long long >( timeout ) );

    while ( state.received < length && state.error == 0 && !state.cancelling ) {
        if ( hasStopped() ) {
            requestCancel( &state );
            break;
        }
        if ( std::chrono::steady_clock::now() >= deadline ) {
            state.error = LIBUSB_ERROR_TIMEOUT;
            requestCancel( &state );
            break;
        }
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 100000; // look at the stop flag at least every 100 ms
        int errorCode = libusb_handle_events_timeout( context, &tv );
        if ( errorCode < 0 && errorCode != LIBUSB_ERROR_INTERRUPTED ) {
            state.error = errorCode;
            requestCancel( &state );
        }
    }

    // The device keeps streaming after the block, so the transfers still in
    // flight have to be cancelled rather than waited for.
    if ( state.received >= length )
        requestCancel( &state );

    // Wait for every transfer to come back before the state goes away.
    bool drainFailed = false;
    int drainErrors = 0;
    while ( state.inFlight > 0 ) {
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 100000;
        int errorCode = libusb_handle_events_timeout( context, &tv );
        if ( errorCode == 0 )
            drainErrors = 0;
        else if ( errorCode != LIBUSB_ERROR_INTERRUPTED && ++drainErrors > 20 ) {
            qWarning() << "ScopeDevice::bulkReadAsync(): cancelling transfers failed:"
                       << libUsbErrorString( errorCode );
            drainFailed = true;
            break;
        }
    }

    received = unsigned( state.received );
    if ( verboseLevel > 6 )
        qDebug() << "      ScopeDevice::bulkReadAsync() received" << received << "of" << length;

    if ( drainFailed ) {
        // A callback may still arrive; keep its state alive. It sees
        // cancelling == true and copies nothing.
        contextData.release();
        return state.error < 0 ? state.error : LIBUSB_ERROR_IO;
    }
    if ( state.error < 0 )
        return state.error;
    if ( state.received < length )
        return 0;
    return int( length );
}


int ScopeDevice::bulkReadMulti( unsigned char *data, unsigned length, bool captureSmallBlocks, unsigned &received, int attempts ) {
    if ( !handle || disconnected )
        return LIBUSB_ERROR_NO_DEVICE;
    int retCode = 0;
    if ( verboseLevel > 6 )
        qDebug() << "      ScopeDevice::bulkReadMulti()" << length;
    if ( captureSmallBlocks ) { // used in roll mode
        // slow data is read in smaller chunks to enable quick screen update
        const unsigned packetLength = 512 * 78; // ~200 samples on screen (200x oversampling)
        retCode = int( packetLength );
        unsigned int packet;
        received = 0;
        for ( packet = 0; received < length && retCode == int( packetLength ); ++packet ) {
            if ( hasStopped() )
                break;
            retCode = bulkTransfer( HANTEK_EP_IN, data + packet * packetLength, qMin( length - unsigned( received ), packetLength ),
                                    attempts, HANTEK_TIMEOUT_MULTI * 10 );
            if ( retCode > 0 )
                received += unsigned( retCode );
            if ( verboseLevel > 6 )
                qDebug() << "      ScopeDevice::bulkReadMulti() bulkTransfer retCode" << retCode;
        }
        if ( verboseLevel > 6 )
            qDebug() << "      scopeDevice::bulkReadMulti() packet, received" << packet << received;
        if ( received > 0 )
            retCode = int( received );
        return retCode;
    } else {
        if ( hasStopped() )
            return 0;
        if ( queuedBulkReadsEnabled() )
            return bulkReadAsync( data, length, received );
        // more stable if fast data is read as one big block (up to 4 MB)
        retCode = bulkTransfer( HANTEK_EP_IN, data, length, attempts, HANTEK_TIMEOUT_MULTI * length / inPacketLength );
        if ( retCode < 0 )
            received = 0;
        else
            received = unsigned( retCode );
        stopTransfer = false;
        return retCode;
    }
}


// static QString hexString( unsigned char byte ) { return QString( "0x%1" ).arg( byte, 2, 16, QLatin1Char( '0' ) ); }

static QString usbTypeString( int type ) {
    QString t = "";
    switch ( type & LIBUSB_REQUEST_TYPE_RESERVED ) {
    case LIBUSB_REQUEST_TYPE_STANDARD:
        t += "Standard";
        break;
    case LIBUSB_REQUEST_TYPE_CLASS:
        t += "Class";
        break;
    case LIBUSB_REQUEST_TYPE_VENDOR:
        t += "Vendor";
        break;
    case LIBUSB_REQUEST_TYPE_RESERVED:
        t += "Reserved";
        break;
    }
    switch ( type & LIBUSB_ENDPOINT_DIR_MASK ) {
    case LIBUSB_ENDPOINT_OUT:
        t += " Out";
        break;
    case LIBUSB_ENDPOINT_IN:
        t += " In";
        break;
    }
    return t;
}


static QString usbControlCode( uint8_t value ) {
    if ( value >= 0xe0 && value <= 0xe6 )
        return controlNames[ value - 0xe0 ];
    else if ( value == uint8_t( ControlCode::CONTROL_INTERNAL ) )
        return "INTERNAL";
    else if ( value == uint8_t( ControlCode::CONTROL_EEPROM ) )
        return "EEPROM";
    else if ( value == uint8_t( ControlCode::CONTROL_MEMORY ) )
        return "MEMORY";
    else
        return "0x" + QString::number( value, 16 );
}

// max control transfer (write) size is 64 bytes
int ScopeDevice::controlTransfer( unsigned char type, unsigned char request, unsigned char *data, unsigned int length, int value,
                                  int index, int attempts ) {
    std::lock_guard< std::mutex > locker( usbLock );
    if ( !handle || disconnected )
        return LIBUSB_ERROR_NO_DEVICE;

    int errorCode = LIBUSB_ERROR_TIMEOUT;
    for ( int attempt = 0; ( attempt < attempts || attempts == -1 ) && errorCode == LIBUSB_ERROR_TIMEOUT; ++attempt )
        errorCode = libusb_control_transfer( handle, type, request, uint16_t( value ), uint16_t( index ), data, uint16_t( length ),
                                             HANTEK_TIMEOUT );
    if ( verboseLevel > 6 ) {
        QDebug line = qDebug().noquote() << "      ScopeDevice::controlTransfer()" << usbTypeString( type )
                                         << usbControlCode( request );
        line << value << index << '{';
        for ( unsigned iii = 0; iii < length; ++iii ) {
            if ( length > 8 && 0 == iii % 16 )
                line << "\n     ";
            line << QString::number( data[ iii ], 16 );
        }
        line << "} =" << errorCode;
    }

    if ( errorCode == LIBUSB_ERROR_NO_DEVICE )
        disconnectFromDevice();
    return errorCode;
}


QString ScopeDevice::readUSBdescriptor( libusb_device_handle *handle, uint8_t index ) {
    unsigned char string[ 255 ];
    int ret = libusb_get_string_descriptor_ascii( handle, index, string, sizeof( string ) );
    if ( ret > 0 )
        return QString::fromLatin1( reinterpret_cast< char * >( string ), ret ).trimmed();
    else
        return QString();
}
