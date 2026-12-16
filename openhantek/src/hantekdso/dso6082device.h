// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "hantekprotocol/dso6082.h"

#include <cstdint>
#include <functional>
#include <vector>

class ScopeDevice;

/// \brief USB communication with a Hantek DSO-6082BE (stock Hantek firmware).
///
/// Uses the protocol encoding of Hantek::Dso6082. The scope works block oriented: configure,
/// start, force the trigger, wait until the block is ready, read it.
class Dso6082Device {
  public:
    explicit Dso6082Device( ScopeDevice *device ) : device( device ) {}

    /// Discard data that a previous, interrupted session left in the IN endpoint.
    void flush();

    /// Read the offset calibration from the scope. Returns < 0 on USB error.
    int readCalibration();

    /// Send the complete configuration. Returns < 0 on USB error.
    int configure( const Hantek::Dso6082::Settings &settings );
    /// Only move the zero lines (offset DAC), the rest of the settings stays as configured
    int setPositions( const Hantek::Dso6082::Settings &settings );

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
    uint16_t calibration[ Hantek::Dso6082::CAL_PAIRS ][ 2 ] = {};
    std::vector< uint8_t > block;
};
