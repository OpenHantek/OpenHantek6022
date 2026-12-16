// SPDX-License-Identifier: GPL-2.0-or-later

#include "mcpserver.h"

#include "docks/HorizontalDock.h"
#include "docks/SpectrumDock.h"
#include "docks/TriggerDock.h"
#include "docks/VoltageDock.h"
#include "dsosettings.h"
#include "dsowidget.h"
#include "hantekdso/hantekdsocontrol.h"
#include "hantekdso/mathmodes.h"
#include "mainwindow.h"
#include "post/ppresult.h"
#include "widgets/levelslider.h"
#include "viewconstants.h"

#include "glscope.h"

#include <QBuffer>
#include <QPainter>
#include <QCheckBox>
#include <QComboBox>
#include <QJsonDocument>
#include <QSpinBox>

#include <algorithm>
#include <cmath>
#include <complex>

#include <fftw3.h>

#ifndef VERSION
#define VERSION "unknown"
#endif

namespace {

const char *const PROTOCOL_VERSION = "2025-06-18";
const QStringList SUPPORTED_PROTOCOL_VERSIONS = { "2025-06-18", "2025-03-26", "2024-11-05" };

const QStringList TRIGGER_MODE_NAMES = { "auto", "normal", "single", "roll" }; // Dso::TriggerMode order
const QStringList SLOPE_NAMES = { "rising", "falling", "both" };              // Dso::Slope order
const QStringList COUPLING_NAMES = { "DC", "AC", "GND" };                     // Dso::Coupling order
// Dso::MathMode order; ASCII and untranslated, unlike Dso::mathModeString()
const QStringList MATH_MODE_NAMES = { "CH1+CH2",   "CH1-CH2",    "CH2-CH1",    "CH1*CH2",   "CH1&CH2",  "/CH1&/CH2",
                                      "/CH1&CH2",  "CH1&/CH2",   "CH1^CH2",    "CH1==CH2",  "CH1>CH2",  "CH1<CH2",
                                      "CH1 LP10",  "CH2 LP10",   "CH1 LP100",  "CH2 LP100", "CH1^2",    "CH2^2",
                                      "CH1 AC",    "CH2 AC",     "CH1 DC",     "CH2 DC",    "|CH1|",    "|CH2|",
                                      "sign CH1",  "sign CH2",   "sign AC CH1", "sign AC CH2", "trig CH1", "trig CH2" };

QJsonObject textResult( const QString &text, bool isError = false ) {
    return QJsonObject{ { "content", QJsonArray{ QJsonObject{ { "type", "text" }, { "text", text } } } }, { "isError", isError } };
}

QJsonObject jsonResult( const QJsonObject &object ) {
    return textResult( QString::fromUtf8( QJsonDocument( object ).toJson( QJsonDocument::Indented ) ) );
}

QJsonObject schema( const QJsonObject &properties, const QJsonArray &required = QJsonArray() ) {
    QJsonObject s{ { "type", "object" }, { "properties", properties } };
    if ( !required.isEmpty() )
        s[ "required" ] = required;
    return s;
}

QJsonObject number( const QString &description ) { return QJsonObject{ { "type", "number" }, { "description", description } }; }

QJsonObject boolean( const QString &description ) { return QJsonObject{ { "type", "boolean" }, { "description", description } }; }

QJsonObject choice( const QStringList &values, const QString &description ) {
    return QJsonObject{ { "type", "string" }, { "enum", QJsonArray::fromStringList( values ) }, { "description", description } };
}

QJsonObject channelProperty() {
    return QJsonObject{ { "type", "integer" }, { "minimum", 1 }, { "description", "Channel number, 1 = CH1" } };
}

QJsonObject channelOrMathProperty() {
    return QJsonObject{ { "type", "integer" },
                        { "minimum", 1 },
                        { "description", "Channel number, 1 = CH1; the last number (3 on a two channel scope) is MATH" } };
}

/// Amplitude (peak) of the component at `frequency` in `samples`, Hann window, by a direct DFT.
double toneAmplitude( const std::vector< double > &samples, double interval, double frequency ) {
    const size_t n = samples.size();
    double mean = 0;
    for ( double v : samples )
        mean += v;
    mean /= double( n );
    std::complex< double > sum = 0;
    double windowSum = 0;
    for ( size_t i = 0; i < n; ++i ) {
        double w = 0.5 - 0.5 * std::cos( 2 * M_PI * double( i ) / double( n - 1 ) );
        windowSum += w;
        sum += w * ( samples[ i ] - mean ) * std::polar( 1.0, -2 * M_PI * frequency * interval * double( i ) );
    }
    return 2 * std::abs( sum ) / windowSum;
}

/// Index of the entry closest to `value` on a logarithmic scale, or -1 if none is within 2 %.
// The volts/div steps the device offers: the generic list of the settings can be longer than the
// gain table of the model (10 V/div is in the list, no model has it), and the GUI offers only these.
std::vector< double > offeredGainSteps( const DsoSettingsScope &scope, const Dso::ControlSpecification *spec ) {
    std::vector< double > steps = scope.gainSteps;
    if ( steps.size() > spec->gain.size() )
        steps.resize( spec->gain.size() );
    return steps;
}


int closestStep( const std::vector< double > &steps, double factor, double value ) {
    int best = -1;
    double bestDistance = 0.02;
    for ( size_t i = 0; i < steps.size(); ++i ) {
        double distance = std::fabs( std::log( steps[ i ] * factor / value ) );
        if ( distance < bestDistance ) {
            bestDistance = distance;
            best = int( i );
        }
    }
    return best;
}

} // namespace


McpServer::McpServer( MainWindow *mainWindow, DsoSettings *settings, HantekDsoControl *dsoControl, bool headless,
                      QObject *parent )
    : QObject( parent ), mainWindow( mainWindow ), settings( settings ), dsoControl( dsoControl ), headless( headless ) {}


void McpServer::setResult( std::shared_ptr< PPresult > newResult ) { result = newResult; }


