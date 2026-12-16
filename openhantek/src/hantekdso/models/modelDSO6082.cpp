// SPDX-License-Identifier: GPL-2.0-or-later

#include "modelDSO6082.h"
#include "hantekdsocontrol.h"
#include "hantekprotocol/controlStructs.h"
#include "hantekprotocol/dso6082.h"

using namespace Hantek;

static ModelDSO6082BE modelInstance_6082be;

static constexpr double COUNTS_PER_DIV = 28.0;

// The DSO-6082BE needs the stock Hantek firmware, which cannot be distributed with OpenHantek.
// Extract it from the Hantek driver with utils/extract_6082be_firmware.py, see 6082BE.md.
// The firmware has no version number in the USB descriptor, so the version check is disabled (0).
//
//                  VID/PID active  VID/PID no FW   FW ver  FW name     Scope name
//                  |------------|  |------------|  |----|  |-------|   |--------|
ModelDSO6082BE::ModelDSO6082BE()
    : DSOModel( ID, 0x04b5, 0x6081, 0x04b4, 0x6081, 0, "dso6082be", "DSO-6082BE", Dso::ControlSpecification( 2 ) ) {

    // The application uses the generic 6022 control commands, the capturing thread translates
    // them into the bulk protocol of the stock firmware (hantekprotocol/dso6082.cpp).
    specification.hasBulkProtocol6082 = true;

    // gainValue = hardware volts/div index of Dso6082 (0 = 10 mV .. 8 = 5 V),
    // only 8 steps are possible in OpenHantek (HANTEK_GAIN_STEPS), so 10 mV/div is not offered
    specification.gain = { { 1, 20e-3 }, { 2, 50e-3 }, { 3, 100e-3 }, { 4, 200e-3 },
                           { 5, 500e-3 }, { 6, 1.00 },  { 7, 2.00 },   { 8, 5.00 } };
    // ADC counts per volt: 28 counts per div in every range. The Hantek DLLs use 25, which reads
    // 12 % high: +5.267 V (multimeter) gave 27.6 .. 28.1 counts per div at 1, 2 and 5 V/div, and
    // the probe compensation signal (56 counts at 1 V/div, 116 at 0.5 V/div) comes out at 2.0 V.
    specification.voltageScale[ 0 ].clear();
    for ( const auto &g : specification.gain )
        specification.voltageScale[ 0 ].push_back( COUNTS_PER_DIV / g.Vdiv );
    specification.voltageScale[ 1 ] = specification.voltageScale[ 0 ];

    // block capture with 32 K samples per channel: no oversampling, no roll mode
    specification.samplerate.single.base = 1e6;
    specification.samplerate.single.max = 250e6;
    specification.samplerate.single.recordLengths = { UINT_MAX };
    specification.samplerate.multi.base = 1e6;
    specification.samplerate.multi.max = 250e6;
    specification.samplerate.multi.recordLengths = { UINT_MAX };

    // samplerate, sampleId (index into Dso6082::samplerates()), oversampling
    specification.fixedSampleRates.clear();
    const auto &rates = Dso6082::samplerates();
    for ( unsigned id = unsigned( rates.size() ); id-- > 0; )
        specification.fixedSampleRates.push_back( { rates[ id ].samplerate, uint8_t( id ), 1 } );

    specification.couplings = { Dso::Coupling::DC, Dso::Coupling::AC };
    specification.hasACcoupling = true;
    specification.triggerModes = { Dso::TriggerMode::AUTO, Dso::TriggerMode::NORMAL, Dso::TriggerMode::SINGLE };
    specification.fixedUSBinLength = 512;
    specification.calfreqSteps = { 1000 }; // fixed probe compensation output
    specification.hasCalibrationEEPROM = false; // offset calibration is applied by the scope itself
}

void ModelDSO6082BE::applyRequirements( HantekDsoControl *dsoControl ) const {
    // same abstract commands as the 6022, translated (never sent) by the capturing thread
    dsoControl->addCommand( new ControlSetGain_CH1() );
    dsoControl->addCommand( new ControlSetGain_CH2() );
    dsoControl->addCommand( new ControlSetSamplerate() );
    dsoControl->addCommand( new ControlStartSampling() );
    dsoControl->addCommand( new ControlSetNumChannels() );
    dsoControl->addCommand( new ControlSetCoupling() );
    dsoControl->addCommand( new ControlSetCalFreq() );
}
