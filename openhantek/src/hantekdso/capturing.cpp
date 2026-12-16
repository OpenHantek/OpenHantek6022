// SPDX-License-Identifier: GPL-2.0-or-later

// #define TIMESTAMPDEBUG

#include "capturing.h"
#include "usb/scopedevice.h"
#include <QDebug>
#include <cmath>


CapturingThread::CapturingThread( HantekDsoControl *hdc ) : hdc( hdc ) {
    if ( hdc->verboseLevel > 1 ) {
        qDebug() << " CapturingThread::CapturingThread()";
        if ( hdc->verboseLevel > 2 )
            qDebug() << "  capturingThread ID: " << currentThreadId();
    }
    hdc->capturing = true;
}


void CapturingThread::run() {
    forever {
        if ( !hdc->capturing || QThread::currentThread()->isInterruptionRequested() ) {
            hdc->quitSampling();     // stop the scope
            hdc->stopStateMachine(); // stop the state machine
            return;                  // stop this thread
        }
        if ( hdc->scope ) { // device is initialized
            if ( hdc->samplingUI ) {
                capture();
                // add user defined hold-off time to lower CPU load
                QThread::msleep( unsigned( 1000 * hdc->scope->horizontal.acquireInterval ) );
            } else {
                QThread::msleep( unsigned( hdc->displayInterval ) ); // run slowly
            }
        }
    }
}


static double id2sr( uint8_t timediv ) {
    if ( timediv < 100 ) {   // 1, 2, ..., 48 MS/s
        if ( 11 == timediv ) // fix brain dead coding of sigrok DDS120 FW
            timediv = 10;    // 11 means 10 MS/s (see modelDDS120.cpp)
        return timediv * 1e6;
    } // 1NN -> NN0 kS/s (102 -> 20 kS/s, ..., 150 -> 500 kS/S)
    return ( timediv - 100 ) * 1e4;
}


void CapturingThread::xferSamples() {
    QWriteLocker locker( &hdc->raw.lock );
    if ( !freeRun )
        swap( data, hdc->raw.data );
    hdc->raw.channels = channels;
    hdc->raw.samplerate = samplerate;
    hdc->raw.oversampling = oversampling;
    hdc->raw.sampleCount = netSamplesize;
    hdc->raw.gainValue[ 0 ] = gainValue[ 0 ];
    hdc->raw.gainValue[ 1 ] = gainValue[ 1 ];
    hdc->raw.gainIndex[ 0 ] = gainIndex[ 0 ];
    hdc->raw.gainIndex[ 1 ] = gainIndex[ 1 ];
    hdc->raw.zero[ 0 ] = dso6082Applied.position[ 0 ]; // 0x80 for the other models
    hdc->raw.zero[ 1 ] = dso6082Applied.position[ 1 ];
    hdc->raw.freeRun = freeRun;
    hdc->raw.valid = valid;
    hdc->raw.tag = tag;
}


