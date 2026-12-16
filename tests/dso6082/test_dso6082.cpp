// SPDX-License-Identifier: GPL-2.0-or-later

// Unit tests for the DSO-6082BE protocol encoding.
//
// The expected byte sequences were recorded by running the Hantek SDK DLLs (SDK6082BEDLL.dll,
// DSO6082BEUSB.dll) in an x86 emulator and logging every USB transfer they issued. Where the SDK
// and the hardware disagree, the hardware measurement wins; those cases are marked below.

#include "hantekprotocol/dso6082.h"

#include <QTest>

using Hantek::Dso6082;
using Bytes = std::vector< uint8_t >;

namespace {
QString str( const Bytes &bytes ) {
    QStringList l;
    for ( uint8_t b : bytes )
        l << QString( "%1" ).arg( b, 2, 16, QChar( '0' ) );
    return l.join( ' ' );
}

// offset calibration as read from a real DSO-6082BE (vendor request 0xA2, value 0x08)
const uint16_t deviceCalibration[ Dso6082::CAL_PAIRS ][ 2 ] = {
    { 75, 165 }, { 75, 165 }, { 75, 165 }, { 75, 165 }, { 75, 165 }, { 75, 165 }, { 75, 165 },
    { 75, 165 }, { 75, 165 }, { 76, 168 }, { 75, 166 }, { 75, 166 }, { 77, 167 }, { 75, 166 },
    { 75, 166 }, { 77, 167 }, { 75, 166 }, { 75, 166 }, { 93, 200 }, { 91, 199 },
};

Bytes calibrationReply() {
    Bytes reply;
    for ( const auto &pair : deviceCalibration )
        for ( uint16_t w : pair ) {
            reply.push_back( uint8_t( w >> 8 ) );
            reply.push_back( uint8_t( w ) );
        }
    for ( uint16_t w : { 10756, 10847, 14, 69 } ) { // 4 more words follow, meaning unknown
        reply.push_back( uint8_t( w >> 8 ) );
        reply.push_back( uint8_t( w ) );
    }
    return reply;
}
} // namespace


class TestDso6082 : public QObject {
    Q_OBJECT

  private slots:
    void beginCommand() { QCOMPARE( str( Dso6082::beginCommandPayload() ), QString( "0f 03 03 03 00 00 00 00 00 00" ) ); }

    void samplerateTable() {
        const auto &rates = Dso6082::samplerates();
        QCOMPARE( rates.size(), size_t( 14 ) );
        for ( size_t i = 1; i < rates.size(); ++i )
            QVERIFY( rates[ i ].samplerate < rates[ i - 1 ].samplerate ); // OpenHantek expects a sorted list
        for ( const auto &r : rates )
            if ( r.mode == 2 ) // divider mode: 100 MS/s / ( d + 2 ), verified on the hardware
                QCOMPARE( 100e6 / ( r.divider + 2 ), r.samplerate );
    }

    void samplerateCommand_data() {
        QTest::addColumn< int >( "id" );
        QTest::addColumn< QString >( "expected" );
        // recorded from the SDK (dsoSetTimeDIV)
        QTest::newRow( "250 MS/s" ) << 0 << "0e 00 05 00 00 00 00 00 00 00";
        QTest::newRow( "100 MS/s" ) << 1 << "0e 00 07 00 00 00 00 00 00 00";
        QTest::newRow( "50 MS/s" ) << 2 << "0e 00 06 00 ff ff 00 00 01 00";
        QTest::newRow( "25 MS/s" ) << 3 << "0e 00 02 00 fd ff 00 00 ff ff";
        QTest::newRow( "10 MS/s" ) << 4 << "0e 00 02 00 f7 ff 00 00 fc ff";
        QTest::newRow( "2.5 MS/s" ) << 6 << "0e 00 02 00 d9 ff 00 00 ed ff";
        QTest::newRow( "1 MS/s" ) << 7 << "0e 00 02 00 9d ff 00 00 cf ff";
        QTest::newRow( "500 kS/s" ) << 8 << "0e 00 02 00 39 ff 00 00 9d ff";
        QTest::newRow( "250 kS/s" ) << 9 << "0e 00 02 00 71 fe 00 00 39 ff";
        QTest::newRow( "100 kS/s" ) << 10 << "0e 00 02 00 19 fc 00 00 0d fe";
        // Not from the SDK: it uses mode 6 for 5 MS/s and slightly different dividers below
        // 100 kS/s. These values follow the divider formula that was measured on the hardware
        // (utils/dso6082be/test_hardware.py, test_samplerate).
        QTest::newRow( "5 MS/s" ) << 5 << "0e 00 02 00 ed ff 00 00 f7 ff";
        QTest::newRow( "10 kS/s" ) << 13 << "0e 00 02 00 f1 d8 00 00 79 ec";
    }
    void samplerateCommand() {
        QFETCH( int, id );
        QFETCH( QString, expected );
        QCOMPARE( str( Dso6082::samplerateCommand( uint8_t( id ) ) ), expected );
    }

