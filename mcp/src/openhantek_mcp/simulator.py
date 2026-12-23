"""Deterministic signal simulator.

Lets every MCP tool be exercised (and tested in CI) with no hardware, and
gives an agent a safe dry-run target. CH1 = sine at the cal-output frequency,
CH2 = phase-shifted square; logic = counter + UART-like burst on D0/D1.
"""
from __future__ import annotations

import numpy as np

from .config import LogicConfig, ScopeConfig


def simulate_scope(cfg: ScopeConfig, phase: float = 0.0) -> dict[str, np.ndarray]:
    n = cfg.record_length * 2  # extra pre-roll for trigger alignment
    t = np.arange(n) / cfg.sample_rate
    f = cfg.cal_output_hz
    rng = np.random.default_rng(6022)
    out: dict[str, np.ndarray] = {"time_s": t}
    if cfg.ch1.enabled:
        amp = 0.6 * cfg.ch1.full_scale_v
        v = amp * np.sin(2 * np.pi * f * t + phase) + 0.01 * amp * rng.standard_normal(n)
        out["ch1_v"] = v + cfg.ch1.offset_v
    if cfg.ch2.enabled:
        amp = 0.5 * cfg.ch2.full_scale_v
        v = amp * np.sign(np.sin(2 * np.pi * f * t + phase - np.pi / 3))
        out["ch2_v"] = v + cfg.ch2.offset_v
    return out


def simulate_logic(cfg: LogicConfig) -> dict[str, np.ndarray]:
    n = cfg.record_length * 2  # extra pre-roll for trigger alignment
    t = np.arange(n) / cfg.sample_rate
    data: dict[str, np.ndarray] = {"time_s": t}
    counter = (np.arange(n) // max(1, n // 256)) % 256
    for ch in cfg.channels:
        if ch < 8:
            data[f"d{ch}"] = ((counter >> ch) & 1).astype(np.uint8)
        elif ch == 8:  # clock at sample_rate/100
            data[f"d{ch}"] = ((np.arange(n) // 50) % 2).astype(np.uint8)
        else:
            data[f"d{ch}"] = np.zeros(n, dtype=np.uint8)
    return data


def find_trigger(t: np.ndarray, v: np.ndarray, level: float, edge: str,
                 position: float) -> int | None:
    """Index of the trigger point so that `position` of the record precedes it.

    The 6022 has no hardware trigger; OpenHantek6022 (and this server) find
    the crossing in software over the streamed samples.
    """
    above = v >= level
    if edge == "rising":
        idx = np.where(~above[:-1] & above[1:])[0] + 1
    else:
        idx = np.where(above[:-1] & ~above[1:])[0] + 1
    want = int(position * len(v))
    after = idx[idx >= want]
    if len(after):
        return int(after[0])
    return int(idx[-1]) if len(idx) else None
