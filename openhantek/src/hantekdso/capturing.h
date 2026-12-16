// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "hantekdsocontrol.h"
#include "dso6082device.h"

#include <memory>

class CapturingThread : public QThread {
    Q_OBJECT

  public:
    CapturingThread( HantekDsoControl *hdc );
    void quitCapturing() { hdc->capturing = false; }

  private:
    void run() override;
    void capture();
    unsigned getRealSamples( ScopeDevice *device );
    unsigned getDemoSamples();
    unsigned getRealSamples6082( ScopeDevice *device );
    void xferSamples();
    HantekDsoControl *hdc;
    unsigned channels = 0;
    double effectiveSamplerate = 0;
    bool realSlow = false;
    double samplerate = 0;
    unsigned oversampling = 0;
    unsigned netSamplesize = 0;
    unsigned rawSamplesize = 0;
    unsigned received = 0;
    unsigned gainValue[ 2 ] = { 0, 0 }; // 1,2,5,10,..
    unsigned gainIndex[ 2 ] = { 0, 0 }; // index 0..7
    unsigned tag = 0;
    bool valid = true;
    bool freeRun = false;
    std::vector< unsigned char > data;
    std::vector< unsigned char > *dp = &data;
    // DSO-6082BE: bulk protocol translation of the control commands
    std::unique_ptr< Dso6082Device > dso6082;
    Hantek::Dso6082::Settings dso6082Settings;
    bool dso6082Configured = false;
    Hantek::Dso6082::Settings dso6082Applied; ///< what the scope has, position = zero of the last block
};