    void samplerateCommandInvalidId() {
        // an unknown id falls back to 1 MS/s instead of reading past the table
        QCOMPARE( Dso6082::samplerateCommand( 200 ), Dso6082::samplerateCommand( 7 ) );
    }

    void gainCommand_data() {
        QTest::addColumn< int >( "v1" );
        QTest::addColumn< int >( "v2" );
        QTest::addColumn< QString >( "expected" );
        // recorded from the SDK (dsoSetVoltDIV)
        QTest::newRow( "10mV/5V" ) << 0 << 8 << "07 0f 38 00 00 00 00 00";
        QTest::newRow( "20mV/2V" ) << 1 << 7 << "07 0f 35 00 00 00 00 00";
        QTest::newRow( "50mV/1V" ) << 2 << 6 << "07 0f 32 00 00 00 00 00";
        QTest::newRow( "100mV/500mV" ) << 3 << 5 << "07 0f 38 00 00 00 00 00";
        QTest::newRow( "200mV/200mV" ) << 4 << 4 << "07 0f 35 00 00 00 00 00";
        QTest::newRow( "1V/50mV" ) << 6 << 2 << "07 0f 38 00 00 00 00 00";
        QTest::newRow( "5V/10mV" ) << 8 << 0 << "07 0f 32 00 00 00 00 00";
    }
    void gainCommand() {
        QFETCH( int, v1 );
        QFETCH( int, v2 );
        QFETCH( QString, expected );
        QCOMPARE( str( Dso6082::gainCommand( uint8_t( v1 ), uint8_t( v2 ) ) ), expected );
    }

    void relayPulses() {
        // the SDK sends the complete sequence on the first call:
        // CH1 10 mV DC, CH2 5 V AC
        Dso6082::Settings s;
        s.vdiv[ 0 ] = 0;
        s.vdiv[ 1 ] = 8;
        s.dc[ 0 ] = true;
        s.dc[ 1 ] = false;
        QCOMPARE( str( Dso6082::relayPulses( Dso6082::relayBits( s ) ) ), QString( "fe 02 04 f7 20 bf 80 00" ) );
    }

    void relayBits_data() {
        QTest::addColumn< int >( "v1" );
        QTest::addColumn< int >( "v2" );
        QTest::addColumn< bool >( "dc1" );
        QTest::addColumn< bool >( "dc2" );
        QTest::addColumn< int >( "expected" );
        // attenuators switch at 100 mV/div (v >= 3) and 1 V/div (v >= 6), bit 2 = internal trigger
        // coupling: set = AC, clear = DC (checked on the hardware with the probe compensation signal)
        QTest::newRow( "10mV DC both" ) << 0 << 0 << true << true << 0x04;
        QTest::newRow( "100mV" ) << 3 << 3 << true << true << ( 0x04 | 0x40 | 0x20 );
        QTest::newRow( "1V" ) << 6 << 6 << true << true << ( 0x04 | 0x40 | 0x20 | 0x01 | 0x02 );
        QTest::newRow( "5V CH1 only" ) << 8 << 0 << true << true << ( 0x04 | 0x40 | 0x01 );
        QTest::newRow( "AC CH1" ) << 0 << 0 << false << true << ( 0x04 | 0x08 );
        QTest::newRow( "AC CH2" ) << 0 << 0 << true << false << ( 0x04 | 0x80 );
    }
    void relayBits() {
        QFETCH( int, v1 );
        QFETCH( int, v2 );
        QFETCH( bool, dc1 );
        QFETCH( bool, dc2 );
        QFETCH( int, expected );
        Dso6082::Settings s;
        s.vdiv[ 0 ] = uint8_t( v1 );
        s.vdiv[ 1 ] = uint8_t( v2 );
        s.dc[ 0 ] = dc1;
        s.dc[ 1 ] = dc2;
        QCOMPARE( int( Dso6082::relayBits( s ) ), expected );
    }