QByteArray McpServer::handleMessage( const QByteArray &message ) {
    QJsonParseError parseError;
    QJsonDocument document = QJsonDocument::fromJson( message, &parseError );
    QJsonObject reply{ { "jsonrpc", "2.0" } };
    if ( parseError.error != QJsonParseError::NoError || !document.isObject() ) {
        reply[ "id" ] = QJsonValue::Null;
        reply[ "error" ] = QJsonObject{ { "code", -32700 }, { "message", "Parse error" } };
        return QJsonDocument( reply ).toJson( QJsonDocument::Compact );
    }
    QJsonObject request = document.object();
    QString method = request.value( "method" ).toString();
    if ( !request.contains( "id" ) ) // notification or a reply to us: nothing to answer
        return QByteArray();

    bool ok = true;
    int errorCode = 0;
    QString errorText;
    QJsonObject result = dispatch( method, request.value( "params" ).toObject(), ok, errorCode, errorText );
    reply[ "id" ] = request.value( "id" );
    if ( ok )
        reply[ "result" ] = result;
    else
        reply[ "error" ] = QJsonObject{ { "code", errorCode }, { "message", errorText } };
    return QJsonDocument( reply ).toJson( QJsonDocument::Compact );
}


QJsonObject McpServer::dispatch( const QString &method, const QJsonObject &params, bool &ok, int &errorCode,
                                 QString &errorText ) {
    if ( method == "initialize" ) {
        QString requested = params.value( "protocolVersion" ).toString();
        QString instructions =
            "OpenHantek6022 controls a USB oscilloscope. Call get_state first: it lists channels, the selectable "
            "volts/div, time base and trigger. get_measurements gives Vpp, DC, RMS and frequency per channel as numbers, "
            "get_waveform the voltage samples of a channel. ";
        if ( headless )
            instructions +=
                "OpenHantek runs headless: there is no window and nobody watches the scope. Do not expect screenshots: "
                "the screenshot tool only returns a simplified software rendering of the scope screen. To evaluate or "
                "show results, record a measurement series with get_measurements and get_waveform and plot it, "
                "e.g. with Python and matplotlib.";
        else
            instructions += "The user watches the OpenHantek window: changes act like operating the GUI and are visible to "
                            "the user. screenshot shows what the user sees. For evaluations, record a measurement series "
                            "with get_measurements and get_waveform and plot it, e.g. with Python and matplotlib.";
        return QJsonObject{
            { "protocolVersion", SUPPORTED_PROTOCOL_VERSIONS.contains( requested ) ? requested : PROTOCOL_VERSION },
            { "capabilities", QJsonObject{ { "tools", QJsonObject{ { "listChanged", false } } } } },
            { "serverInfo", QJsonObject{ { "name", "OpenHantek6022" }, { "version", QString( VERSION ) } } },
            { "instructions", instructions } };
    }
    if ( method == "ping" )
        return QJsonObject();
    if ( method == "tools/list" )
        return QJsonObject{ { "tools", toolList() } };
    if ( method == "tools/call" )
        return callTool( params.value( "name" ).toString(), params.value( "arguments" ).toObject() );
    ok = false;
    errorCode = -32601;
    errorText = "Method not found: " + method;
    return QJsonObject();
}


QJsonArray McpServer::toolList() const {
    return QJsonArray{
        QJsonObject{ { "name", "get_state" },
                     { "description", "Device, sampling state, channel settings, time base and trigger settings, "
                                      "including the selectable volts/div steps." },
                     { "inputSchema", schema( QJsonObject() ) } },
        QJsonObject{ { "name", "get_measurements" },
                     { "description", "Latest measurements per channel: Vpp, min, max, DC, AC RMS, RMS, frequency, pulse widths, "
                                      "whether the trace is valid (not clipped) and whether the software trigger triggered." },
                     { "inputSchema", schema( QJsonObject() ) } },
        QJsonObject{ { "name", "get_waveform" },
                     { "description", "Latest voltage samples of one channel, reduced to at most max_points by taking every n-th "
                                      "sample. Returns the time between the returned points and the trigger index." },
                     { "inputSchema",
                       schema( QJsonObject{ { "channel", channelOrMathProperty() },
                                            { "max_points", QJsonObject{ { "type", "integer" },
                                                                         { "minimum", 2 },
                                                                         { "maximum", 20000 },
                                                                         { "description", "Default 1000" } } } },
                               QJsonArray{ "channel" } ) } },
        QJsonObject{ { "name", "screenshot" },
                     { "description", "PNG image of the OpenHantek window, or of the scope screen only." },
                     { "inputSchema",
                       schema( QJsonObject{ { "area", choice( { "window", "scope" }, "Default: window" ) } } ) } },
        QJsonObject{
            { "name", "set_channel" },
            { "description", "Change one channel or the MATH channel. Omitted fields stay unchanged. volts_per_div must be "
                             "one of the steps from get_state (they include the probe factor). math_mode applies to MATH "
                             "only, coupling to CH1/CH2 only. spectrum shows the FFT trace (SP1, SP2, SPM) of the channel." },
            { "inputSchema", schema( QJsonObject{ { "channel", channelOrMathProperty() },
                                                  { "math_mode", choice( MATH_MODE_NAMES, "Operation of the MATH channel" ) },
                                                  { "spectrum", boolean( "Show the spectrum of this channel" ) },
                                                  { "enabled", boolean( "Show the channel" ) },
                                                  { "volts_per_div", number( "Vertical scale in V/div" ) },
                                                  { "coupling", choice( COUPLING_NAMES, "Input coupling, if the device has it" ) },
                                                  { "probe", number( "Probe attenuation factor, e.g. 1 or 10" ) },
                                                  { "offset_div", number( "Vertical position of the trace in divs, -4 .. 4" ) },
                                                  { "inverted", boolean( "Show the trace inverted" ) } },
                                     QJsonArray{ "channel" } ) } },
        QJsonObject{ { "name", "set_horizontal" },
                     { "description", "Change the time base (rounded down to a 1-2-5 step) and/or the sample rate. "
                                      "Setting the time base adapts the sample rate automatically." },
                     { "inputSchema", schema( QJsonObject{ { "timebase", number( "Time base in s/div, e.g. 0.001" ) },
                                                           { "samplerate", number( "Sample rate in S/s" ) },
                                                           { "frequencybase",
                                                             number( "Frequency scale of the spectrum display in Hz/div" ) } } ) } },
        QJsonObject{ { "name", "set_trigger" },
                     { "description", "Change the trigger. Omitted fields stay unchanged. level is in volts and applies to "
                                      "the trigger source channel; position is the horizontal trigger point, 0 = left edge, "
                                      "0.5 = centre, 1 = right edge." },
                     { "inputSchema", schema( QJsonObject{ { "mode", choice( TRIGGER_MODE_NAMES, "Trigger mode" ) },
                                                           { "source", channelProperty() },
                                                           { "slope", choice( SLOPE_NAMES, "Trigger edge" ) },
                                                           { "level", number( "Trigger level in V" ) },
                                                           { "position", number( "Horizontal trigger position 0 .. 1" ) } } ) } },
        QJsonObject{ { "name", "set_sampling" },
                     { "description", "Start (running = true) or stop (running = false) the acquisition, like the "
                                      "Start/Stop button." },
                     { "inputSchema", schema( QJsonObject{ { "running", boolean( "true = start, false = stop" ) } },
                                              QJsonArray{ "running" } ) } },
        QJsonObject{
            { "name", "get_spectrum" },
            { "description",
              "Spectrum of the latest record of a channel (also MATH), computed from all its samples with a Hann window. "
              "Returns the strongest peaks as frequency and amplitude (V peak and dBV), the DC value, and for each "
              "requested frequency the amplitude of exactly that component. Frequencies up to half the sample rate; "
              "faster signals (e.g. a class D PWM) fold back, so pick a sample rate well above them or ignore those "
              "lines. Resolution is about 1.5 / record length: use a slower time base for low frequencies." },
            { "inputSchema",
              schema( QJsonObject{ { "channel", channelOrMathProperty() },
                                   { "peaks", QJsonObject{ { "type", "integer" },
                                                           { "minimum", 0 },
                                                           { "maximum", 50 },
                                                           { "description", "Number of peaks, default 8" } } },
                                   { "min_frequency", number( "Ignore peaks below this frequency in Hz, default 1 bin" ) },
                                   { "max_frequency", number( "Ignore peaks above this frequency in Hz" ) },
                                   { "plot", boolean( "Also return the spectrum as a PNG image (dBV over frequency, "
                                                      "logarithmic frequency axis, peaks marked)" ) },
                                   { "frequencies", QJsonObject{ { "type", "array" },
                                                                 { "items", QJsonObject{ { "type", "number" } } },
                                                                 { "description", "Frequencies in Hz to measure exactly" } } } },
                      QJsonArray{ "channel" } ) } } };
}


