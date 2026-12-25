"""Device manager: acquisition state machine + capture storage.

Backends
--------
simulator : deterministic synthetic signals (default; CI/dry-run safe)
sigrok    : logic analyzer (and scope) through a local ``sigrok-cli``
            (fx2lafw for the 6022BL in P position, hantek-6xxx in H position)
hantek6022: direct USB scope backend (PyHT6022/libusb) -- phase 2, see README

The manager owns start/stop/single semantics so every backend behaves the
same from the agent's point of view.
"""
from __future__ import annotations

import csv
import json
import os
import shutil
import subprocess
import threading
import time
from datetime import datetime
from pathlib import Path

import numpy as np

from . import measurements as meas
from . import render, simulator
from .config import LogicConfig, ScopeConfig

BACKENDS = ("simulator", "sigrok", "hantek6022")


class DeviceError(RuntimeError):
    pass


class DeviceManager:
    def __init__(self, backend: str = "simulator", capture_dir: str | Path = "captures",
                 sigrok_cli: str = "sigrok-cli"):
        if backend not in BACKENDS:
            raise DeviceError(f"backend must be one of {BACKENDS}")
        self.backend = backend
        self.capture_dir = Path(capture_dir)
        self.sigrok_cli = sigrok_cli
        self.scope = ScopeConfig()
        self.logic = LogicConfig()
        self.state = "stopped"  # stopped | running | single_armed | triggered
        self.connected = backend == "simulator"
        self.last_capture: dict | None = None
        self._lock = threading.Lock()
        self._phase = 0.0

    # -- device ---------------------------------------------------------
    def status(self) -> dict:
        return {
            "backend": self.backend,
            "connected": self.connected,
            "state": self.state,
            "device": "Hantek 6022BL (simulated)" if self.backend == "simulator"
                      else "Hantek 6022BL",
            "sigrok_cli": shutil.which(self.sigrok_cli),
            "capture_dir": str(self.capture_dir.resolve()),
            "last_capture": (self.last_capture or {}).get("id"),
        }

    def connect(self, backend: str | None = None) -> dict:
        if backend:
            if backend not in BACKENDS:
                raise DeviceError(f"backend must be one of {BACKENDS}")
            self.backend = backend
        if self.backend == "sigrok" and not shutil.which(self.sigrok_cli):
            raise DeviceError(
                "sigrok-cli not found on PATH. Install sigrok (Windows: sigrok-cli "
                "installer from sigrok.org) or set OPENHANTEK_MCP_SIGROK_CLI.")
        if self.backend == "hantek6022":
            raise DeviceError(
                "direct USB scope backend is phase 2 (not in this build). "
                "Use backend=sigrok for captures today, or simulator for dry-runs.")
        self.connected = True
        return self.status()

    def disconnect(self) -> dict:
        self.state = "stopped"
        self.connected = self.backend == "simulator"
        return self.status()

    # -- configuration --------------------------------------------------
    def get_config(self) -> dict:
        return {"scope": self.scope.to_dict(), "logic": self.logic.to_dict(),
                "state": self.state, "backend": self.backend}

    def set_scope(self, **kw) -> dict:
        with self._lock:
            cfg = ScopeConfig(**{**self._scope_kwargs(), **kw})
            cfg.validate()
            self.scope = cfg
        return self.get_config()

    def _scope_kwargs(self) -> dict:
        from dataclasses import asdict
        d = asdict(self.scope)
        from .config import ChannelConfig, TriggerConfig
        d["ch1"] = ChannelConfig(**d["ch1"])
        d["ch2"] = ChannelConfig(**d["ch2"])
        d["trigger"] = TriggerConfig(**d["trigger"])
        return d

    def set_channel(self, channel: str, **kw) -> dict:
        if channel not in ("ch1", "ch2"):
            raise DeviceError("channel must be ch1 or ch2")
        from dataclasses import replace
        with self._lock:
            new = replace(getattr(self.scope, channel), **kw)
            cfg = ScopeConfig(**{**self._scope_kwargs(), channel: new})
            cfg.validate()
            self.scope = cfg
        return self.get_config()

    def set_trigger(self, **kw) -> dict:
        from dataclasses import replace
        with self._lock:
            cfg = ScopeConfig(**{**self._scope_kwargs(),
                                 "trigger": replace(self.scope.trigger, **kw)})
            cfg.validate()
            self.scope = cfg
        return self.get_config()

    def set_logic(self, **kw) -> dict:
        from dataclasses import replace
        with self._lock:
            cfg = replace(self.logic, **kw)
            cfg.validate()
            self.logic = cfg
        return self.get_config()

    # -- acquisition ----------------------------------------------------
    def start(self) -> dict:
        self._require_connected()
        self.state = "running"
        return self.status()

    def stop(self) -> dict:
        self.state = "stopped"
        return self.status()

    def single(self) -> dict:
        """Arm a single acquisition and capture one triggered record."""
        self._require_connected()
        self.state = "single_armed"
        result = self.capture(kind="scope")
        self.state = "stopped"
        return result

    def _require_connected(self) -> None:
        if not self.connected:
            raise DeviceError("not connected; call device_connect first")

    def _acquire_scope(self) -> tuple[dict[str, np.ndarray], dict]:
        cfg = self.scope
        if self.backend == "simulator":
            self._phase += 0.7
            data = simulator.simulate_scope(cfg, phase=self._phase)
            meta = {"triggered": True, "source": "simulator"}
        elif self.backend == "sigrok":
            data, meta = self._sigrok_scope()
        else:  # pragma: no cover - guarded in connect()
            raise DeviceError(f"backend {self.backend} cannot acquire yet")
        # software trigger alignment (6022 has no hardware trigger)
        src = f"{cfg.trigger.source}_v"
        if cfg.trigger.mode in ("normal", "single") and src in data:
            idx = simulator.find_trigger(data["time_s"], data[src],
                                         cfg.trigger.level_v, cfg.trigger.edge,
                                         cfg.trigger.position)
            meta["trigger_index"] = idx
            meta["triggered"] = idx is not None
            if idx is not None:
                start = max(0, idx - int(cfg.trigger.position * cfg.record_length))
                for k in list(data):
                    data[k] = data[k][start:start + cfg.record_length]
                data["time_s"] = data["time_s"] - data["time_s"][0]
        return data, meta

    def capture(self, kind: str = "scope", label: str = "") -> dict:
        """Capture one record; write CSV + JSON (+PNG) and return a summary."""
        self._require_connected()
        if kind not in ("scope", "logic"):
            raise DeviceError("kind must be scope or logic")
        stamp = datetime.now().strftime("%Y%m%d-%H%M%S-%f")[:-3]
        cap_id = f"{stamp}-{kind}" + (f"-{label}" if label else "")
        out_dir = self.capture_dir / cap_id
        out_dir.mkdir(parents=True, exist_ok=True)
        if kind == "scope":
            data, meta = self._acquire_scope()
            m = {ch: meas.measure_channel(data["time_s"], data[f"{ch}_v"])
                 for ch in ("ch1", "ch2") if f"{ch}_v" in data}
            if "ch1_v" in data and "ch2_v" in data:
                m["phase_ch2_vs_ch1_deg"] = meas.phase_deg(
                    data["time_s"], data["ch1_v"], data["ch2_v"])
            config = self.scope.to_dict()
            png = render.render_scope(self.scope, data, str(out_dir / "screen.png"), m)
        else:
            data, meta = self._acquire_logic(out_dir)
            m = {f"d{c}": {"transitions": int(np.sum(np.diff(data[f'd{c}'].astype(int)) != 0)),
                           "duty_cycle": float(np.mean(data[f"d{c}"]))}
                 for c in self.logic.channels if f"d{c}" in data}
            config = self.logic.to_dict()
            png = render.render_logic(self.logic, data, str(out_dir / "screen.png"))
        csv_path = out_dir / ("waveform.csv" if kind == "scope" else "logic.csv")
        self._write_csv(csv_path, data)
        summary = {
            "id": cap_id, "kind": kind, "backend": self.backend,
            "timestamp": datetime.now().astimezone().isoformat(),
            "config": config, "meta": meta, "measurements": m,
            "files": {"csv": str(csv_path.resolve()), "png": str(Path(png).resolve()),
                      "json": str((out_dir / "capture.json").resolve())},
            "samples": int(len(data["time_s"])),
        }
        (out_dir / "capture.json").write_text(json.dumps(summary, indent=2, default=str))
        self.last_capture = summary
        return summary

    @staticmethod
    def _write_csv(path: Path, data: dict[str, np.ndarray]) -> None:
        keys = ["time_s"] + [k for k in data if k != "time_s"]
        with path.open("w", newline="") as fh:
            writer = csv.writer(fh)
            writer.writerow(keys)
            for row in zip(*(data[k] for k in keys)):
                writer.writerow([f"{v:.9g}" if isinstance(v, float) else int(v) for v in row])

    def measure(self) -> dict:
        """Measurements of the last capture (captures first if none/stopped)."""
        if self.last_capture is None or self.state == "running":
            return self.capture(kind="scope")["measurements"]
        return self.last_capture["measurements"]

    def spectrum(self, channel: str = "ch1") -> dict:
        if self.last_capture is None:
            self.capture(kind="scope")
        csv_path = Path(self.last_capture["files"]["csv"])
        data = np.genfromtxt(csv_path, delimiter=",", names=True)
        key = f"{channel}_v"
        if key not in data.dtype.names:
            raise DeviceError(f"{channel} not present in last capture")
        spec = meas.spectrum(data["time_s"], data[key])
        out = {k: v for k, v in spec.items() if not k.startswith("_")}
        spec_csv = csv_path.parent / f"spectrum-{channel}.csv"
        np.savetxt(spec_csv, np.column_stack([spec["_freqs"], spec["_mag_v"]]),
                   delimiter=",", header="frequency_hz,amplitude_v", comments="")
        out["csv"] = str(spec_csv.resolve())
        return out

    def list_captures(self, limit: int = 20) -> list[dict]:
        if not self.capture_dir.exists():
            return []
        items = []
        for d in sorted(self.capture_dir.iterdir(), reverse=True)[:limit]:
            meta_file = d / "capture.json"
            if meta_file.exists():
                try:
                    j = json.loads(meta_file.read_text())
                    items.append({"id": j["id"], "kind": j["kind"],
                                  "timestamp": j["timestamp"], "files": j["files"]})
                except (ValueError, KeyError):
                    items.append({"id": d.name})
        return items

    # -- sigrok backends --------------------------------------------------
    def _run_sigrok(self, args: list[str], timeout: float = 60.0) -> subprocess.CompletedProcess:
        exe = shutil.which(self.sigrok_cli)
        if not exe:
            raise DeviceError("sigrok-cli not found on PATH")
        return subprocess.run([exe, *args], capture_output=True, text=True,
                              timeout=timeout)

    def sigrok_scan(self) -> dict:
        proc = self._run_sigrok(["--scan"], timeout=30)
        return {"returncode": proc.returncode,
                "stdout": proc.stdout.strip(), "stderr": proc.stderr.strip()}

    def _sigrok_scope(self) -> tuple[dict[str, np.ndarray], dict]:
        cfg = self.scope
        chans = ",".join(c.upper() for c in ("ch1", "ch2")
                         if getattr(cfg, c).enabled)
        tmp = self.capture_dir / ".sigrok-scope.csv"
        tmp.parent.mkdir(parents=True, exist_ok=True)
        proc = self._run_sigrok([
            "--driver", "hantek-6xxx", "--channels", chans,
            "--config", f"samplerate={cfg.sample_rate}",
            "--samples", str(int(cfg.record_length * 1.5)),
            "--output-format", "csv", "--output-file", str(tmp)])
        if proc.returncode != 0 or not tmp.exists():
            raise DeviceError(
                "sigrok-cli scope capture failed (is the H/P switch in H position "
                f"and WinUSB installed?): {proc.stderr.strip()[:500]}")
        raw = np.loadtxt(tmp, delimiter=",", comments=";")
        if raw.ndim == 1:
            raw = raw[:, None]
        data: dict[str, np.ndarray] = {"time_s": np.arange(len(raw)) / cfg.sample_rate}
        enabled = [c for c in ("ch1", "ch2") if getattr(cfg, c).enabled]
        for i, ch in enumerate(enabled):
            if i < raw.shape[1]:
                data[f"{ch}_v"] = raw[:, i] * getattr(cfg, ch).probe_attenuation
        return data, {"triggered": None, "source": "sigrok hantek-6xxx"}

    def _acquire_logic(self, out_dir: Path) -> tuple[dict[str, np.ndarray], dict]:
        cfg = self.logic
        if self.backend == "simulator":
            return simulator.simulate_logic(cfg), {"source": "simulator"}
        if self.backend != "sigrok":
            raise DeviceError("logic capture needs backend=sigrok (or simulator)")
        chans = ",".join(f"D{c}" for c in cfg.channels)
        raw_csv = out_dir / "sigrok-raw.csv"
        args = ["--driver", "fx2lafw", "--channels", chans,
                "--config", f"samplerate={cfg.sample_rate}",
                "--samples", str(cfg.record_length),
                "--output-format", "csv", "--output-file", str(raw_csv)]
        if cfg.trigger_channel is not None:
            edge = {"rising": "r", "falling": "f", "high": "1", "low": "0"}[cfg.trigger_edge]
            args += ["--triggers", f"D{cfg.trigger_channel}={edge}"]
        proc = self._run_sigrok(args, timeout=max(60.0, cfg.record_length / cfg.sample_rate + 30))
        if proc.returncode != 0 or not raw_csv.exists():
            raise DeviceError(
                "sigrok-cli logic capture failed (is the H/P switch in P position, "
                f"fx2lafw WinUSB installed?): {proc.stderr.strip()[:500]}")
        raw = np.loadtxt(raw_csv, delimiter=",", comments=";")
        if raw.ndim == 1:
            raw = raw[:, None]
        data: dict[str, np.ndarray] = {"time_s": np.arange(len(raw)) / cfg.sample_rate}
        for i, c in enumerate(cfg.channels):
            if i < raw.shape[1]:
                data[f"d{c}"] = raw[:, i].astype(np.uint8)
        return data, {"source": "sigrok fx2lafw", "raw_csv": str(raw_csv.resolve())}

    # -- experiments ------------------------------------------------------
    def experiment_run(self, steps: list[dict], label: str = "experiment") -> dict:
        """Run a declarative sequence: [{set:{...}}, {capture:{kind,label}},
        {measure:{}}, {wait_s:1}, {repeat:n, steps:[...]}]. Returns a manifest."""
        stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
        manifest: dict = {"id": f"{stamp}-{label}", "started": time.time(), "results": []}

        def run(step_list: list[dict]) -> None:
            for step in step_list:
                if "repeat" in step:
                    for _ in range(int(step["repeat"])):
                        run(step.get("steps", []))
                elif "set_scope" in step:
                    manifest["results"].append({"set_scope": self.set_scope(**step["set_scope"])})
                elif "set_channel" in step:
                    kw = dict(step["set_channel"])
                    manifest["results"].append(
                        {"set_channel": self.set_channel(kw.pop("channel"), **kw)})
                elif "set_trigger" in step:
                    manifest["results"].append({"set_trigger": self.set_trigger(**step["set_trigger"])})
                elif "set_logic" in step:
                    manifest["results"].append({"set_logic": self.set_logic(**step["set_logic"])})
                elif "capture" in step:
                    kw = step["capture"] or {}
                    manifest["results"].append({"capture": self.capture(**kw)})
                elif "measure" in step:
                    manifest["results"].append({"measure": self.measure()})
                elif "wait_s" in step:
                    time.sleep(min(float(step["wait_s"]), 3600.0))
                    manifest["results"].append({"wait_s": step["wait_s"]})
                elif "start" in step:
                    manifest["results"].append({"start": self.start()})
                elif "stop" in step:
                    manifest["results"].append({"stop": self.stop()})
                else:
                    raise DeviceError(f"unknown experiment step: {step}")

        run(steps)
        manifest["finished"] = time.time()
        out = self.capture_dir / f"{manifest['id']}-manifest.json"
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(json.dumps(manifest, indent=2, default=str))
        manifest["manifest_file"] = str(out.resolve())
        return manifest


def manager_from_env() -> DeviceManager:
    return DeviceManager(
        backend=os.environ.get("OPENHANTEK_MCP_BACKEND", "simulator"),
        capture_dir=os.environ.get("OPENHANTEK_MCP_CAPTURE_DIR", "captures"),
        sigrok_cli=os.environ.get("OPENHANTEK_MCP_SIGROK_CLI", "sigrok-cli"),
    )