    void positionForZero() {
        // measured: 0 V at ADC 128.4 for position 128, 0.895 counts per step the other way round
        QCOMPARE( Dso6082::positionForZero( 128.4 ), 128u );
        QCOMPARE( Dso6082::positionForZero( 41 ), 226u );  // trace 3 divs down at 29 counts/div
        QCOMPARE( Dso6082::positionForZero( 215 ), 31u );  // trace 3 divs up
        QCOMPARE( Dso6082::positionForZero( 0 ), 255u );   // clamped
        QCOMPARE( Dso6082::positionForZero( 255 ), 0u );
    }

    void offsetDac_data() {
        QTest::addColumn< int >( "lo" );
        QTest::addColumn< int >( "hi" );
        QTest::addColumn< int >( "position" );
        QTest::addColumn< int >( "expected" );
        // recorded from the SDK (dsoSetLevelPosition) with the calibration of the test device
        QTest::newRow( "CH1 pos 0" ) << 75 << 165 << 0 << 0x0a50;
        QTest::newRow( "CH1 pos 64" ) << 75 << 165 << 64 << 0x08e6;
        QTest::newRow( "CH1 pos 128" ) << 75 << 165 << 128 << 0x077d;
        QTest::newRow( "CH1 pos 192" ) << 75 << 165 << 192 << 0x0613;
        QTest::newRow( "CH1 pos 255" ) << 75 << 165 << 255 << 0x04b0;
        QTest::newRow( "CH2 168 pos 64" ) << 76 << 168 << 64 << 0x090e;
        QTest::newRow( "CH2 168 pos 128" ) << 76 << 168 << 128 << 0x079d;
        QTest::newRow( "CH2 166 pos 128" ) << 75 << 166 << 128 << 0x0785;
        QTest::newRow( "CH2 167 pos 192" ) << 77 << 167 << 192 << 0x0633;
        QTest::newRow( "clamped" ) << 75 << 165 << 300 << 0x04b0;
    }
    void offsetDac() {
        QFETCH( int, lo );
        QFETCH( int, hi );
        QFETCH( int, position );
        QFETCH( int, expected );
        QCOMPARE( int( Dso6082::offsetDac( uint16_t( lo ), uint16_t( hi ), unsigned( position ) ) ), expected );
    }

    void offsetCommand() {
        QCOMPARE( str( Dso6082::offsetCommand( 0x077d, 0x0785, 0x0785 ) ), QString( "12 0f 7d 07 85 07 85 07" ) );
    }

    void calibrationPair() {
        // CH1 uses pairs 0..8, CH2 pairs 9..17, one per volts/div step. The SDK uses pair 7 + v for
        // CH2 (and reads outside the table for v < 2); measuring the zero line of the open CH2 input
        // on the hardware confirmed 9 + v (±1.5 counts vs. up to 4 counts with the SDK index).
        for ( uint8_t v = 0; v < Dso6082::VDIV_STEPS; ++v ) {
            QCOMPARE( Dso6082::calibrationPair( 0, v ), unsigned( v ) );
            QCOMPARE( Dso6082::calibrationPair( 1, v ), unsigned( 9 + v ) );
        }
    }

    void decodeCalibration() {
        Bytes reply = calibrationReply();
        QCOMPARE( reply.size(), size_t( 88 ) );
        uint16_t cal[ Dso6082::CAL_PAIRS ][ 2 ];
        QVERIFY( Dso6082::decodeCalibration( reply.data(), unsigned( reply.size() ), cal ) );
        for ( unsigned p = 0; p < Dso6082::CAL_PAIRS; ++p ) {
            QCOMPARE( cal[ p ][ 0 ], deviceCalibration[ p ][ 0 ] );
            QCOMPARE( cal[ p ][ 1 ], deviceCalibration[ p ][ 1 ] );
        }
    }

    void decodeCalibrationInvalid() {
        uint16_t cal[ Dso6082::CAL_PAIRS ][ 2 ];
        Bytes reply = calibrationReply();
        QVERIFY( !Dso6082::decodeCalibration( reply.data(), 40, cal ) ); // too short
        Bytes erased( 88, 0xff );                                         // erased EEPROM
        QVERIFY( !Dso6082::decodeCalibration( erased.data(), unsigned( erased.size() ), cal ) );
        std::swap( reply[ 1 ], reply[ 3 ] ); // min > max
        QVERIFY( !Dso6082::decodeCalibration( reply.data(), unsigned( reply.size() ), cal ) );
    }