QJsonObject McpServer::callTool( const QString &name, const QJsonObject &args ) {
    if ( name == "get_state" )
        return toolGetState();
    if ( name == "get_measurements" )
        return toolGetMeasurements();
    if ( name == "get_waveform" )
        return toolGetWaveform( args );
    if ( name == "screenshot" )
        return toolScreenshot( args );
    if ( name == "set_channel" )
        return toolSetChannel( args );
    if ( name == "set_horizontal" )
        return toolSetHorizontal( args );
    if ( name == "set_trigger" )
        return toolSetTrigger( args );
    if ( name == "set_sampling" )
        return toolSetSampling( args );
    if ( name == "get_spectrum" )
        return toolGetSpectrum( args );
    return textResult( "Unknown tool: " + name, true );
}


int McpServer::channelArgument( const QJsonObject &args, QString &error, bool allowMath ) const {
    unsigned channels = dsoControl->getModel()->spec()->channels + ( allowMath ? 1 : 0 );
    int channel = args.value( "channel" ).toInt( 0 ) - 1;
    if ( channel < 0 || channel >= int( channels ) ) {
        error = QString( "channel must be 1 .. %1" ).arg( channels );
        return -1;
    }
    return channel;
}


QJsonObject McpServer::toolGetState() {
    const DsoSettingsScope &scope = settings->scope;
    const Dso::ControlSpecification *spec = dsoControl->getModel()->spec();
    QJsonArray channels;
    for ( ChannelID ch = 0; ch < spec->channels; ++ch ) {
        const DsoSettingsScopeVoltage &v = scope.voltage[ ch ];
        QJsonArray steps;
        for ( double step : offeredGainSteps( scope, spec ) )
            steps.append( step * v.probeAttn );
        QJsonArray couplings;
        for ( Dso::Coupling c : spec->couplings )
            couplings.append( COUPLING_NAMES.value( int( c ) ) );
        channels.append( QJsonObject{ { "channel", int( ch ) + 1 },
                                      { "name", v.name },
                                      { "enabled", v.used },
                                      { "volts_per_div", scope.gain( ch ) },
                                      { "volts_per_div_steps", steps },
                                      { "coupling", COUPLING_NAMES.value( int( scope.coupling( ch, spec ) ) ) },
                                      { "couplings", couplings },
                                      { "probe", v.probeAttn },
                                      { "offset_div", v.offset },
                                      { "inverted", v.inverted },
                                      { "spectrum", scope.spectrum[ ch ].used },
                                      { "trigger_level", v.trigger } } );
    }
    const ChannelID mathCh = spec->channels;
    const DsoSettingsScopeVoltage &m = scope.voltage[ mathCh ];
    QJsonArray mathSteps;
    for ( double step : scope.mathGainSteps )
        mathSteps.append( step * m.probeAttn );
    QJsonObject math{ { "channel", int( mathCh ) + 1 },
                      { "name", m.name },
                      { "enabled", m.used },
                      { "mode", MATH_MODE_NAMES.value( int( m.couplingOrMathIndex ) ) },
                      { "modes", QJsonArray::fromStringList( MATH_MODE_NAMES ) },
                      { "volts_per_div", scope.gain( mathCh ) },
                      { "volts_per_div_steps", mathSteps },
                      { "offset_div", m.offset },
                      { "inverted", m.inverted },
                      { "spectrum", scope.spectrum[ mathCh ].used } };
    QJsonArray modes;
    for ( Dso::TriggerMode m : spec->triggerModes )
        modes.append( TRIGGER_MODE_NAMES.value( int( m ) ) );
    QJsonObject state{
        { "device", dsoControl->getModel()->name },
        { "demo", dsoControl->getModel()->spec()->isDemoDevice },
        { "sampling", dsoControl->isSamplingUI() },
        { "channels", channels },
        { "math", math },
        { "horizontal", QJsonObject{ { "timebase", scope.horizontal.timebase },
                                     { "samplerate", scope.horizontal.samplerate },
                                     { "frequencybase", scope.horizontal.frequencybase },
                                     { "divs", DIVS_TIME } } },
        { "vertical_divs", DIVS_VOLTAGE },
        { "trigger", QJsonObject{ { "mode", TRIGGER_MODE_NAMES.value( int( scope.trigger.mode ) ) },
                                  { "modes", modes },
                                  { "source", scope.trigger.source + 1 },
                                  { "slope", SLOPE_NAMES.value( int( scope.trigger.slope ) ) },
                                  { "level", scope.voltage[ size_t( scope.trigger.source ) ].trigger },
                                  { "position", scope.trigger.position } } } };
    return jsonResult( state );
}


