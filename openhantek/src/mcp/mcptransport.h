// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <QObject>
#include <QThread>

class McpServer;
class QLocalServer;

/// \brief Transports for the MCP server: newline delimited JSON-RPC over stdio or a local socket.
///
/// `OpenHantek --mcp` is started by an MCP client (e.g. Claude Code) with stdin/stdout as the channel.
/// If an OpenHantek instance is already running, `--mcp` connects to it through a local socket that
/// only the same user can open ($XDG_RUNTIME_DIR on Linux, a named pipe on Windows) and just forwards
/// the messages. Otherwise it starts the GUI and serves MCP itself.
namespace Mcp {

/// Name of the local socket of a running instance.
QString socketName();

/// Move stdout out of the way so that nothing but MCP messages reach the client.
/// Must be called before anything else writes to stdout. Debug output keeps going to stderr.
void reserveStdout();

/// Write one message (without newline) to the MCP stdout.
void writeStdout( const QByteArray &message );

/// \brief Reads newline delimited messages from stdin in its own thread.
class StdinReader : public QThread {
    Q_OBJECT
  public:
    using QThread::QThread;

  signals:
    void message( const QByteArray &message );
    void closed();

  protected:
    void run() override;
};

/// Try to forward stdin/stdout to a running instance.
/// \return the exit code if a running instance served the session, or -1 if there is none.
int runBridge( int argc, char *argv[] );

/// \brief Serves MCP for the GUI: over stdio (if `stdio` is true) and on the local socket.
class Host : public QObject {
    Q_OBJECT
  public:
    /// \param quitWithStdin end the program when stdin closes (headless: nobody could close the window)
    Host( McpServer *server, bool stdio, bool quitWithStdin = false, QObject *parent = nullptr );
    ~Host() override;

  private:
    void listen();

    McpServer *server;
    StdinReader *reader = nullptr;
    QLocalServer *localServer = nullptr;
};

} // namespace Mcp
