// SPDX-License-Identifier: GPL-2.0-or-later

// Hardware test of the C++ implementation (hantekprotocol/dso6082, hantekdso/dso6082device) through
// ScopeDevice, i.e. the code path OpenHantek uses. Needs a DSO-6082BE with loaded firmware,
// the probe of CH1 (1x) on the probe compensation output and CH2 open; skipped otherwise.
// utils/dso6082be/test_hardware.py covers the protocol in more depth with a Python driver.

#include "hantekdso/dso6082device.h"
#include "hantekdso/dsomodel.h"
#include "hantekdso/models/modelDEMO.h"
#include "hantekprotocol/dso6082.h"
#include "usb/scopedevice.h"

#include <QElapsedTimer>
#include <QTest>

#include <algorithm>
#include <memory>
#include <numeric>

using Hantek::Dso6082;

// ScopeDevice needs a model; the real models pull in the whole application (HantekDsoControl).
ModelDEMO::ModelDEMO() : DSOModel( ID, 0, 0, 0, 0, 0, "", "Demo", Dso::ControlSpecification( 2 ) ) {}
void ModelDEMO::applyRequirements( HantekDsoControl * ) const {}

namespace {
struct TestModel6082 : public DSOModel {
    TestModel6082()
        : DSOModel( 0x6082, 0x04b5, 0x6081, 0x04b4, 0x6081, 0, "dso6082be", "DSO-6082BE", Dso::ControlSpecification( 2 ) ) {}
    void applyRequirements( HantekDsoControl * ) const override {}
};

constexpr double CAL_FREQUENCY = 1000.0; // probe compensation output, measured 999.4 Hz
constexpr int ZERO = 128;

std::vector< uint8_t > channel( const std::vector< uint8_t > &data, unsigned ch ) {
    std::vector< uint8_t > out;
    for ( size_t i = ch; i < data.size(); i += 2 )
        out.push_back( data[ i ] );
    return out;
}

double mean( const std::vector< uint8_t > &x ) { return std::accumulate( x.begin(), x.end(), 0.0 ) / double( x.size() ); }

// rising edges with hysteresis (30 % / 70 % of the amplitude)
std::vector< unsigned > risingEdges( const std::vector< uint8_t > &x ) {
    auto [ lo, hi ] = std::minmax_element( x.begin(), x.end() );
    const double low = *lo + 0.3 * ( *hi - *lo ), high = *lo + 0.7 * ( *hi - *lo );
    std::vector< unsigned > edges;
    int state = -1;
    for ( unsigned i = 0; i < x.size(); ++i ) {
        if ( x[ i ] <= low )
            state = 0;
        else if ( x[ i ] >= high ) {
            if ( state == 0 )
                edges.push_back( i );
            state = 1;
        }
    }
    return edges;
}

std::vector< unsigned > periods( const std::vector< uint8_t > &x ) {
    auto e = risingEdges( x );
    std::vector< unsigned > p;
    for ( size_t i = 1; i < e.size(); ++i )
        p.push_back( e[ i ] - e[ i - 1 ] );
    return p;
}

unsigned median( std::vector< unsigned > v ) {
    std::nth_element( v.begin(), v.begin() + long( v.size() / 2 ), v.end() );
    return v[ v.size() / 2 ];
}
} // namespace


class TestDso6082Hardware : public QObject {
    Q_OBJECT

    libusb_context *context = nullptr;
    TestModel6082 model;
    std::unique_ptr< ScopeDevice > device;
    std::unique_ptr< Dso6082Device > scope;
    std::vector< uint8_t > data = std::vector< uint8_t >( 2 * Dso6082::BLOCK_SAMPLES );

    std::vector< uint8_t > capture( const Dso6082::Settings &settings ) {
        if ( scope->configure( settings ) < 0 )
            return {};
        int n = scope->acquire( data.data(), Dso6082::BLOCK_SAMPLES, 2, [] { return false; } );
        if ( n != int( data.size() ) )
            return {};
        return data;
    }

  private slots:
    void initTestCase() {
        if ( libusb_init( &context ) != LIBUSB_SUCCESS )
            QSKIP( "libusb not available" );
        libusb_device **list = nullptr;
        ssize_t count = libusb_get_device_list( context, &list );
        for ( ssize_t i = 0; i < count && !device; ++i ) {
            libusb_device_descriptor descriptor;
            if ( libusb_get_device_descriptor( list[ i ], &descriptor ) == LIBUSB_SUCCESS && descriptor.idVendor == 0x04b5 &&
                 descriptor.idProduct == 0x6081 )
                device.reset( new ScopeDevice( &model, list[ i ], context ) );
        }
        libusb_free_device_list( list, 0 );
        if ( !device )
            QSKIP( "no DSO-6082BE with firmware (04b5:6081) connected" );
        QString error;
        QVERIFY2( device->connectDevice( error ), qPrintable( error ) );
        scope.reset( new Dso6082Device( device.get() ) );
        scope->flush();
    }

