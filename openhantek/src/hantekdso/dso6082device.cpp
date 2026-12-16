// SPDX-License-Identifier: GPL-2.0-or-later

#include "dso6082device.h"
#include "usb/scopedevice.h"

#include <QDebug>
#include <QElapsedTimer>
#include <QThread>

#ifdef Q_OS_FREEBSD
#include <libusb.h>
#else
#include <libusb-1.0/libusb.h>
#endif

using Hantek::Dso6082;

namespace {
constexpr uint8_t VENDOR_OUT = LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_ENDPOINT_OUT;
constexpr uint8_t VENDOR_IN = LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_ENDPOINT_IN;
constexpr uint8_t REQ_VALUE = 0xa2;        ///< read EEPROM values, value 0x08 = offset calibration
constexpr uint8_t REQ_BEGINCOMMAND = 0xb3; ///< must precede every bulk command
constexpr uint8_t REQ_RELAYS = 0xe4;       ///< pulse one latching relay
constexpr unsigned long RELAY_PULSE_MS = 10; ///< duration of one relay pulse
constexpr uint16_t VALUE_OFFSETLIMITS = 0x08;
enum CaptureState : uint8_t { WAITING = 0, TRIGGERED = 1, READY = 3 };
} // namespace


int Dso6082Device::command( const std::vector< uint8_t > &bytes ) {
    std::vector< uint8_t > begin = Dso6082::beginCommandPayload();
    int ret = device->controlTransfer( VENDOR_OUT, REQ_BEGINCOMMAND, begin.data(), unsigned( begin.size() ), 0, 0 );
    if ( ret < 0 )
        return ret;
    return device->bulkCommandWrite( bytes.data(), unsigned( bytes.size() ) );
}


void Dso6082Device::flush() {
    std::vector< uint8_t > buffer( 2 * Dso6082::BLOCK_SAMPLES );
    for ( unsigned i = 0; i < 16; ++i ) // a complete block at most, then stop
        if ( device->bulkDataRead( buffer.data(), unsigned( buffer.size() ), 50 ) <= 0 )
            break;
}


int Dso6082Device::readCalibration() {
    uint8_t data[ 88 ];
    int ret = 0;
    for ( unsigned attempt = 0; attempt < 3 && !calibrationValid; ++attempt ) {
        ret = device->controlTransfer( VENDOR_IN, REQ_VALUE, data, sizeof( data ), VALUE_OFFSETLIMITS, 0 );
        if ( ret < 0 )
            return ret;
        calibrationValid = Dso6082::decodeCalibration( data, unsigned( ret ), calibration );
    }
    if ( !calibrationValid )
        qWarning() << "DSO-6082BE: invalid offset calibration, using defaults";
    return ret;
}


uint16_t Dso6082Device::offsetDacFor( unsigned pair, unsigned position ) const {
    if ( calibrationValid )
        return Dso6082::offsetDac( calibration[ pair ][ 0 ], calibration[ pair ][ 1 ], position );
    return Dso6082::offsetDac( 75, 166, position ); // typical values if the EEPROM content is not usable
}


int Dso6082Device::setRelays( uint8_t bits ) {
    for ( uint8_t value : Dso6082::relayPulses( bits ) ) {
        int ret = device->controlTransfer( VENDOR_OUT, REQ_RELAYS, &value, 1, 0, 0 );
        if ( ret < 0 )
            return ret;
        // the coil needs the pulse for a few ms: back-to-back requests are too short and the
        // relays stay where they are (2 ms was enough on the hardware, 10 ms leaves a margin)
        QThread::msleep( RELAY_PULSE_MS );
    }
    return 0;
}


int Dso6082Device::setPositions( const Dso6082::Settings &settings ) {
    Dso6082::Settings s = settings;
    for ( auto &v : s.vdiv )
        if ( v >= Dso6082::VDIV_STEPS )
            v = 6;
    const uint16_t off1 = offsetDacFor( Dso6082::calibrationPair( 0, s.vdiv[ 0 ] ), Dso6082::positionForZero( s.position[ 0 ] ) );
    const uint16_t off2 = offsetDacFor( Dso6082::calibrationPair( 1, s.vdiv[ 1 ] ), Dso6082::positionForZero( s.position[ 1 ] ) );
    return command( Dso6082::offsetCommand( off1, off2, off1 ) );
}


