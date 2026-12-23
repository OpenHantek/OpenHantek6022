# OpenHantek MCP

Generic [Model Context Protocol](https://modelcontextprotocol.io) server for
the **Hantek 6022BL** (and 6022BE): automate experiments from any MCP client
(Claude Code, Claude Desktop, Codex, Cursor, ...) and get results as
**CSV + PNG + JSON**.

- **Oscilloscope** (H position of the H/P switch): 2 channels, configure
  V/div, probe attenuation, coupling, sample rate, time/div, trigger
  (source/level/edge/mode/position), cal-output frequency; start / stop /
  single; automatic measurements (Vpp, Vmax/min, DC, AC, RMS, frequency,
  period, duty cycle, rise/fall, phase); FFT spectrum + THD.
- **Logic analyzer** (P position, 6022BL only): 16 channels up to 24 MS/s,
  channel selection, trigger channel/edge, CSV + waveform PNG, per-channel
  transition counts and duty cycle.
- **Experiments**: declarative step sequences (configure → capture → measure,
  with repeats) producing a manifest JSON next to the captures.
- **Simulator backend** (default): deterministic synthetic signals, so every
  tool can be dry-run/tested with no hardware attached.

The scope and logic modes are mutually exclusive on the hardware (it is not
an MSO): flip the H/P switch and replug USB to change mode. The 6022 has no
hardware trigger; triggering is done in software over the sample stream,
exactly like OpenHantek6022 does. Direct input range is ±5 V — mind the
probe attenuation.

## Install (Windows, the reference setup)

1. Install [uv](https://docs.astral.sh/uv/): `winget install astral-sh.uv`
2. Install [sigrok-cli](https://sigrok.org/wiki/Downloads) (real-hardware
   backend) and make sure `sigrok-cli` is on `PATH`.
3. USB drivers (WinUSB via [Zadig](https://zadig.akeo.ie)), once per USB ID:
   - Scope, H position: `04B4:602A` (before firmware) and `04B5:602A`
     (after firmware upload). If OpenHantek6022 already works, this is done.
   - Logic, P position: device appears as Saleae Logic `0925:3881`, then as
     `fx2lafw` `1D50:608D` after firmware upload — install WinUSB for that ID.
   - For all **16** logic channels, replace the `fx2lafw-saleae-logic`
     firmware file in sigrok's `share/sigrok-firmware` with
     `fx2lafw-sigrok-fx2-16ch.fw` (keep a backup). Without this you get 8.
4. Register with Claude Code (user scope, all projects):

   ```powershell
   claude mcp add --scope user openhantek -- uvx --from "git+https://github.com/ojaneri/OpenHantek6022@feat/openhantek-mcp#subdirectory=mcp" openhantek-mcp --backend sigrok --capture-dir C:\Users\<you>\captures
   ```

   Or commit `examples/claude-code.mcp.json` as `.mcp.json` in a project.
   Any other MCP client takes the same `command`/`args` stdio shape.
   For a dry-run without hardware, drop `--backend sigrok` (simulator).

Verify: `claude mcp list`, then ask the agent for `device_status`,
`device_scan`, a `capture`, and `capture_image`.

## Tools

| Area | Tools |
|---|---|
| Device | `device_status`, `device_connect`, `device_disconnect`, `device_scan` |
| Config | `get_config`, `set_channel`, `set_timebase`, `set_trigger`, `set_cal_output`, `set_logic` |
| Acquisition | `acquisition_start`, `acquisition_stop`, `acquisition_single` |
| Results | `capture`, `capture_image` (PNG inline), `measure`, `spectrum`, `list_captures` |
| Automation | `experiment_run` (JSON step list → manifest) |

Each capture writes `captures/<timestamp>-<kind>[-label]/` containing
`waveform.csv` (`time_s,ch1_v,ch2_v`) or `logic.csv` (`time_s,d0,...`),
`screen.png`, and `capture.json` (full config + measurements + file paths).

Environment: `OPENHANTEK_MCP_BACKEND`, `OPENHANTEK_MCP_CAPTURE_DIR`,
`OPENHANTEK_MCP_SIGROK_CLI`. Transport: stdio by default;
`--transport streamable-http --host 127.0.0.1 --port 8765` for network use
(bind beyond localhost only behind your own auth/VPN).

## Status / roadmap

- Phase 1 (this): MCP skeleton, validated config, start/stop/single,
  simulator, CSV/PNG/JSON, measurements, spectrum, logic capture and
  experiment runner; real captures through `sigrok-cli`
  (`hantek-6xxx` scope / `fx2lafw` logic).
- Phase 2: direct USB scope backend (PyHT6022/libusb, open firmware,
  OpenHantek calibration `.ini` reuse) so scope captures don't depend on
  sigrok; validate against OpenHantek6022 on the same signal.
- Phase 3: protocol decoders for logic captures (UART/SPI/I2C via
  libsigrokdecode), autoset, offset-calibration helper.

## Develop

```bash
cd mcp
python -m unittest discover -s tests -v   # simulator only, no hardware
uv run openhantek-mcp --backend simulator # stdio server
```

GPL-3.0-or-later, same as OpenHantek6022.