QJsonObject McpServer::toolGetMeasurements() {
    if ( !result )
        return textResult( "No data yet. Is the scope sampling?", true );
    const Dso::ControlSpecification *spec = dsoControl->getModel()->spec();
    QJsonArray channels;
    for ( ChannelID ch = 0; ch <= spec->channels && ch < result->channelCount(); ++ch ) {
        if ( !settings->scope.voltage[ ch ].used )
            continue;
        const DataChannel *d = result->data( ch );
        channels.append( QJsonObject{ { "channel", int( ch ) + 1 },
                                      { "name", settings->scope.voltage[ ch ].name },
                                      { "valid", d->valid },
                                      { "vpp", d->vmax - d->vmin },
                                      { "vmin", d->vmin },
                                      { "vmax", d->vmax },
                                      { "dc", d->dc },
                                      { "ac_rms", d->ac },
                                      { "rms", d->rms },
                                      { "frequency", d->frequency },
                                      { "pulse_width1", d->pulseWidth1 },
                                      { "pulse_width2", d->pulseWidth2 },
                                      { "samples", int( d->voltage.samples.size() ) },
                                      { "sample_interval", d->voltage.interval } } );
    }
    return jsonResult( QJsonObject{ { "triggered", result->softwareTriggerTriggered },
                                    { "trigger_index", result->triggeredPosition },
                                    { "channels", channels } } );
}


QJsonObject McpServer::toolGetWaveform( const QJsonObject &args ) {
    QString error;
    int ch = channelArgument( args, error, true );
    if ( ch < 0 )
        return textResult( error, true );
    if ( !result || unsigned( ch ) >= result->channelCount() )
        return textResult( "No data yet. Is the scope sampling?", true );
    const DataChannel *d = result->data( ChannelID( ch ) );
    const std::vector< double > &samples = d->voltage.samples;
    if ( samples.empty() )
        return textResult( "No samples for this channel. Is it enabled?", true );
    int maxPoints = qBound( 2, args.value( "max_points" ).toInt( 1000 ), 20000 );
    size_t step = std::max< size_t >( 1, ( samples.size() + size_t( maxPoints ) - 1 ) / size_t( maxPoints ) );
    QJsonArray values;
    for ( size_t i = 0; i < samples.size(); i += step )
        values.append( std::round( samples[ i ] * 1e4 ) / 1e4 );
    return jsonResult( QJsonObject{ { "channel", ch + 1 },
                                    { "unit", "V" },
                                    { "interval", d->voltage.interval * double( step ) },
                                    { "trigger_index", int( result->triggeredPosition / int( step ) ) },
                                    { "values", values } } );
}


QJsonObject McpServer::toolScreenshot( const QJsonObject &args ) {
    QWidget *widget = mainWindow;
    if ( args.value( "area" ).toString() == "scope" ) {
        DsoWidget *dsoWidget = mainWindow->findChild< DsoWidget * >();
        if ( dsoWidget )
            widget = dsoWidget;
    }
    QPixmap pixmap = widget->grab();
    DsoWidget *dsoWidget = mainWindow->findChild< DsoWidget * >();
    if ( dsoWidget && dsoWidget->mainScope && !dsoWidget->mainScope->isValid() ) // no OpenGL, e.g. --headless
        paintScope( pixmap, widget, dsoWidget );
    QByteArray png;
    QBuffer buffer( &png );
    buffer.open( QIODevice::WriteOnly );
    pixmap.save( &buffer, "PNG" );
    return QJsonObject{ { "content", QJsonArray{ QJsonObject{ { "type", "image" },
                                                              { "data", QString::fromLatin1( png.toBase64() ) },
                                                              { "mimeType", "image/png" } } } },
                        { "isError", false } };
}


