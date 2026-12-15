// SPDX-License-Identifier: GPL-2.0-or-later

#include "mcptransport.h"
#include "mcpserver.h"

#include <QCoreApplication>
#include <QDebug>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMutex>
#include <QStandardPaths>

#include <cstdio>
#include <iostream>
#include <string>

#ifdef Q_OS_WIN
#include <fcntl.h>
#include <io.h>
#define DUP _dup
#define DUP2 _dup2
#define WRITE _write
#else
#include <unistd.h>
#define DUP dup
#define DUP2 dup2
#define WRITE write
#endif

namespace Mcp {

namespace {
int mcpFd = -1; ///< The original stdout, reserved for MCP messages
QMutex writeMutex;
} // namespace


QString socketName() {
#ifdef Q_OS_WIN
    return "OpenHantek6022-mcp-" + qEnvironmentVariable( "USERNAME" );
#else
    QString dir = QStandardPaths::writableLocation( QStandardPaths::RuntimeLocation );
    if ( dir.isEmpty() )
        return "OpenHantek6022-mcp"; // Qt puts it into the temp directory
    return dir + "/openhantek6022-mcp.sock";
#endif
}


void reserveStdout() {
    if ( mcpFd >= 0 )
        return;
    fflush( stdout );
    std::cout.flush();
    mcpFd = DUP( fileno( stdout ) );
    DUP2( fileno( stderr ), fileno( stdout ) ); // stray output on stdout must not corrupt the MCP stream
#ifdef Q_OS_WIN
    _setmode( mcpFd, _O_BINARY );
#endif
}


void writeStdout( const QByteArray &message ) {
    QMutexLocker locker( &writeMutex );
    if ( mcpFd < 0 )
        reserveStdout();
    QByteArray line = message + '\n';
    const char *data = line.constData();
    qint64 left = line.size();
    while ( left > 0 ) {
        auto written = WRITE( mcpFd, data, unsigned( left ) );
        if ( written <= 0 )
            return;
        data += written;
        left -= written;
    }
}


void StdinReader::run() {
    std::string line;
    while ( std::getline( std::cin, line ) ) {
        if ( !line.empty() && line.back() == '\r' )
            line.pop_back();
        if ( !line.empty() )
            emit message( QByteArray::fromStdString( line ) );
    }
    emit closed();
}


int runBridge( int argc, char *argv[] ) {
    QCoreApplication app( argc, argv );
    QLocalSocket socket;
    socket.connectToServer( socketName() );
    if ( !socket.waitForConnected( 500 ) )
        return -1;
    reserveStdout();
    qInfo() << "MCP: forwarding to the running OpenHantek instance";

    // The reader blocks in stdin and is not deleted: the process ends while it may still wait for input.
    StdinReader *reader = new StdinReader();
    QObject::connect( reader, &StdinReader::message, &socket, [ &socket ]( const QByteArray &message ) {
        socket.write( message + '\n' );
        socket.flush();
    } );
    bool clientClosed = false;
    QObject::connect( reader, &StdinReader::closed, &app, [ &socket, &app, &clientClosed ]() {
        clientClosed = true;
        socket.disconnectFromServer();
        app.quit();
    } );
    QObject::connect( &socket, &QLocalSocket::readyRead, &socket, [ &socket ]() {
        while ( socket.canReadLine() ) {
            QByteArray line = socket.readLine().trimmed();
            if ( !line.isEmpty() )
                writeStdout( line );
        }
    } );
    QObject::connect( &socket, &QLocalSocket::disconnected, &app, [ &app, &clientClosed ]() {
        if ( !clientClosed )
            qInfo() << "MCP: the OpenHantek instance closed the connection";
        app.quit();
    } );
    reader->start();
    return app.exec();
}


Host::Host( McpServer *server, bool stdio, bool quitWithStdin, QObject *parent ) : QObject( parent ), server( server ) {
    if ( stdio ) {
        reserveStdout();
        // Not deleted: it may block in stdin until the process ends.
        reader = new StdinReader();
        connect( reader, &StdinReader::message, this, [ this ]( const QByteArray &message ) {
            QByteArray reply = this->server->handleMessage( message );
            if ( !reply.isEmpty() )
                writeStdout( reply );
        } );
        connect( reader, &StdinReader::closed, this, [ quitWithStdin ]() {
            if ( quitWithStdin ) {
                qInfo() << "MCP: stdin closed, quit";
                QCoreApplication::quit();
            } else {
                qInfo() << "MCP: stdin closed, the GUI keeps running";
            }
        } );
        reader->start();
    }
    listen();
}


Host::~Host() {
    if ( localServer )
        localServer->close();
}


void Host::listen() {
    QString name = socketName();
    {
        QLocalSocket probe;
        probe.connectToServer( name );
        if ( probe.waitForConnected( 200 ) ) {
            qInfo() << "MCP: another OpenHantek instance serves" << name;
            return;
        }
    }
    QLocalServer::removeServer( name ); // stale socket of a crashed instance
    localServer = new QLocalServer( this );
    localServer->setSocketOptions( QLocalServer::UserAccessOption );
    if ( !localServer->listen( name ) ) {
        qWarning() << "MCP: cannot listen on" << name << localServer->errorString();
        return;
    }
    connect( localServer, &QLocalServer::newConnection, this, [ this ]() {
        while ( QLocalSocket *socket = localServer->nextPendingConnection() ) {
            connect( socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater );
            connect( socket, &QLocalSocket::readyRead, socket, [ this, socket ]() {
                while ( socket->canReadLine() ) {
                    QByteArray line = socket->readLine().trimmed();
                    if ( line.isEmpty() )
                        continue;
                    QByteArray reply = server->handleMessage( line );
                    if ( !reply.isEmpty() ) {
                        socket->write( reply + '\n' );
                        socket->flush();
                    }
                }
            } );
        }
    } );
}

} // namespace Mcp