void CapturingThread::capture() {
    if ( !hdc->samplingStarted )
        return;
    QReadLocker deviceLocker( &hdc->scopeDeviceLock );
    ScopeDevice *device = hdc->scopeDevice;
    if ( !device || hdc->deviceConnectionState != HantekDsoControl::DeviceConnectionState::Connected || !device->isConnected() )
        return;

    int errorCode;
    // Send all pending control commands
    ControlCommand *controlCommand = hdc->firstControlCommand;
    while ( controlCommand ) {
        if ( controlCommand->pending ) {
            switch ( int( controlCommand->code ) ) {
            case uint8_t( Hantek::ControlCode::CONTROL_SETGAIN_CH1 ):
                gainValue[ 0 ] = controlCommand->data()[ 0 ];
                gainIndex[ 0 ] = controlCommand->data()[ 1 ];
                dso6082Settings.vdiv[ 0 ] = uint8_t( gainValue[ 0 ] );
                dso6082Configured = false;
                break;
            case uint8_t( Hantek::ControlCode::CONTROL_SETGAIN_CH2 ):
                gainValue[ 1 ] = controlCommand->data()[ 0 ];
                gainIndex[ 1 ] = controlCommand->data()[ 1 ];
                dso6082Settings.vdiv[ 1 ] = uint8_t( gainValue[ 1 ] );
                dso6082Configured = false;
                break;
            case uint8_t( Hantek::ControlCode::CONTROL_SETCOUPLING ):
                dso6082Settings.dc[ 0 ] = controlCommand->data()[ 0 ] & 0x01;
                dso6082Settings.dc[ 1 ] = controlCommand->data()[ 0 ] & 0x10;
                dso6082Configured = false;
                break;
            case uint8_t( Hantek::ControlCode::CONTROL_SETNUMCHANNELS ):
                if ( realSlow ) { // force 2 channels for slow samplings where roll mode is possible
                    if ( *controlCommand->data() == channels )
                        controlCommand->pending = false;
                    else
                        *controlCommand->data() = 2;
                }
                channels = *controlCommand->data();
                break;
            case uint8_t( Hantek::ControlCode::CONTROL_SETSAMPLERATE ):
                samplerate = id2sr( controlCommand->data()[ 0 ] );
                uint8_t sampleIndex = controlCommand->data()[ 1 ];
                oversampling = uint8_t( hdc->specification->fixedSampleRates[ sampleIndex ].oversampling );
                effectiveSamplerate = hdc->specification->fixedSampleRates[ sampleIndex ].samplerate;
                if ( !realSlow && effectiveSamplerate < 10e3 &&
                     hdc->scope->trigger.mode == Dso::TriggerMode::ROLL ) { // switch to real slow rolling
                    for ( auto it = data.begin(); it != data.end(); ) {
                        *it++ = hdc->channelOffset[ 0 ]; // fill ch0 with "zeros"
                        *it++ = hdc->channelOffset[ 1 ]; // fill ch1 with "zeros"
                    }
                    QWriteLocker locker( &hdc->raw.lock );
                    hdc->raw.rollMode = false;
                    swap( data, hdc->raw.data ); // "clear screen"
                }
                realSlow = effectiveSamplerate < 10e3;
                if ( hdc->specification->hasBulkProtocol6082 ) { // the id is an index into the 6082 rate table
                    samplerate = effectiveSamplerate * oversampling;
                    dso6082Settings.samplerateId = controlCommand->data()[ 0 ];
                    dso6082Configured = false;
                }
                if ( realSlow ) {        // roll mode possible?
                    if ( channels != 2 ) // always switch to two channels
                        hdc->modifyCommand< Hantek::ControlSetNumChannels >( Hantek::ControlCode::CONTROL_SETNUMCHANNELS )->setNumChannels( 2 );
                } else {
                    if ( channels == 2 && hdc->isSingleChannel() ) // switch back to real user setting
                        hdc->modifyCommand< Hantek::ControlSetNumChannels >( Hantek::ControlCode::CONTROL_SETNUMCHANNELS )->setNumChannels( 1 );
                }
                break;
            }
            QString name = "";
            if ( controlCommand->code >= 0xe0 && controlCommand->code <= 0xe6 )
                name = Hantek::controlNames[ controlCommand->code - 0xe0 ];
            timestampDebug( QString( "Sending control command 0x%1 (%2): %3" )
                                .arg( QString::number( controlCommand->code, 16 ), name,
                                      hexdecDump( controlCommand->data(), unsigned( controlCommand->size() ) ) ) );
            // the DSO-6082BE gets the translated settings in getRealSamples6082()
            if ( device->isRealHW() && !hdc->specification->hasBulkProtocol6082 ) { // do the USB communication with scope HW
                errorCode = device->controlWrite( controlCommand );
                if ( errorCode < 0 ) {
                    qWarning( "Sending control command %2x failed: %s", uint8_t( controlCommand->code ),
                              libUsbErrorString( errorCode ).toLocal8Bit().data() );

                    if ( errorCode == LIBUSB_ERROR_NO_DEVICE ) {
                        return;
                    }
                } else {
                    controlCommand->pending = false;
                }
            } else {
                controlCommand->pending = false;
            }
        }
        controlCommand = controlCommand->next;
    }
    valid = true;
    freeRun = hdc->triggerModeNONE() && realSlow;
    // sample step by step into the target if rollMode, else buffer and switch one big block
    dp = freeRun ? &hdc->raw.data : &data;
    netSamplesize = hdc->getSamplesize() * oversampling;
    rawSamplesize = hdc->grossSampleCount( netSamplesize, channels ) * channels;
    dp->resize( rawSamplesize, 0x80 );
    if ( tag && freeRun ) // in free run mode transfer settings immediately
        xferSamples();
    if ( 0 == ++tag )
        ++tag; // skip tag==0
    if ( device->isRealHW() ) {
        received = getRealSamples( device );
    } else {
        received = getDemoSamples();
    }
    if ( received != rawSamplesize ) {
        // qDebug() << "retval != rawSamplesize" << received << rawSamplesize;
        auto end = dp->end();
        for ( auto it = dp->begin(); it != end; ) {
            *it++ = hdc->channelOffset[ 0 ]; // fill ch0 with "zeros"
            *it++ = hdc->channelOffset[ 1 ]; // fill ch1 with "zeros"
        }
        valid = false;
        hdc->raw.rollMode = false;
    } else {
        hdc->raw.rollMode = true; // one complete buffer available, start to roll
    }
    if ( !freeRun ) // in normal capturing mode transfer after capturing one block
        xferSamples();
}