void McpServer::paintScope( QPixmap &pixmap, QWidget *target, DsoWidget *dsoWidget ) {
    // Without OpenGL the scope screen stays empty: draw grid and traces with QPainter instead.
    GlScope *scopeWidget = dsoWidget->mainScope;
    QRectF r( scopeWidget->mapTo( target, QPoint( 0, 0 ) ), scopeWidget->size() );
    r = r.adjusted( 0.5, 0.5, -0.5, -0.5 );
    const DsoSettingsColorValues *colors = settings->view.colors;
    auto toPixel = [ &r ]( double x, double y ) {
        return QPointF( r.left() + ( x - MARGIN_LEFT ) / DIVS_TIME * r.width(),
                        r.top() + ( MARGIN_TOP - y ) / DIVS_VOLTAGE * r.height() );
    };
    QPainter painter( &pixmap );
    painter.setRenderHint( QPainter::Antialiasing, true );
    painter.fillRect( r, colors->background );
    painter.setPen( QPen( colors->grid, 0, Qt::DotLine ) );
    for ( int x = 1; x < int( DIVS_TIME ); ++x )
        painter.drawLine( toPixel( MARGIN_LEFT + x, MARGIN_BOTTOM ), toPixel( MARGIN_LEFT + x, MARGIN_TOP ) );
    for ( int y = 1; y < int( DIVS_VOLTAGE ); ++y )
        painter.drawLine( toPixel( MARGIN_LEFT, MARGIN_BOTTOM + y ), toPixel( MARGIN_RIGHT, MARGIN_BOTTOM + y ) );
    painter.setPen( QPen( colors->axes, 0 ) );
    painter.drawLine( toPixel( 0, MARGIN_BOTTOM ), toPixel( 0, MARGIN_TOP ) );
    painter.drawLine( toPixel( MARGIN_LEFT, 0 ), toPixel( MARGIN_RIGHT, 0 ) );
    painter.setPen( QPen( colors->border, 0 ) );
    painter.drawRect( r );
    if ( !result )
        return;
    painter.setClipRect( r );
    for ( size_t ch = 0; ch < result->vaChannelVoltage.size() && ch < settings->scope.voltage.size(); ++ch ) {
        if ( !settings->scope.voltage[ ch ].used || ch >= colors->voltage.size() )
            continue;
        QPolygonF trace;
        for ( const QVector3D &point : result->vaChannelVoltage[ ch ] )
            trace << toPixel( double( point.x() ), double( point.y() ) );
        painter.setPen( QPen( colors->voltage[ ch ], 1.5 ) );
        painter.drawPolyline( trace );
    }
}


QJsonObject McpServer::toolSetChannel( const QJsonObject &args ) {
    QString error;
    int ch = channelArgument( args, error, true );
    if ( ch < 0 )
        return textResult( error, true );
    VoltageDock *dock = mainWindow->findChild< VoltageDock * >();
    DsoWidget *dsoWidget = mainWindow->findChild< DsoWidget * >();
    if ( !dock || !dsoWidget )
        return textResult( "GUI not ready", true );
    DsoSettingsScope &scope = settings->scope;
    const Dso::ControlSpecification *spec = dsoControl->getModel()->spec();
    VoltageDock::ChannelBlock &block = dock->channelBlocks[ size_t( ch ) ];
    const bool isMath = unsigned( ch ) == spec->channels;
    QStringList changed;

    if ( args.contains( "math_mode" ) ) {
        if ( !isMath )
            return textResult( "math_mode applies to the MATH channel only", true );
        int mode = MATH_MODE_NAMES.indexOf( args.value( "math_mode" ).toString() );
        if ( mode < 0 || mode >= block.miscComboBox->count() )
            return textResult( "math_mode must be one of " + MATH_MODE_NAMES.join( ", " ), true );
        block.miscComboBox->setCurrentIndex( mode );
        changed << "math_mode";
    }

    if ( args.contains( "probe" ) ) {
        double probe = args.value( "probe" ).toDouble();
        if ( probe < block.attnSpinBox->minimum() || probe > block.attnSpinBox->maximum() )
            return textResult( QString( "probe must be %1 .. %2" )
                                   .arg( block.attnSpinBox->minimum() )
                                   .arg( block.attnSpinBox->maximum() ),
                               true );
        block.attnSpinBox->setValue( int( probe ) );
        changed << "probe";
    }
    if ( args.contains( "volts_per_div" ) ) {
        double vdiv = args.value( "volts_per_div" ).toDouble();
        const std::vector< double > offered = isMath ? scope.mathGainSteps : offeredGainSteps( scope, spec );
        int index = closestStep( offered, scope.voltage[ size_t( ch ) ].probeAttn, vdiv );
        if ( index < 0 ) {
            QStringList steps;
            for ( double s : offered )
                steps << QString::number( s * scope.voltage[ size_t( ch ) ].probeAttn );
            return textResult( "volts_per_div must be one of " + steps.join( ", " ), true );
        }
        block.gainComboBox->setCurrentIndex( index );
        changed << "volts_per_div";
    }
    if ( args.contains( "coupling" ) ) {
        if ( isMath )
            return textResult( "The MATH channel has no coupling; use math_mode", true );
        int coupling = COUPLING_NAMES.indexOf( args.value( "coupling" ).toString().toUpper() );
        auto it = std::find( spec->couplings.begin(), spec->couplings.end(), Dso::Coupling( coupling ) );
        if ( coupling < 0 || it == spec->couplings.end() )
            return textResult( "This device does not offer that coupling", true );
        block.miscComboBox->setCurrentIndex( int( it - spec->couplings.begin() ) );
        changed << "coupling";
    }
    if ( args.contains( "inverted" ) ) {
        block.invertCheckBox->setChecked( args.value( "inverted" ).toBool() );
        changed << "inverted";
    }
    if ( args.contains( "enabled" ) ) {
        block.usedCheckBox->setChecked( args.value( "enabled" ).toBool() );
        changed << "enabled";
    }
    if ( args.contains( "offset_div" ) ) {
        double offset = qBound( MARGIN_BOTTOM, args.value( "offset_div" ).toDouble(), MARGIN_TOP );
        dsoWidget->updateOffset( ChannelID( ch ), offset, false, QPoint() );
        changed << "offset_div";
    }
    if ( args.contains( "spectrum" ) ) {
        SpectrumDock *spectrumDock = mainWindow->findChild< SpectrumDock * >();
        if ( !spectrumDock )
            return textResult( "GUI not ready", true );
        spectrumDock->setUsed( ChannelID( ch ), args.value( "spectrum" ).toBool() );
        changed << "spectrum";
    }
    if ( changed.isEmpty() )
        return textResult( "Nothing to change", true );
    return textResult( QString( "%1: changed %2. Now %3 V/div, %4, probe x%5, offset %6 div%7" )
                           .arg( scope.voltage[ size_t( ch ) ].name )
                           .arg( changed.join( ", " ) )
                           .arg( scope.gain( ChannelID( ch ) ) )
                           .arg( isMath ? MATH_MODE_NAMES.value( int( scope.voltage[ size_t( ch ) ].couplingOrMathIndex ) )
                                        : COUPLING_NAMES.value( int( scope.coupling( ChannelID( ch ), spec ) ) ) )
                           .arg( scope.voltage[ size_t( ch ) ].probeAttn )
                           .arg( scope.voltage[ size_t( ch ) ].offset )
                           .arg( QString( scope.voltage[ size_t( ch ) ].used ? "" : ", disabled" ) +
                                 ( scope.spectrum[ size_t( ch ) ].used ? ", spectrum on" : "" ) ) );
}