    void decodePosition_data() {
        QTest::addColumn< int >( "raw" );
        QTest::addColumn< int >( "expected" );
        // bytes 2..3 of the capture state reply and the position of the discontinuity found in the
        // block captured with it (hardware measurement with the probe compensation signal)
        QTest::newRow( "0x055d" ) << 0x055d << 1641;
        QTest::newRow( "0x0929" ) << 0x0929 << 3633;
        QTest::newRow( "0x228b" ) << 0x228b << 15602;
        QTest::newRow( "0x4a67" ) << 0x4a67 << 29626;
        QTest::newRow( "0x3547" ) << 0x3547 << 9850;
        QTest::newRow( "zero" ) << 0 << 0;
        QTest::newRow( "gray 1" ) << 1 << 1;
        QTest::newRow( "gray 3" ) << 3 << 2;
        QTest::newRow( "gray 2" ) << 2 << 3;
    }
    void decodePosition() {
        QFETCH( int, raw );
        QFETCH( int, expected );
        QCOMPARE( int( Dso6082::decodePosition( uint16_t( raw ) ) ), expected );
    }

    void decodePositionIsInverseOfGrayCode() {
        for ( unsigned i = 0; i < Dso6082::BLOCK_SAMPLES; ++i )
            QCOMPARE( Dso6082::decodePosition( uint16_t( i ^ ( i >> 1 ) ) ), i );
    }

    void deinterleave() {
        // the scope sends byte pairs CH2, CH1 (checked on the hardware: CH1 carries the probe
        // compensation signal in the odd bytes, the open CH2 input stays at 0x80)
        Bytes block( 2 * Dso6082::BLOCK_SAMPLES );
        for ( unsigned i = 0; i < Dso6082::BLOCK_SAMPLES; ++i ) {
            block[ 2 * i ] = uint8_t( 0x80 + i );     // CH2
            block[ 2 * i + 1 ] = uint8_t( 0x10 + i ); // CH1
        }
        const unsigned last = Dso6082::BLOCK_SAMPLES - 1;
        Bytes out( 6 );
        // newest sample at the end of the buffer: no rotation, the last 3 samples are used
        QCOMPARE( Dso6082::deinterleave( block.data(), last, 3, 2, out.data() ), 6u );
        QCOMPARE( str( out ), str( { uint8_t( 0x10 + last - 2 ), uint8_t( 0x80 + last - 2 ), uint8_t( 0x10 + last - 1 ),
                                     uint8_t( 0x80 + last - 1 ), uint8_t( 0x10 + last ), uint8_t( 0x80 + last ) } ) );
        Bytes single( 3 );
        QCOMPARE( Dso6082::deinterleave( block.data(), 2, 3, 1, single.data() ), 3u );
        QCOMPARE( str( single ), QString( "10 11 12" ) );
    }

    void deinterleaveRingBuffer() {
        // newest sample at index 4: the full block starts with sample 5 and wraps around
        Bytes block( 2 * Dso6082::BLOCK_SAMPLES );
        for ( unsigned i = 0; i < Dso6082::BLOCK_SAMPLES; ++i )
            block[ 2 * i + 1 ] = uint8_t( i );
        Bytes out( Dso6082::BLOCK_SAMPLES );
        QCOMPARE( Dso6082::deinterleave( block.data(), 4, Dso6082::BLOCK_SAMPLES, 1, out.data() ), Dso6082::BLOCK_SAMPLES );
        QCOMPARE( int( out[ 0 ] ), 5 );
        QCOMPARE( int( out[ Dso6082::BLOCK_SAMPLES - 5 ] ), 0 ); // wrap around
        QCOMPARE( int( out[ Dso6082::BLOCK_SAMPLES - 1 ] ), 4 ); // newest sample last
        for ( unsigned i = 1; i < Dso6082::BLOCK_SAMPLES; ++i )
            QCOMPARE( uint8_t( out[ i ] - out[ i - 1 ] ), uint8_t( 1 ) ); // continuous
    }
};

QTEST_APPLESS_MAIN( TestDso6082 )
#include "test_dso6082.moc"