unsigned CapturingThread::getRealSamples( ScopeDevice *device ) {
    if ( hdc->specification->hasBulkProtocol6082 )
        return getRealSamples6082( device );
    int errorCode;
    errorCode = device->controlWrite( hdc->getCommand( Hantek::ControlCode::CONTROL_STARTSAMPLING ) );
    if ( errorCode < 0 ) {
        qWarning() << "controlWrite: Getting sample data failed: " << libUsbErrorString( errorCode );
        dp->clear();
        return 0;
    }
    // Save raw data to temporary buffer
    // timestampDebug( QString( "Request packet %1: %2 bytes" ).arg( tag ).arg( rawSamplesize ) );
    hdc->raw.received = 0;
    int retval = device->bulkReadMulti( dp->data(), rawSamplesize, realSlow, hdc->raw.received );
    if ( retval < 0 ) {
        if ( retval == LIBUSB_ERROR_NO_DEVICE )
            device->disconnectFromDevice();
        qWarning() << "bulkReadMulti: Getting sample data failed: " << libUsbErrorString( retval );
        dp->clear();
        return 0;
    }
    // timestampDebug( QString( "Received packet %1: %2 bytes" ).arg( tag ).arg( retval ) );
    return unsigned( retval );
}


// DSO-6082BE: configure the scope if needed and fetch one block (stock Hantek firmware)
unsigned CapturingThread::getRealSamples6082( ScopeDevice *device ) {
    hdc->raw.received = 0;
    if ( !dso6082 || dso6082->getDevice() != device ) {
        dso6082.reset( new Dso6082Device( device ) );
        dso6082Configured = false;
        dso6082->flush();
        int errorCode = dso6082->readCalibration();
        if ( errorCode < 0 )
            qWarning() << "DSO-6082BE: reading the calibration failed:" << libUsbErrorString( errorCode );
    }
    int errorCode;
    // the zero line follows the trace position: ADC value = 0x80 + position in divs * counts per div
    for ( ChannelID ch = 0; ch < 2; ++ch ) {
        const unsigned g = gainIndex[ ch ] < hdc->specification->gain.size() ? gainIndex[ ch ] : 0;
        const double countsPerDiv = hdc->specification->voltageScale[ ch ][ g ] * hdc->specification->gain[ g ].Vdiv;
        const double sign = hdc->scope->voltage[ ch ].inverted ? -1.0 : 1.0; // inverted: the screen shows -U
        const double position = 0x80 + sign * hdc->scope->voltage[ ch ].offset * countsPerDiv;
        dso6082Settings.position[ ch ] = uint8_t( qBound( 8.0, std::round( position ), 247.0 ) );
    }
    if ( dso6082Configured && dso6082Settings != dso6082Applied ) {
        Hantek::Dso6082::Settings onlyPositions = dso6082Applied;
        onlyPositions.position[ 0 ] = dso6082Settings.position[ 0 ];
        onlyPositions.position[ 1 ] = dso6082Settings.position[ 1 ];
        if ( onlyPositions == dso6082Settings ) { // nothing else changed: no relay pulses needed
            errorCode = dso6082->setPositions( dso6082Settings );
            if ( errorCode < 0 ) {
                qWarning() << "DSO-6082BE: moving the zero lines failed:" << libUsbErrorString( errorCode );
                dso6082Configured = false;
            } else
                dso6082Applied = dso6082Settings;
        } else
            dso6082Configured = false;
    }
    if ( !dso6082Configured ) {
        timestampDebug( QString( "DSO-6082BE configure: vdiv %1/%2 dc %3/%4 rate id %5" )
                            .arg( dso6082Settings.vdiv[ 0 ] )
                            .arg( dso6082Settings.vdiv[ 1 ] )
                            .arg( dso6082Settings.dc[ 0 ] )
                            .arg( dso6082Settings.dc[ 1 ] )
                            .arg( dso6082Settings.samplerateId ) );
        errorCode = dso6082->configure( dso6082Settings );
        if ( errorCode < 0 ) {
            qWarning() << "DSO-6082BE: configuration failed:" << libUsbErrorString( errorCode );
            dp->clear();
            return 0;
        }
        dso6082Configured = true;
        dso6082Applied = dso6082Settings;
    }
    const unsigned samples = rawSamplesize / channels;
    if ( samples > Hantek::Dso6082::BLOCK_SAMPLES )
        qWarning() << "DSO-6082BE: requested" << samples << "samples per channel, block has" << Hantek::Dso6082::BLOCK_SAMPLES;
    errorCode = dso6082->acquire( dp->data(), samples, channels, [ this ]() { return !hdc->capturing || !hdc->samplingStarted; } );
    if ( errorCode < 0 ) {
        if ( errorCode == LIBUSB_ERROR_NO_DEVICE )
            device->disconnectFromDevice();
        qWarning() << "DSO-6082BE: getting sample data failed:" << libUsbErrorString( errorCode );
        dso6082Configured = false; // resend the configuration with the next block
        dp->clear();
        return 0;
    }
    hdc->raw.received = unsigned( errorCode );
    return unsigned( errorCode );
}