QJsonObject McpServer::toolSetHorizontal( const QJsonObject &args ) {
    HorizontalDock *dock = mainWindow->findChild< HorizontalDock * >();
    if ( !dock )
        return textResult( "GUI not ready", true );
    if ( !args.contains( "timebase" ) && !args.contains( "samplerate" ) && !args.contains( "frequencybase" ) )
        return textResult( "Nothing to change", true );
    if ( args.contains( "frequencybase" ) ) {
        SpectrumDock *spectrumDock = mainWindow->findChild< SpectrumDock * >();
        double frequencybase = args.value( "frequencybase" ).toDouble();
        if ( !spectrumDock || frequencybase <= 0 )
            return textResult( "frequencybase must be > 0", true );
        spectrumDock->setFrequencybase( frequencybase );                         // the spin box rounds to its steps
        QMetaObject::invokeMethod( spectrumDock, "frequencybaseSelected", Qt::DirectConnection, Q_ARG( double, frequencybase ) );
    }
    if ( args.contains( "timebase" ) ) {
        double timebase = args.value( "timebase" ).toDouble();
        if ( timebase <= 0 )
            return textResult( "timebase must be > 0", true );
        dock->timebaseSelected( dock->setTimebase( timebase ) );
    }
    if ( args.contains( "samplerate" ) ) {
        double samplerate = args.value( "samplerate" ).toDouble();
        if ( samplerate <= 0 )
            return textResult( "samplerate must be > 0", true );
        dock->samplerateSelected( dock->setSamplerate( samplerate ) );
    }
    return textResult( QString( "Time base %1 s/div, sample rate %2 S/s, spectrum %3 Hz/div" )
                           .arg( settings->scope.horizontal.timebase )
                           .arg( settings->scope.horizontal.samplerate )
                           .arg( settings->scope.horizontal.frequencybase ) );
}


QJsonObject McpServer::toolSetTrigger( const QJsonObject &args ) {
    TriggerDock *dock = mainWindow->findChild< TriggerDock * >();
    DsoWidget *dsoWidget = mainWindow->findChild< DsoWidget * >();
    if ( !dock || !dsoWidget )
        return textResult( "GUI not ready", true );
    DsoSettingsScope &scope = settings->scope;
    const Dso::ControlSpecification *spec = dsoControl->getModel()->spec();
    QStringList changed;

    if ( args.contains( "mode" ) ) {
        int mode = TRIGGER_MODE_NAMES.indexOf( args.value( "mode" ).toString().toLower() );
        auto it = std::find( spec->triggerModes.begin(), spec->triggerModes.end(), Dso::TriggerMode( mode ) );
        if ( mode < 0 || it == spec->triggerModes.end() )
            return textResult( "This device does not offer that trigger mode", true );
        dock->modeComboBox->setCurrentIndex( int( it - spec->triggerModes.begin() ) );
        changed << "mode";
    }
    if ( args.contains( "source" ) ) {
        int source = args.value( "source" ).toInt( 0 ) - 1;
        if ( source < 0 || source >= dock->sourceComboBox->count() )
            return textResult( QString( "source must be 1 .. %1" ).arg( dock->sourceComboBox->count() ), true );
        dock->sourceComboBox->setCurrentIndex( source );
        changed << "source";
    }
    if ( args.contains( "slope" ) ) {
        int slope = SLOPE_NAMES.indexOf( args.value( "slope" ).toString().toLower() );
        if ( slope < 0 || slope >= dock->slopeComboBox->count() )
            return textResult( "slope must be rising, falling or both", true );
        dock->slopeComboBox->setCurrentIndex( slope );
        changed << "slope";
    }
    if ( args.contains( "level" ) ) {
        ChannelID source = ChannelID( scope.trigger.source );
        double limit = scope.gain( source ) * DIVS_VOLTAGE / 2;
        double offset = scope.voltage[ source ].offset * scope.gain( source );
        double level = args.value( "level" ).toDouble();
        if ( level < -limit - offset || level > limit - offset )
            return textResult( QString( "level must be within the visible range %1 .. %2 V" )
                                   .arg( -limit - offset )
                                   .arg( limit - offset ),
                               true );
        dsoWidget->updateTriggerLevel( source, level, false, QPoint() );
        changed << "level";
    }
    if ( args.contains( "position" ) ) {
        double position = qBound( 0.0, args.value( "position" ).toDouble(), 1.0 );
        {
            const QSignalBlocker blocker( dsoWidget->mainSliders.triggerPositionSlider );
            dsoWidget->mainSliders.triggerPositionSlider->setValue( 0, position );
        }
        dsoWidget->updateTriggerPosition( 0, position, false, QPoint() );
        changed << "position";
    }
    if ( changed.isEmpty() )
        return textResult( "Nothing to change", true );
    return textResult( QString( "Trigger: changed %1. Now %2, CH%3, %4, level %5 V, position %6" )
                           .arg( changed.join( ", " ) )
                           .arg( TRIGGER_MODE_NAMES.value( int( scope.trigger.mode ) ) )
                           .arg( scope.trigger.source + 1 )
                           .arg( SLOPE_NAMES.value( int( scope.trigger.slope ) ) )
                           .arg( scope.voltage[ size_t( scope.trigger.source ) ].trigger )
                           .arg( scope.trigger.position ) );
}


QJsonObject McpServer::toolSetSampling( const QJsonObject &args ) {
    if ( !args.contains( "running" ) )
        return textResult( "running is required", true );
    bool running = args.value( "running" ).toBool();
    QMetaObject::invokeMethod( dsoControl, "enableSamplingUI", Qt::QueuedConnection, Q_ARG( bool, running ) );
    return textResult( running ? "Sampling started" : "Sampling stopped" );
}


