// SPDX-License-Identifier: GPL-2.0-or-later

#include "dso6082.h"

#ifndef DSO6082_PROTOCOL_ONLY // the unit tests use the encoding without USB
#include "usb/scopedevice.h"

#include <QDebug>
#include <QElapsedTimer>
#include <QThread>

#ifdef Q_OS_FREEBSD
#include <libusb.h>
#else
#include <libusb-1.0/libusb.h>
#endif
#endif

namespace Hantek {

namespace {
enum BulkCode : uint8_t {
    SETFILTER = 0x00,
    FORCETRIGGER = 0x02,
    STARTSAMPLING = 0x03,
    ENABLETRIGGER = 0x04,
    GETDATA = 0x05,
    GETCAPTURESTATE = 0x06,
    SETGAIN = 0x07,
    SETCHANNELS = 0x0b,
    SETTRIGGER = 0x0c,
    SETRECORDLENGTH = 0x0d,
    SETSAMPLERATE = 0x0e,
    SETTRIGGERPOSITION = 0x0f,
    SETOFFSET = 0x12,
};

// relay bits for the vendor request 0xE4 (bit 4 is not used)
constexpr uint8_t RELAY_CH1_ATT_1V = 0x01;   // set for >= 1 V/div
constexpr uint8_t RELAY_CH2_ATT_1V = 0x02;   // set for >= 1 V/div
constexpr uint8_t RELAY_NOT_EXT_TRIG = 0x04; // cleared for external trigger
constexpr uint8_t RELAY_CH1_AC = 0x08;       // set = AC, clear = DC
constexpr uint8_t RELAY_CH2_ATT_100M = 0x20; // set for >= 100 mV/div
constexpr uint8_t RELAY_CH1_ATT_100M = 0x40; // set for >= 100 mV/div
constexpr uint8_t RELAY_CH2_AC = 0x80;       // set = AC, clear = DC

constexpr uint8_t lo8( unsigned v ) { return uint8_t( v & 0xff ); }
constexpr uint8_t hi8( unsigned v ) { return uint8_t( ( v >> 8 ) & 0xff ); }
} // namespace


bool Dso6082::Settings::operator==( const Settings &o ) const {
    return vdiv[ 0 ] == o.vdiv[ 0 ] && vdiv[ 1 ] == o.vdiv[ 1 ] && dc[ 0 ] == o.dc[ 0 ] && dc[ 1 ] == o.dc[ 1 ] &&
           samplerateId == o.samplerateId;
}


const std::vector< Dso6082::Samplerate > &Dso6082::samplerates() {
    static const std::vector< Samplerate > rates = {
        { 250e6, 5, 0 },   { 100e6, 7, 0 },   { 50e6, 6, 0 },    { 25e6, 2, 2 },    { 10e6, 2, 8 },
        { 5e6, 2, 18 },    { 2.5e6, 2, 38 },  { 1e6, 2, 98 },    { 500e3, 2, 198 }, { 250e3, 2, 398 },
        { 100e3, 2, 998 }, { 50e3, 2, 1998 }, { 25e3, 2, 3998 }, { 10e3, 2, 9998 },
    };
    return rates;
}


std::vector< uint8_t > Dso6082::beginCommandPayload() { return { 0x0f, 0x03, 0x03, 0x03, 0, 0, 0, 0, 0, 0 }; }


std::vector< uint8_t > Dso6082::samplerateCommand( uint8_t samplerateId ) {
    const auto &rates = samplerates();
    const Samplerate &rate = rates[ samplerateId < rates.size() ? samplerateId : 7 ];
    unsigned a = 0, b = 0; // fixed fast modes 5 (250 MS/s) and 7 (100 MS/s)
    if ( rate.mode == 6 ) { // 50 MS/s
        a = 0xffff;
        b = 0x0001;
    } else if ( rate.mode == 2 ) { // 100 MS/s / ( d + 2 ), both values inverted
        a = ~unsigned( rate.divider ) & 0xffff;
        b = ~unsigned( rate.divider / 2 - 1 ) & 0xffff;
    }
    return { SETSAMPLERATE, 0x00, rate.mode, 0x00, lo8( a ), hi8( a ), 0x00, 0x00, lo8( b ), hi8( b ) };
}


std::vector< uint8_t > Dso6082::gainCommand( uint8_t vdiv1, uint8_t vdiv2 ) {
    return { SETGAIN, 0x0f, uint8_t( 0x30 | ( vdiv1 % 3 ) | ( vdiv2 % 3 ) << 2 ), 0, 0, 0, 0, 0 };
}


uint8_t Dso6082::relayBits( const Settings &s ) {
    uint8_t relays = RELAY_NOT_EXT_TRIG;
    if ( s.vdiv[ 0 ] >= 6 )
        relays |= RELAY_CH1_ATT_1V;
    if ( s.vdiv[ 0 ] >= 3 )
        relays |= RELAY_CH1_ATT_100M;
    if ( s.vdiv[ 1 ] >= 6 )
        relays |= RELAY_CH2_ATT_1V;
    if ( s.vdiv[ 1 ] >= 3 )
        relays |= RELAY_CH2_ATT_100M;
    if ( !s.dc[ 0 ] )
        relays |= RELAY_CH1_AC;
    if ( !s.dc[ 1 ] )
        relays |= RELAY_CH2_AC;
    return relays;
}


std::vector< uint8_t > Dso6082::relayPulses( uint8_t bits ) {
    // latching relays: one pulse per relay, the bit to set it or the inverted bit to reset it, finally release
    std::vector< uint8_t > pulses;
    for ( unsigned relay : { 0, 1, 2, 3, 5, 6, 7 } ) {
        uint8_t mask = uint8_t( 1 << relay );
        pulses.push_back( ( bits & mask ) ? mask : uint8_t( ~mask ) );
    }
    pulses.push_back( 0x00 );
    return pulses;
}


uint16_t Dso6082::offsetDac( uint16_t lo, uint16_t hi, unsigned position ) {
    // DAC = hi * 16 - ( hi - lo ) * 16 * position / 255, rounded down as in the Hantek SDK
    if ( position > 255 )
        position = 255;
    return uint16_t( ( unsigned( hi ) * 16 * 255 - ( unsigned( hi ) - lo ) * 16 * position ) / 255 );
}


std::vector< uint8_t > Dso6082::offsetCommand( uint16_t dac1, uint16_t dac2, uint16_t dacTrigger ) {
    return { SETOFFSET, 0x0f, lo8( dac1 ), hi8( dac1 ), lo8( dac2 ), hi8( dac2 ), lo8( dacTrigger ), hi8( dacTrigger ) };
}


bool Dso6082::decodeCalibration( const uint8_t *data, unsigned length, uint16_t cal[ CAL_PAIRS ][ 2 ] ) {
    if ( length < 4 * CAL_PAIRS )
        return false;
    bool valid = true;
    for ( unsigned pair = 0; pair < CAL_PAIRS; ++pair ) {
        for ( unsigned i = 0; i < 2; ++i ) // big endian words
            cal[ pair ][ i ] = uint16_t( data[ 4 * pair + 2 * i ] << 8 | data[ 4 * pair + 2 * i + 1 ] );
        // the 12 bit DAC is driven with value * 16
        if ( cal[ pair ][ 0 ] >= cal[ pair ][ 1 ] || cal[ pair ][ 1 ] > 0xff )
            valid = false;
    }
    return valid;
}


unsigned Dso6082::decodePosition( uint16_t value ) {
    // Gray code as on the DSO-2090: each set bit inverts all lower bits
    unsigned result = value;
    for ( unsigned bit = 1; bit <= 0x8000; bit <<= 1 )
        if ( result & bit )
            result ^= bit - 1;
    return result % BLOCK_SAMPLES;
}


unsigned Dso6082::deinterleave( const uint8_t *block, unsigned newest, unsigned samples, unsigned channels,
                                uint8_t *out ) {
    if ( samples > BLOCK_SAMPLES )
        samples = BLOCK_SAMPLES;
    // the block is a ring buffer, the oldest sample follows the newest one
    unsigned index = ( newest + 1 + BLOCK_SAMPLES - samples ) % BLOCK_SAMPLES;
    uint8_t *p = out;
    for ( unsigned i = 0; i < samples; ++i ) {
        *p++ = block[ 2 * index + 1 ]; // CH1
        if ( channels == 2 )
            *p++ = block[ 2 * index ]; // CH2
        index = ( index + 1 ) % BLOCK_SAMPLES;
    }
    return unsigned( p - out );
}


#ifndef DSO6082_PROTOCOL_ONLY

namespace {
constexpr uint8_t VENDOR_OUT = LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_ENDPOINT_OUT;
constexpr uint8_t VENDOR_IN = LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_ENDPOINT_IN;
constexpr uint8_t REQ_VALUE = 0xa2;        ///< read EEPROM values, value 0x08 = offset calibration
constexpr uint8_t REQ_BEGINCOMMAND = 0xb3; ///< must precede every bulk command
constexpr uint8_t REQ_RELAYS = 0xe4;       ///< pulse one latching relay
constexpr uint16_t VALUE_OFFSETLIMITS = 0x08;
enum CaptureState : uint8_t { WAITING = 0, TRIGGERED = 1, READY = 3 };
} // namespace


int Dso6082::command( const std::vector< uint8_t > &bytes ) {
    std::vector< uint8_t > begin = beginCommandPayload();
    int ret = device->controlTransfer( VENDOR_OUT, REQ_BEGINCOMMAND, begin.data(), unsigned( begin.size() ), 0, 0 );
    if ( ret < 0 )
        return ret;
    return device->bulkCommandWrite( bytes.data(), unsigned( bytes.size() ) );
}


void Dso6082::flush() {
    std::vector< uint8_t > buffer( 2 * BLOCK_SAMPLES );
    for ( unsigned i = 0; i < 16; ++i ) // a complete block at most, then stop
        if ( device->bulkDataRead( buffer.data(), unsigned( buffer.size() ), 50 ) <= 0 )
            break;
}


int Dso6082::readCalibration() {
    uint8_t data[ 88 ];
    int ret = 0;
    for ( unsigned attempt = 0; attempt < 3 && !calibrationValid; ++attempt ) {
        ret = device->controlTransfer( VENDOR_IN, REQ_VALUE, data, sizeof( data ), VALUE_OFFSETLIMITS, 0 );
        if ( ret < 0 )
            return ret;
        calibrationValid = decodeCalibration( data, unsigned( ret ), calibration );
    }
    if ( !calibrationValid )
        qWarning() << "DSO-6082BE: invalid offset calibration, using defaults";
    return ret;
}


uint16_t Dso6082::offsetDacFor( unsigned pair, unsigned position ) const {
    if ( calibrationValid )
        return offsetDac( calibration[ pair ][ 0 ], calibration[ pair ][ 1 ], position );
    return offsetDac( 75, 166, position ); // typical values if the EEPROM content is not usable
}


int Dso6082::setRelays( uint8_t bits ) {
    for ( uint8_t value : relayPulses( bits ) ) {
        int ret = device->controlTransfer( VENDOR_OUT, REQ_RELAYS, &value, 1, 0, 0 );
        if ( ret < 0 )
            return ret;
    }
    return 0;
}


int Dso6082::configure( const Settings &settings ) {
    Settings s = settings;
    for ( auto &v : s.vdiv )
        if ( v >= VDIV_STEPS )
            v = 6;
    // zero line in the middle of the ADC range (0x80)
    const uint16_t off1 = offsetDacFor( calibrationPair( 0, s.vdiv[ 0 ] ), 128 );
    const uint16_t off2 = offsetDacFor( calibrationPair( 1, s.vdiv[ 1 ] ), 128 );

    const std::vector< std::vector< uint8_t > > commands = {
        { SETTRIGGER, 0x0f, 0x02, 0x00, 0x02, 0x00, 0x00, 0x00 }, // CH1, rising slope (software trigger is used)
        { SETCHANNELS, 0x0f, 0x02, 0x00 },                         // both channels
        { SETRECORDLENGTH, 0x0f, 0x02, 0x00 },                     // 32 K
        samplerateCommand( s.samplerateId ),
        { SETTRIGGERPOSITION, 0x00, 0xfe, 0x3f, 0x00, 0x00, 0xfe, 0x3f, 0x00, 0x00, 0x00, 0x00 }, // 50 %
        { SETFILTER, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 },
        gainCommand( s.vdiv[ 0 ], s.vdiv[ 1 ] ),
    };
    int ret;
    for ( const auto &c : commands )
        if ( ( ret = command( c ) ) < 0 )
            return ret;
    if ( ( ret = setRelays( relayBits( s ) ) ) < 0 )
        return ret;
    return command( offsetCommand( off1, off2, off1 ) );
}


int Dso6082::captureState( uint8_t &state, unsigned &position ) {
    int ret = command( { GETCAPTURESTATE, 0x00 } );
    if ( ret < 0 )
        return ret;
    uint8_t reply[ 512 ] = {};
    ret = device->bulkDataRead( reply, sizeof( reply ) );
    if ( ret < 0 )
        return ret;
    state = reply[ 0 ];
    position = decodePosition( uint16_t( reply[ 2 ] | reply[ 3 ] << 8 ) );
    return ret;
}


int Dso6082::acquire( unsigned char *data, unsigned samples, unsigned channels, const std::function< bool() > &abort ) {
    if ( samples > BLOCK_SAMPLES )
        samples = BLOCK_SAMPLES;
    int ret;
    if ( ( ret = command( { STARTSAMPLING, 0x00 } ) ) < 0 )
        return ret;
    if ( ( ret = command( { ENABLETRIGGER, 0x00 } ) ) < 0 )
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
        if ( state == WAITING && ( ret = command( { FORCETRIGGER, 0x00 } ) ) < 0 )
            return ret;
        if ( abort() )
            return 0;
        if ( timer.elapsed() > 10000 ) {
            qWarning() << "DSO-6082BE: timeout waiting for data, state" << state;
            return LIBUSB_ERROR_TIMEOUT;
        }
        QThread::usleep( 1000 );
    }
    if ( ( ret = command( { GETDATA, 0x00 } ) ) < 0 )
        return ret;
    const unsigned blockBytes = 2 * BLOCK_SAMPLES;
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
    return int( deinterleave( block.data(), position, samples, channels, data ) );
}

#endif // DSO6082_PROTOCOL_ONLY

} // namespace Hantek
