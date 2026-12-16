// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QObject>

#include <memory>
#include <vector>

class DsoSettings;
class DsoWidget;
class QPixmap;
class QWidget;
class HantekDsoControl;
class MainWindow;
class PPresult;

/// \brief Model Context Protocol (MCP) server for OpenHantek.
///
/// Lets an AI assistant look at the scope (screenshot, settings, measurements, waveform) and operate it
/// (channels, time base, trigger, start/stop). Every change goes through the same widgets and signals as a
/// user action, so GUI, settings and device stay consistent.
///
/// The server only speaks JSON-RPC 2.0; the transports (stdio, local socket) are in mcptransport.h.
/// All calls run in the GUI thread.
class McpServer : public QObject {
    Q_OBJECT

  public:
    /// \param headless no visible window (--headless): the instructions tell the assistant how to show results
    McpServer( MainWindow *mainWindow, DsoSettings *settings, HantekDsoControl *dsoControl, bool headless = false,
               QObject *parent = nullptr );

    /// Handle one JSON-RPC message and return the reply, or an empty array for a notification.
    QByteArray handleMessage( const QByteArray &message );

  public slots:
    /// Keep the latest post processing result for measurements and waveforms.
    void setResult( std::shared_ptr< PPresult > result );

  private:
    QJsonObject dispatch( const QString &method, const QJsonObject &params, bool &ok, int &errorCode, QString &errorText );
    QJsonArray toolList() const;
    QJsonObject callTool( const QString &name, const QJsonObject &args );

    QJsonObject toolGetState();
    QJsonObject toolGetMeasurements();
    QJsonObject toolGetWaveform( const QJsonObject &args );
    QJsonObject toolScreenshot( const QJsonObject &args );
    QJsonObject toolSetChannel( const QJsonObject &args );
    QJsonObject toolSetHorizontal( const QJsonObject &args );
    QJsonObject toolSetTrigger( const QJsonObject &args );
    QJsonObject toolSetSampling( const QJsonObject &args );
    QJsonObject toolGetSpectrum( const QJsonObject &args );

    void paintScope( QPixmap &pixmap, QWidget *target, DsoWidget *dsoWidget );
    QByteArray plotSpectrum( const std::vector< double > &amplitude, double binWidth, size_t kMin, size_t kMax,
                             const QJsonArray &peaks, const QString &name ) const;
    /// Channel index from args["channel"] (1 = CH1); with allowMath the math channel (channels + 1) is accepted too.
    int channelArgument( const QJsonObject &args, QString &error, bool allowMath = false ) const;

    MainWindow *mainWindow;
    DsoSettings *settings;
    HantekDsoControl *dsoControl;
    bool headless;
    std::shared_ptr< PPresult > result;
};