unsigned CapturingThread::getDemoSamples() {
    const uint8_t binaryOffset = 0x80; // ADC format: binary offset
    const int8_t V_zero = 0;           // ADC = 0V
    const int8_t V_plus_1 = 25;        // ADC = 1V
    const int8_t V_plus_2 = 50;        // ADC = 2V
    const int8_t V_minus_1 = -25;      // ADC = -1V
    const int8_t V_minus_2 = -50;      // ADC = -2V
    const int gain1 = int( gainValue[ 0 ] );
    const int gain2 = int( gainValue[ 1 ] );
    static int ch1 = 0;
    static int ch2 = 0;
    static int counter = 0;
    unsigned received = 0;
    hdc->raw.received = 0;
    // timestampDebug( QString( "Request dummy packet %1: %2 bytes" ).arg( tag ).arg( rawSamplesize ) );
    int deltaT = 99;
    // deltaT (=99) defines the frequency of the dummy signals:
    // ch1 = 1 kHz and ch2 = 500 Hz
    // uncomment the next two lines to disable sample slowdown for low sample rates
    // if ( samplerate < 10e6 )
    //    deltaT = int( round( deltaT * samplerate / 10e6 ) );
    // adapt demo samples for high sample rates >10 MS/s
    if ( samplerate > 10e6 )
        deltaT = int( round( deltaT * samplerate / 10e6 ) );
    const unsigned packetLength = 512 * 78; // 50 blocks for one screen width of 20000
    unsigned block = 0;
    dp->resize( rawSamplesize, binaryOffset );
    auto end = dp->end();
    // unsigned packet = 0;
    // bool couplingAC1 = hdc->scope->coupling( 0, hdc->specification ) == Dso::Coupling::AC; // not yet used
    bool couplingAC2 = hdc->scope->coupling( 1, hdc->specification ) == Dso::Coupling::AC;
    for ( auto it = dp->begin(); it != end; ++it ) {
        if ( ++counter >= deltaT ) {
            counter = 0;
            if ( --ch1 < V_minus_2 ) {
                ch1 = V_plus_2;
                if ( couplingAC2 )
                    ch2 = ch2 <= V_zero ? V_plus_1 : V_minus_1; // -1V <-> +1V
                else
                    ch2 = ch2 <= V_plus_1 ? V_plus_2 : V_zero; // 0V <-> 2V
            }
        }
        *it = uint8_t( qBound( 0, ch1 * gain1 + binaryOffset, 0xFF ) ); // clip if outside 8bit range
        ++received;
        if ( 2 == channels ) {
            *++it = uint8_t( qBound( 0, ch2 * gain2 + binaryOffset, 0xFF ) ); // clip ..
            ++received;
        }
        if ( ( block += channels ) >= packetLength ) {
            // ++packet;
            block = 0;
            hdc->raw.received = received;
            QThread::usleep( unsigned( 1e6 * packetLength / channels / samplerate ) );
            if ( !hdc->capturing || !hdc->isDeviceAvailable() )
                break;
            QReadLocker deviceLocker( &hdc->scopeDeviceLock );
            if ( hdc->scopeDevice && hdc->scopeDevice->hasStopped() )
                break;
        }
    }
    // timestampDebug( QString( "Received dummy packet %1: %2 bytes" ).arg( packet ).arg( rawSamplesize ) );
    return received;
}