    void cleanupTestCase() {
        scope.reset();
        device.reset();
        if ( context )
            libusb_exit( context );
    }

    void calibration() {
        QVERIFY( scope->readCalibration() == 88 );
        QVERIFY( scope->hasValidCalibration() );
    }

    void channelsAndZeroLine() {
        Dso6082::Settings s; // 1 V/div both, 1 MS/s
        auto block = capture( s );
        QVERIFY( !block.empty() );
        auto ch1 = channel( block, 0 ), ch2 = channel( block, 1 );
        auto [ lo1, hi1 ] = std::minmax_element( ch1.begin(), ch1.end() );
        QVERIFY2( *hi1 - *lo1 > 30, "CH1 must show the probe compensation signal" );
        QVERIFY2( std::abs( mean( ch2 ) - ZERO ) < 3, "open CH2 must sit at 0x80" );
    }

    void zeroLineAllRanges() {
        Dso6082::Settings s;
        s.samplerateId = 9;
        for ( uint8_t v = 0; v < Dso6082::VDIV_STEPS; ++v ) {
            s.vdiv[ 1 ] = v;
            auto block = capture( s );
            QVERIFY( !block.empty() );
            QVERIFY2( std::abs( mean( channel( block, 1 ) ) - ZERO ) < 3, qPrintable( QString( "vdiv %1" ).arg( v ) ) );
        }
    }

    void couplingAcDc() {
        Dso6082::Settings s;
        s.samplerateId = 9;
        auto dc = channel( capture( s ), 0 );
        s.dc[ 0 ] = false;
        capture( s ); // let the coupling capacitor settle
        auto ac = channel( capture( s ), 0 );
        QVERIFY( mean( dc ) > ZERO + 15 );
        QVERIFY( std::abs( mean( ac ) - ZERO ) < 5 );
    }

    void ringBufferIsRotated() {
        // a rotation error shows up as one period that is off by up to a whole period
        Dso6082::Settings s; // 1 MS/s: 32 periods per block
        for ( int i = 0; i < 5; ++i ) {
            auto p = periods( channel( capture( s ), 0 ) );
            QVERIFY( p.size() > 20 );
            const unsigned m = median( p );
            for ( unsigned t : p )
                QVERIFY2( std::abs( int( t ) - int( m ) ) <= int( m / 100 ), qPrintable( QString( "period %1 vs %2" ).arg( t ).arg( m ) ) );
        }
    }

    void samplerates() {
        const auto &rates = Dso6082::samplerates();
        for ( uint8_t id = 0; id < rates.size(); ++id ) {
            if ( rates[ id ].samplerate > 10e6 ) // less than three periods in the block
                continue;
            Dso6082::Settings s;
            s.samplerateId = id;
            auto p = periods( channel( capture( s ), 0 ) );
            QVERIFY( p.size() >= 2 );
            const double f = rates[ id ].samplerate / median( p );
            QVERIFY2( std::abs( f - CAL_FREQUENCY ) / CAL_FREQUENCY < 0.005,
                      qPrintable( QString( "%1 S/s: %2 Hz" ).arg( rates[ id ].samplerate ).arg( f ) ) );
        }
    }

    void blockRate() {
        // configure once, then capture: at 1 MS/s a block covers 32.8 ms, the USB overhead must stay small
        Dso6082::Settings s;
        QVERIFY( scope->configure( s ) >= 0 );
        QElapsedTimer timer;
        timer.start();
        const int blocks = 10;
        for ( int i = 0; i < blocks; ++i )
            QVERIFY( scope->acquire( data.data(), Dso6082::BLOCK_SAMPLES, 2, [] { return false; } ) == int( data.size() ) );
        const double perBlock = double( timer.elapsed() ) / blocks;
        qInfo( "%.1f ms per block at 1 MS/s (32.8 ms of data)", perBlock );
        QVERIFY( perBlock < 100 );
    }
};

QTEST_GUILESS_MAIN( TestDso6082Hardware )
#include "test_dso6082_hardware.moc"
