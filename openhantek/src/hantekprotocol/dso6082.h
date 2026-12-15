// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <functional>
#include <vector>

class ScopeDevice;

namespace Hantek {

/// \brief Bulk command protocol of the Hantek DSO-6082BE (stock Hantek firmware).
///
/// The FX2 only forwards commands to an acquisition chip with its own buffer, so the scope
/// works block oriented: configure, start, (force) trigger, wait until the block is ready,
/// read it. See 6082BE.md in the project root for the protocol description.
///
/// The static functions encode the protocol without USB access, they are unit tested
/// against byte sequences recorded from the Hantek SDK (tests/dso6082/).
class Dso6082 {
  public:
    /// Number of volts/div steps of the hardware (10 mV .. 5 V)
    static constexpr unsigned VDIV_STEPS = 9;
    /// Samples per channel in one block (32 K record)
    static constexpr unsigned BLOCK_SAMPLES = 32768;
    /// Number of (min, max) offset calibration pairs: CH1 0..8, CH2 9..17, EXT 18..19
    static constexpr unsigned CAL_PAIRS = 20;

    struct Settings {
        uint8_t vdiv[ 2 ] = { 6, 6 };  ///< volts/div index 0..8 (10 mV .. 5 V)
        bool dc[ 2 ] = { true, true }; ///< DC (true) or AC coupling
        uint8_t samplerateId = 7;      ///< index into samplerates()
        bool operator==( const Settings &o ) const;
        bool operator!=( const Settings &o ) const { return !( *this == o ); }
    };

    struct Samplerate {
        double samplerate;
        uint8_t mode;
        uint16_t divider; ///< samplerate = 100 MS/s / ( divider + 2 ) in mode 2
    };
    /// The hardware sample rates, index = Settings::samplerateId
    static const std::vector< Samplerate > &samplerates();

    // --- protocol encoding (no USB access) ---

    /// Payload of the vendor request 0xB3 that must precede every bulk command
    static std::vector< uint8_t > beginCommandPayload();
    /// Bulk command 0x0E for one entry of samplerates()
    static std::vector< uint8_t > samplerateCommand( uint8_t samplerateId );
    /// Bulk command 0x07 (1-2-5 fine gain of both channels)
    static std::vector< uint8_t > gainCommand( uint8_t vdiv1, uint8_t vdiv2 );
    /// Target state of the latching relays for the settings
    static uint8_t relayBits( const Settings &settings );
    /// Bytes of the vendor requests 0xE4 that switch all relays to `bits`
    static std::vector< uint8_t > relayPulses( uint8_t bits );
    /// Calibration pair for the offset DAC of `channel` (0, 1) at `vdiv`
    static unsigned calibrationPair( unsigned channel, uint8_t vdiv ) { return channel * VDIV_STEPS + vdiv; }
    /// Offset DAC value for a zero line `position` 0..255 (128 = centre of the ADC range)
    static uint16_t offsetDac( uint16_t lo, uint16_t hi, unsigned position );
    /// Bulk command 0x12 (offset DACs CH1, CH2, trigger level)
    static std::vector< uint8_t > offsetCommand( uint16_t dac1, uint16_t dac2, uint16_t dacTrigger );
    /// Decode the reply of vendor request 0xA2 / 0x08 (88 bytes, big endian words) into `cal`.
    /// \return true if the values are plausible
    static bool decodeCalibration( const uint8_t *data, unsigned length, uint16_t cal[ CAL_PAIRS ][ 2 ] );
    /// Decode the Gray coded ring buffer position from bytes 2..3 of the capture state reply
    static unsigned decodePosition( uint16_t value );
    /// Convert a block (ring buffer of byte pairs CH2, CH1, `newest` = index of the newest sample pair)
    /// into OpenHantek order (CH1, CH2, CH1, ... or CH1 only), oldest sample first.
    /// The last `samples` samples of the block are used.
    /// \return number of bytes written to `out`
    static unsigned deinterleave( const uint8_t *block, unsigned newest, unsigned samples, unsigned channels,
                                  uint8_t *out );

    // --- USB communication ---

    explicit Dso6082( ScopeDevice *device ) : device( device ) {}

    /// Discard data that a previous, interrupted session left in the IN endpoint.
    void flush();

    /// Read the offset calibration from the scope. Returns < 0 on USB error.
    int readCalibration();

    /// Send the complete configuration. Returns < 0 on USB error.
    int configure( const Settings &settings );

    /// Capture one forced block and store it in `data`, interleaved as CH1, CH2, CH1, ...
    /// (or CH1 only if `channels` is 1). `samples` per channel are stored (<= BLOCK_SAMPLES).
    /// `abort` is polled while waiting for the block.
    /// \return number of bytes stored, or a libusb error code (< 0)
    int acquire( unsigned char *data, unsigned samples, unsigned channels, const std::function< bool() > &abort );

    ScopeDevice *getDevice() const { return device; }
    bool hasValidCalibration() const { return calibrationValid; }

  private:
    int command( const std::vector< uint8_t > &bytes );
    int captureState( uint8_t &state, unsigned &position );
    int setRelays( uint8_t bits );
    uint16_t offsetDacFor( unsigned pair, unsigned position ) const;

    ScopeDevice *device;
    bool calibrationValid = false;
    uint16_t calibration[ CAL_PAIRS ][ 2 ] = {};
    std::vector< uint8_t > block;
};

} // namespace Hantek