int Dso6082Device::configure( const Dso6082::Settings &settings ) {
    Dso6082::Settings s = settings;
    for ( auto &v : s.vdiv )
        if ( v >= Dso6082::VDIV_STEPS )
            v = 6;
    // zero line in the middle of the ADC range (0x80)
    const uint16_t off1 = offsetDacFor( Dso6082::calibrationPair( 0, s.vdiv[ 0 ] ), Dso6082::positionForZero( s.position[ 0 ] ) );
    const uint16_t off2 = offsetDacFor( Dso6082::calibrationPair( 1, s.vdiv[ 1 ] ), Dso6082::positionForZero( s.position[ 1 ] ) );

    const std::vector< std::vector< uint8_t > > commands = {
        { Dso6082::SETTRIGGER, 0x0f, 0x02, 0x00, 0x02, 0x00, 0x00, 0x00 }, // CH1, rising slope (software trigger is used)
        { Dso6082::SETCHANNELS, 0x0f, 0x02, 0x00 },                         // both channels
        { Dso6082::SETRECORDLENGTH, 0x0f, 0x02, 0x00 },                     // 32 K
        Dso6082::samplerateCommand( s.samplerateId ),
        { Dso6082::SETTRIGGERPOSITION, 0x00, 0xfe, 0x3f, 0x00, 0x00, 0xfe, 0x3f, 0x00, 0x00, 0x00, 0x00 }, // 50 %
        { Dso6082::SETFILTER, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 },
        Dso6082::gainCommand( s.vdiv[ 0 ], s.vdiv[ 1 ] ),
    };
    int ret;
    for ( const auto &c : commands )
        if ( ( ret = command( c ) ) < 0 )
            return ret;
    if ( ( ret = setRelays( Dso6082::relayBits( s ) ) ) < 0 )
        return ret;
    return command( Dso6082::offsetCommand( off1, off2, off1 ) );
}


int Dso6082Device::captureState( uint8_t &state, unsigned &position ) {
    int ret = command( { Dso6082::GETCAPTURESTATE, 0x00 } );
    if ( ret < 0 )
        return ret;
    uint8_t reply[ 512 ] = {};
    ret = device->bulkDataRead( reply, sizeof( reply ) );
    if ( ret < 0 )
        return ret;
    state = reply[ 0 ];
    position = Dso6082::decodePosition( uint16_t( reply[ 2 ] | reply[ 3 ] << 8 ) );
    return ret;
}


int Dso6082Device::acquire( unsigned char *data, unsigned samples, unsigned channels, const std::function< bool() > &abort ) {
    if ( samples > Dso6082::BLOCK_SAMPLES )
        samples = Dso6082::BLOCK_SAMPLES;
    int ret;
    if ( ( ret = command( { Dso6082::STARTSAMPLING, 0x00 } ) ) < 0 )
        return ret;
    if ( ( ret = command( { Dso6082::ENABLETRIGGER, 0x00 } ) ) < 0 )
        return ret;
    // Wait until the block is ready, force the trigger while waiting for it. The state can still
    // be READY from the previous block directly after the start, so a block is only accepted
    // after a different state has been seen.
    bool newBlock = false;
    unsigned position = 0; // index of the newest sample in the ring buffer
    QElapsedTimer timer;
    timer.start();
    for ( ;; ) {
        uint8_t state = 0xff;
        if ( ( ret = captureState( state, position ) ) < 0 )
            return ret;
        if ( state == READY && newBlock )
            break;
        if ( state != READY )
            newBlock = true;
        if ( state == WAITING && ( ret = command( { Dso6082::FORCETRIGGER, 0x00 } ) ) < 0 )
            return ret;
        if ( abort() )
            return 0;
        if ( timer.elapsed() > 10000 ) {
            qWarning() << "DSO-6082BE: timeout waiting for data, state" << state;
            return LIBUSB_ERROR_TIMEOUT;
        }
        QThread::usleep( 1000 );
    }
    if ( ( ret = command( { Dso6082::GETDATA, 0x00 } ) ) < 0 )
        return ret;
    const unsigned blockBytes = 2 * Dso6082::BLOCK_SAMPLES;
    block.resize( blockBytes );
    unsigned received = 0;
    while ( received < blockBytes ) {
        ret = device->bulkDataRead( block.data() + received, blockBytes - received, 1000 );
        if ( ret < 0 )
            return ret;
        if ( ret == 0 )
            return LIBUSB_ERROR_TIMEOUT;
        received += unsigned( ret );
    }
    return int( Dso6082::deinterleave( block.data(), position, samples, channels, data ) );
}
