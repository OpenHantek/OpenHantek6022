"""Automatic measurements over a captured record (numpy only)."""
from __future__ import annotations

import numpy as np


def _crossings(t: np.ndarray, v: np.ndarray, level: float, rising: bool,
               hysteresis: float = 0.0) -> np.ndarray:
    """Level crossings with Schmitt hysteresis, so noise near the level
    (very visible on an 8-bit scope) doesn't create phantom edges."""
    out: list[float] = []
    armed = True
    for i in range(1, len(v)):
        if rising:
            if v[i - 1] < level - hysteresis:
                armed = True
            if armed and v[i - 1] < level <= v[i]:
                frac = (level - v[i - 1]) / (v[i] - v[i - 1]) if v[i] != v[i - 1] else 0.0
                out.append(t[i - 1] + frac * (t[i] - t[i - 1]))
                armed = False
        else:
            if v[i - 1] > level + hysteresis:
                armed = True
            if armed and v[i - 1] > level >= v[i]:
                frac = (level - v[i - 1]) / (v[i] - v[i - 1]) if v[i] != v[i - 1] else 0.0
                out.append(t[i - 1] + frac * (t[i] - t[i - 1]))
                armed = False
    return np.asarray(out)


def measure_channel(t: np.ndarray, v: np.ndarray) -> dict:
    """Vpp/Vmax/Vmin/DC/AC/RMS/frequency/period/duty/rise/fall for one channel."""
    v = np.asarray(v, dtype=float)
    t = np.asarray(t, dtype=float)
    dc = float(np.mean(v))
    ac_rms = float(np.sqrt(np.mean((v - dc) ** 2)))
    out: dict = {
        "vpp": float(np.max(v) - np.min(v)),
        "vmax": float(np.max(v)),
        "vmin": float(np.min(v)),
        "vavg_dc": dc,
        "vac_rms": ac_rms,
        "vrms": float(np.sqrt(np.mean(v**2))),
        "frequency_hz": None,
        "period_s": None,
        "duty_cycle": None,
        "rise_time_s": None,
        "fall_time_s": None,
    }
    mid = (out["vmax"] + out["vmin"]) / 2.0
    hyst = 0.1 * out["vpp"]
    rising = _crossings(t, v, mid, True, hyst)
    falling = _crossings(t, v, mid, False, hyst)
    if len(rising) >= 2:
        period = float(np.median(np.diff(rising)))
        out["period_s"] = period
        out["frequency_hz"] = 1.0 / period if period > 0 else None
        # duty: high time between a rising edge and the next falling edge
        highs = []
        for r in rising:
            nxt = falling[falling > r]
            if len(nxt):
                highs.append(nxt[0] - r)
        if highs and period > 0:
            out["duty_cycle"] = float(np.median(highs) / period)
    lo, hi = out["vmin"] + 0.1 * out["vpp"], out["vmin"] + 0.9 * out["vpp"]
    if out["vpp"] > 0:
        def first_after(starts: np.ndarray, ends: np.ndarray) -> list[float]:
            pairs = []
            for a in starts:
                nxt = ends[ends > a]
                if len(nxt):
                    pairs.append(float(nxt[0] - a))
            return pairs

        pairs = first_after(_crossings(t, v, lo, True), _crossings(t, v, hi, True))
        if pairs:
            out["rise_time_s"] = float(np.median(pairs))
        pairs = first_after(_crossings(t, v, hi, False), _crossings(t, v, lo, False))
        if pairs:
            out["fall_time_s"] = float(np.median(pairs))
    return out


def phase_deg(t: np.ndarray, a: np.ndarray, b: np.ndarray) -> float | None:
    """Phase of b relative to a, in degrees (-180..180), via mid-level crossings."""
    def first_rising(v: np.ndarray) -> float | None:
        mid = (np.max(v) + np.min(v)) / 2.0
        c = _crossings(t, v, mid, True, 0.1 * (np.max(v) - np.min(v)))
        return float(c[0]) if len(c) else None

    ma = measure_channel(t, a)
    ta, tb = first_rising(a), first_rising(b)
    if ta is None or tb is None or not ma["period_s"]:
        return None
    deg = ((tb - ta) / ma["period_s"] * 360.0) % 360.0
    return deg - 360.0 if deg > 180.0 else deg


def spectrum(t: np.ndarray, v: np.ndarray) -> dict:
    """FFT summary: dominant peak, THD (harmonics 2..5), plus arrays for CSV."""
    v = np.asarray(v, dtype=float)
    n = len(v)
    dt = float(t[1] - t[0]) if n > 1 else 1.0
    window = np.hanning(n)
    spec = np.fft.rfft((v - np.mean(v)) * window)
    freqs = np.fft.rfftfreq(n, dt)
    mag = np.abs(spec) * 2.0 / np.sum(window)  # amplitude in volts (peak)
    if len(mag) > 1:
        peak = int(np.argmax(mag[1:]) + 1)
    else:
        peak = 0
    thd = None
    if peak > 0 and mag[peak] > 0:
        harm = 0.0
        for k in range(2, 6):
            idx = peak * k
            if idx < len(mag):
                harm += float(mag[idx]) ** 2
        thd = float(np.sqrt(harm) / mag[peak])
    return {
        "dominant_frequency_hz": float(freqs[peak]) if len(freqs) else None,
        "dominant_amplitude_v": float(mag[peak]) if len(mag) else None,
        "thd": thd,
        "_freqs": freqs,
        "_mag_v": mag,
    }