QJsonObject McpServer::toolGetSpectrum( const QJsonObject &args ) {
    QString error;
    int ch = channelArgument( args, error, true );
    if ( ch < 0 )
        return textResult( error, true );
    if ( !result || unsigned( ch ) >= result->channelCount() )
        return textResult( "No data yet. Is the scope sampling?", true );
    const DataChannel *d = result->data( ChannelID( ch ) );
    const std::vector< double > &samples = d->voltage.samples;
    const double interval = d->voltage.interval;
    if ( samples.size() < 16 || interval <= 0 )
        return textResult( "No samples for this channel. Is it enabled?", true );

    const size_t n = samples.size();
    double mean = 0;
    for ( double v : samples )
        mean += v;
    mean /= double( n );
    // Hann window, FFT; amplitude = 2 * |X| / sum( w )
    double *in = fftw_alloc_real( n );
    fftw_complex *out = fftw_alloc_complex( n / 2 + 1 );
    double windowSum = 0;
    for ( size_t i = 0; i < n; ++i ) {
        double w = 0.5 - 0.5 * std::cos( 2 * M_PI * double( i ) / double( n - 1 ) );
        windowSum += w;
        in[ i ] = w * ( samples[ i ] - mean );
    }
    fftw_plan plan = fftw_plan_dft_r2c_1d( int( n ), in, out, FFTW_ESTIMATE );
    fftw_execute( plan );
    std::vector< double > amplitude( n / 2 + 1 );
    for ( size_t k = 0; k < amplitude.size(); ++k )
        amplitude[ k ] = 2 * std::hypot( out[ k ][ 0 ], out[ k ][ 1 ] ) / windowSum;
    fftw_destroy_plan( plan );
    fftw_free( in );
    fftw_free( out );

    const double binWidth = 1.0 / ( double( n ) * interval );
    const double nyquist = 0.5 / interval;
    size_t kMin = std::max< size_t >( 2, size_t( std::ceil( args.value( "min_frequency" ).toDouble( 0 ) / binWidth ) ) );
    size_t kMax = amplitude.size() - 2;
    if ( args.contains( "max_frequency" ) )
        kMax = std::min( kMax, size_t( args.value( "max_frequency" ).toDouble() / binWidth ) );

    // local maxima, strongest first, at least 3 bins apart; frequency refined by a parabola through the peak
    std::vector< size_t > candidates;
    for ( size_t k = kMin; k <= kMax && k + 1 < amplitude.size(); ++k )
        if ( amplitude[ k ] > amplitude[ k - 1 ] && amplitude[ k ] >= amplitude[ k + 1 ] )
            candidates.push_back( k );
    std::sort( candidates.begin(), candidates.end(), [ &amplitude ]( size_t a, size_t b ) { return amplitude[ a ] > amplitude[ b ]; } );
    const int wanted = qBound( 0, args.value( "peaks" ).toInt( 8 ), 50 );
    std::vector< size_t > chosen;
    for ( size_t k : candidates ) {
        if ( int( chosen.size() ) >= wanted )
            break;
        if ( std::none_of( chosen.begin(), chosen.end(), [ k ]( size_t c ) { return ( k > c ? k - c : c - k ) < 3; } ) )
            chosen.push_back( k );
    }
    auto dbv = []( double peak ) { return 20 * std::log10( std::max( peak / std::sqrt( 2.0 ), 1e-12 ) ); };
    QJsonArray peaks;
    for ( size_t k : chosen ) {
        double a = amplitude[ k - 1 ], b = amplitude[ k ], c = amplitude[ k + 1 ];
        double denominator = a - 2 * b + c;
        double shift = denominator != 0 ? 0.5 * ( a - c ) / denominator : 0;
        double frequency = ( double( k ) + shift ) * binWidth;
        double peak = toneAmplitude( samples, interval, frequency ); // exact amplitude at the refined frequency
        peaks.append( QJsonObject{ { "frequency", std::round( frequency * 100 ) / 100 },
                                   { "amplitude", peak },
                                   { "rms", peak / std::sqrt( 2.0 ) },
                                   { "dbv", std::round( dbv( peak ) * 10 ) / 10 } } );
    }
    QJsonArray at;
    for ( const QJsonValue &f : args.value( "frequencies" ).toArray() ) {
        double frequency = f.toDouble();
        if ( frequency <= 0 || frequency >= nyquist )
            continue;
        double peak = toneAmplitude( samples, interval, frequency );
        at.append( QJsonObject{ { "frequency", frequency },
                                { "amplitude", peak },
                                { "rms", peak / std::sqrt( 2.0 ) },
                                { "dbv", std::round( dbv( peak ) * 10 ) / 10 } } );
    }
    // noise floor: median of the amplitudes in the searched range
    std::vector< double > range( amplitude.begin() + long( kMin ), amplitude.begin() + long( std::max( kMin, kMax ) ) );
    double floor = 0;
    if ( !range.empty() ) {
        std::nth_element( range.begin(), range.begin() + long( range.size() / 2 ), range.end() );
        floor = range[ range.size() / 2 ];
    }
    QJsonObject reply = jsonResult( QJsonObject{ { "channel", ch + 1 },
                                    { "name", settings->scope.voltage[ size_t( ch ) ].name },
                                    { "samples", int( n ) },
                                    { "samplerate", 1.0 / interval },
                                    { "resolution_hz", binWidth },
                                    { "nyquist_hz", nyquist },
                                    { "dc", mean },
                                    { "noise_floor", floor },
                                    { "peaks", peaks },
                                    { "at", at } } );
    if ( args.value( "plot" ).toBool() ) {
        QJsonArray content = reply.value( "content" ).toArray();
        content.append( QJsonObject{ { "type", "image" },
                                     { "data", QString::fromLatin1( plotSpectrum( amplitude, binWidth, kMin, kMax, peaks,
                                                                                  settings->scope.voltage[ size_t( ch ) ].name )
                                                                        .toBase64() ) },
                                     { "mimeType", "image/png" } } );
        reply[ "content" ] = content;
    }
    return reply;
}


