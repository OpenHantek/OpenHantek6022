// SPDX-License-Identifier: GPL-2.0-or-later

#include "mcpserver.h"

#include "docks/HorizontalDock.h"
#include "docks/TriggerDock.h"
#include "docks/VoltageDock.h"
#include "dsosettings.h"
#include "dsowidget.h"
#include "hantekdso/hantekdsocontrol.h"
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

#include <cmath>

#ifndef VERSION
#define VERSION "unknown"
#endif

namespace {

const char *const PROTOCOL_VERSION = "2025-06-18";
const QStringList SUPPORTED_PROTOCOL_VERSIONS = { "2025-06-18", "2025-03-26", "2024-11-05" };

const QStringList TRIGGER_MODE_NAMES = { "auto", "normal", "single", "roll" }; // Dso::TriggerMode order
const QStringList SLOPE_NAMES = { "rising", "falling", "both" };              // Dso::Slope order
const QStringList COUPLING_NAMES = { "DC", "AC", "GND" };                     // Dso::Coupling order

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
                       schema( QJsonObject{ { "channel", channelProperty() },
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
            { "description", "Change one channel. Omitted fields stay unchanged. volts_per_div must be one of the steps from "
                             "get_state (they include the probe factor)." },
            { "inputSchema", schema( QJsonObject{ { "channel", channelProperty() },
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
                                                           { "samplerate", number( "Sample rate in S/s" ) } } ) } },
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
                                              QJsonArray{ "running" } ) } } };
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
    return textResult( "Unknown tool: " + name, true );
}


int McpServer::channelArgument( const QJsonObject &args, QString &error ) const {
    unsigned channels = dsoControl->getModel()->spec()->channels;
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
                                      { "trigger_level", v.trigger } } );
    }
    QJsonArray modes;
    for ( Dso::TriggerMode m : spec->triggerModes )
        modes.append( TRIGGER_MODE_NAMES.value( int( m ) ) );
    QJsonObject state{
        { "device", dsoControl->getModel()->name },
        { "demo", dsoControl->getModel()->spec()->isDemoDevice },
        { "sampling", dsoControl->isSamplingUI() },
        { "channels", channels },
        { "horizontal", QJsonObject{ { "timebase", scope.horizontal.timebase },
                                     { "samplerate", scope.horizontal.samplerate },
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
    for ( ChannelID ch = 0; ch < spec->channels && ch < result->channelCount(); ++ch ) {
        if ( !settings->scope.voltage[ ch ].used )
            continue;
        const DataChannel *d = result->data( ch );
        channels.append( QJsonObject{ { "channel", int( ch ) + 1 },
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
    int ch = channelArgument( args, error );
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
    int ch = channelArgument( args, error );
    if ( ch < 0 )
        return textResult( error, true );
    VoltageDock *dock = mainWindow->findChild< VoltageDock * >();
    DsoWidget *dsoWidget = mainWindow->findChild< DsoWidget * >();
    if ( !dock || !dsoWidget )
        return textResult( "GUI not ready", true );
    DsoSettingsScope &scope = settings->scope;
    const Dso::ControlSpecification *spec = dsoControl->getModel()->spec();
    VoltageDock::ChannelBlock &block = dock->channelBlocks[ size_t( ch ) ];
    QStringList changed;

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
        const std::vector< double > offered = offeredGainSteps( scope, spec );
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
    if ( changed.isEmpty() )
        return textResult( "Nothing to change", true );
    return textResult( QString( "CH%1: changed %2. Now %3 V/div, %4, probe x%5, offset %6 div%7" )
                           .arg( ch + 1 )
                           .arg( changed.join( ", " ) )
                           .arg( scope.gain( ChannelID( ch ) ) )
                           .arg( COUPLING_NAMES.value( int( scope.coupling( ChannelID( ch ), spec ) ) ) )
                           .arg( scope.voltage[ size_t( ch ) ].probeAttn )
                           .arg( scope.voltage[ size_t( ch ) ].offset )
                           .arg( scope.voltage[ size_t( ch ) ].used ? "" : ", disabled" ) );
}


QJsonObject McpServer::toolSetHorizontal( const QJsonObject &args ) {
    HorizontalDock *dock = mainWindow->findChild< HorizontalDock * >();
    if ( !dock )
        return textResult( "GUI not ready", true );
    if ( !args.contains( "timebase" ) && !args.contains( "samplerate" ) )
        return textResult( "Nothing to change", true );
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
    return textResult( QString( "Time base %1 s/div, sample rate %2 S/s" )
                           .arg( settings->scope.horizontal.timebase )
                           .arg( settings->scope.horizontal.samplerate ) );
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
