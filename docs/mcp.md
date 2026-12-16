---
layout: default
---
# Remote control for AI assistants (MCP)

OpenHantek6022 includes a [Model Context Protocol](https://modelcontextprotocol.io) server.
An AI assistant can look at the scope (screenshot, settings, measurements, waveform data)
and operate it (channels, time base, trigger, start/stop) while you watch the GUI.

## Start

The assistant starts OpenHantek itself with the command line option `--mcp`
and talks to it over stdin/stdout. For [Claude Code](https://claude.com/claude-code):

    claude mcp add openhantek -- OpenHantek --mcp

Other MCP clients take the same command, e.g. in a JSON configuration:

    { "mcpServers": { "openhantek": { "command": "OpenHantek", "args": [ "--mcp" ] } } }

There are two ways to use it:

| Command | Window | Use |
|---|---|---|
| `OpenHantek --mcp` | visible | You watch and can operate the scope while the assistant works |
| `OpenHantek --mcp --headless` | none | Pure MCP service, e.g. for automated measurements or a remote machine |

- If OpenHantek is not running yet, `--mcp` starts the GUI and serves MCP in addition.
  When the assistant ends the session, the GUI keeps running; with `--headless` OpenHantek quits.
- `--headless` uses the Qt offscreen platform (`QT_QPA_PLATFORM=offscreen`): Qt renders into its own
  framebuffer and needs no display. The offscreen platform has no OpenGL, so the screenshot tool draws
  the grid and traces of the scope screen itself; everything else looks like the GUI.
  If `QT_QPA_PLATFORM` is already set, `--headless` leaves it unchanged.
  `--headless` only has an effect together with `--mcp`.
  For Claude Code: `claude mcp add openhantek -- OpenHantek --mcp --headless`
- The MCP welcome message (`instructions`) tells the assistant which mode is active. Headless, it should not
  expect screenshots but record a measurement series with `get_measurements` and `get_waveform` and plot it,
  e.g. with Python and matplotlib.
- If OpenHantek is already running, `--mcp` connects to that instance and only forwards the messages.
  The running instance listens on a local socket that only your user can open
  (`$XDG_RUNTIME_DIR/openhantek6022-mcp.sock` on Linux, a named pipe on Windows).
  No network port is opened.

## Tools

| Tool | Purpose |
|---|---|
| `get_state` | Device, sampling state, channel settings with the selectable V/div steps, MATH channel with its modes, time base, trigger |
| `get_measurements` | Vpp, min, max, DC, AC RMS, RMS, frequency, pulse widths per channel and MATH; trigger status |
| `get_waveform` | Voltage samples of one channel or MATH, reduced to at most `max_points` |
| `get_spectrum` | Spectrum analyser: strongest peaks (frequency, V peak, V rms, dBV), DC, noise floor and the exact amplitude at requested `frequencies`, of a channel or MATH; `plot: true` adds a PNG (dBV over a logarithmic frequency axis, peaks marked) |
| `screenshot` | PNG of the window (`area: "window"`) or of the scope screen only (`area: "scope"`) |
| `set_channel` | `enabled`, `volts_per_div`, `coupling`, `probe`, `offset_div`, `inverted`, `spectrum` (show SP1/SP2/SPM); for MATH (channel 3) `math_mode`, e.g. `"CH1-CH2"` |
| `set_horizontal` | `timebase` (s/div), `samplerate` (S/s), `frequencybase` (Hz/div of the spectrum display) |
| `set_trigger` | `mode`, `source`, `slope`, `level` (V), `position` (0 = left, 0.5 = centre, 1 = right) |
| `set_sampling` | Start or stop the acquisition |

Every change goes through the same widgets and signals as a mouse click,
so the GUI, the saved settings and the device stay consistent.

`get_spectrum` does what the scope screen cannot: it measures a single
component exactly, for example the 440 Hz of a test tone between the two
outputs of a bridged class D amplifier (MATH `CH1-CH2`), while the 300 kHz
switching frequency is many times larger. It uses all samples of the latest
record with a Hann window; the resolution is about 1.5 / record length, and
components above half the sample rate fold back.

## Implementation

`openhantek/src/mcp/mcpserver.*` handles JSON-RPC 2.0 and the tools,
`openhantek/src/mcp/mcptransport.*` the stdio and local socket transports.
Messages are newline delimited JSON as defined by the MCP stdio transport.
With `--mcp` stdout carries only MCP messages; other output goes to stderr.