QByteArray McpServer::plotSpectrum( const std::vector< double > &amplitude, double binWidth, size_t kMin, size_t kMax,
                                    const QJsonArray &peaks, const QString &name ) const {
    const QSize size( 1000, 500 );
    const QRectF plot( 70, 30, size.width() - 90, size.height() - 80 );
    QPixmap pixmap( size );
    const DsoSettingsColorValues *colors = settings->view.colors;
    pixmap.fill( colors->background );
    QPainter painter( &pixmap );
    painter.setRenderHint( QPainter::Antialiasing, true );
    kMax = std::min( kMax, amplitude.size() - 1 );
    kMin = std::min( std::max< size_t >( kMin, 1 ), kMax );
    auto dbv = []( double peak ) { return 20 * std::log10( std::max( peak / std::sqrt( 2.0 ), 1e-9 ) ); };
    double top = -200;
    for ( size_t k = kMin; k <= kMax; ++k )
        top = std::max( top, dbv( amplitude[ k ] ) );
    top = std::ceil( top / 10 ) * 10 + 10;
    const double bottom = top - 120;
    const double fMin = double( kMin ) * binWidth, fMax = double( kMax ) * binWidth;
    auto xOf = [ & ]( double f ) { return plot.left() + std::log10( f / fMin ) / std::log10( fMax / fMin ) * plot.width(); };
    auto yOf = [ & ]( double db ) {
        return plot.top() + ( top - qBound( bottom, db, top ) ) / ( top - bottom ) * plot.height();
    };
    QColor textColor = colors->text;
    QFont font = painter.font();
    font.setPointSizeF( 9 );
    painter.setFont( font );
    // grid: dB every 20, frequency decades with 2 and 5
    for ( double db = bottom; db <= top + 0.1; db += 20 ) {
        painter.setPen( QPen( colors->grid, 0, Qt::DotLine ) );
        painter.drawLine( QPointF( plot.left(), yOf( db ) ), QPointF( plot.right(), yOf( db ) ) );
        painter.setPen( textColor );
        painter.drawText( QRectF( 0, yOf( db ) - 8, plot.left() - 6, 16 ), Qt::AlignRight | Qt::AlignVCenter,
                          QString( "%1 dBV" ).arg( db ) );
    }
    for ( double decade = std::pow( 10, std::floor( std::log10( fMin ) ) ); decade <= fMax; decade *= 10 ) {
        for ( double m : { 1.0, 2.0, 5.0 } ) {
            double f = decade * m;
            if ( f < fMin || f > fMax )
                continue;
            painter.setPen( QPen( colors->grid, 0, m == 1.0 ? Qt::SolidLine : Qt::DotLine ) );
            painter.drawLine( QPointF( xOf( f ), plot.top() ), QPointF( xOf( f ), plot.bottom() ) );
            painter.setPen( textColor );
            QString label = f >= 1e6 ? QString( "%1 MHz" ).arg( f / 1e6 ) : f >= 1e3 ? QString( "%1 kHz" ).arg( f / 1e3 )
                                                                                     : QString( "%1 Hz" ).arg( f );
            painter.drawText( QRectF( xOf( f ) - 40, plot.bottom() + 4, 80, 16 ), Qt::AlignCenter, label );
        }
    }
    painter.setPen( QPen( colors->border, 0 ) );
    painter.drawRect( plot );
    // trace: per pixel column the maximum, so narrow lines stay visible
    QColor traceColor = !colors->spectrum.empty() ? colors->spectrum[ 0 ] : QColor( Qt::green );
    for ( size_t i = 0; i < settings->scope.voltage.size(); ++i )
        if ( settings->scope.voltage[ i ].name == name && i < colors->spectrum.size() )
            traceColor = colors->spectrum[ i ];
    QPolygonF trace;
    int column = -1;
    double columnMax = -1e9;
    for ( size_t k = kMin; k <= kMax; ++k ) {
        int x = int( xOf( double( k ) * binWidth ) );
        double db = dbv( amplitude[ k ] );
        if ( x != column ) {
            if ( column >= 0 )
                trace << QPointF( column, yOf( columnMax ) );
            column = x;
            columnMax = db;
        } else
            columnMax = std::max( columnMax, db );
    }
    if ( column >= 0 )
        trace << QPointF( column, yOf( columnMax ) );
    painter.setClipRect( plot );
    painter.setPen( QPen( traceColor, 1.2 ) );
    painter.drawPolyline( trace );
    painter.setClipping( false );
    // peaks
    painter.setPen( textColor );
    QList< QRectF > labels; // move a label down until it overlaps no earlier one
    for ( const QJsonValue &p : peaks ) {
        double f = p.toObject().value( "frequency" ).toDouble();
        double db = p.toObject().value( "dbv" ).toDouble();
        if ( f < fMin || f > fMax )
            continue;
        QPointF at( xOf( f ), yOf( db ) );
        painter.drawEllipse( at, 3, 3 );
        QString label = f >= 1e3 ? QString( "%1 kHz, %2 dBV" ).arg( f / 1e3, 0, 'f', 2 ).arg( db )
                                 : QString( "%1 Hz, %2 dBV" ).arg( f, 0, 'f', 1 ).arg( db );
        QRectF box = painter.fontMetrics().boundingRect( label ).adjusted( -2, -1, 2, 1 );
        box.moveBottomLeft( at + QPointF( 5, -4 ) );
        if ( box.right() > plot.right() )
            box.moveRight( at.x() - 5 );
        for ( int tries = 0; tries < 20 && std::any_of( labels.begin(), labels.end(),
                                                         [ &box ]( const QRectF &r ) { return r.intersects( box ); } );
              ++tries )
            box.translate( 0, box.height() );
        labels << box;
        painter.drawText( box, Qt::AlignCenter, label );
    }
    painter.drawText( QRectF( plot.left(), 6, plot.width(), 18 ), Qt::AlignLeft | Qt::AlignVCenter,
                      QString( "%1 spectrum, %2 Hz resolution" ).arg( name ).arg( binWidth, 0, 'g', 3 ) );
    painter.end();
    QByteArray png;
    QBuffer buffer( &png );
    buffer.open( QIODevice::WriteOnly );
    pixmap.save( &buffer, "PNG" );
    return png;
}
