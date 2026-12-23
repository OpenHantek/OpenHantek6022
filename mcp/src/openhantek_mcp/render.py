"""Render captures as scope / logic-analyzer screen images (PNG)."""
from __future__ import annotations

import os

os.environ.setdefault("MPLBACKEND", "Agg")
import matplotlib  # noqa: E402

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

from .config import LogicConfig, ScopeConfig  # noqa: E402


def _eng(value: float, unit: str) -> str:
    for scale, prefix in [(1e9, "G"), (1e6, "M"), (1e3, "k"), (1, ""), (1e-3, "m"), (1e-6, "u"), (1e-9, "n")]:
        if abs(value) >= scale:
            return f"{value / scale:.4g} {prefix}{unit}"
    return f"{value:.4g} {unit}"


def render_scope(cfg: ScopeConfig, data: dict[str, np.ndarray], path: str,
                 measurements: dict | None = None, title: str = "") -> str:
    t = data["time_s"]
    fig, ax = plt.subplots(figsize=(12, 7), dpi=110)
    fig.patch.set_facecolor("#101418")
    ax.set_facecolor("#101418")
    colors = {"ch1_v": "#ffd23f", "ch2_v": "#4cc9f0"}
    for key in ("ch1_v", "ch2_v"):
        if key in data:
            label = key[:3].upper()
            ch = cfg.ch1 if key == "ch1_v" else cfg.ch2
            ax.plot(t, data[key], color=colors[key], lw=1.1,
                    label=f"{label} {_eng(ch.volts_per_div * ch.probe_attenuation, 'V')}/div")
    # 10x8 division grid, like a scope screen
    ax.set_xlim(t[0], t[-1])
    divs_x = np.linspace(t[0], t[-1], 11)
    ax.set_xticks(divs_x)
    ax.set_xticklabels([_eng(v, "s") for v in divs_x], color="#c9d1d9", fontsize=8)
    ax.tick_params(colors="#c9d1d9", labelsize=8)
    for spine in ax.spines.values():
        spine.set_color("#3a4552")
    ax.grid(True, color="#2a333f", lw=0.6)
    ax.axhline(cfg.trigger.level_v, color="#ff6b6b", lw=0.9, ls="--",
               label=f"trig {cfg.trigger.source.upper()} {cfg.trigger.level_v:.3g} V {cfg.trigger.edge}")
    ax.set_ylabel("V", color="#c9d1d9")
    head = title or "Hantek 6022BL"
    ax.set_title(
        f"{head}  |  {_eng(cfg.sample_rate, 'S/s')}  |  {_eng(cfg.time_per_div, 's')}/div"
        f"  |  {len(t)} samples",
        color="#e6edf3", fontsize=11, loc="left")
    if measurements:
        lines = []
        for ch, m in measurements.items():
            if isinstance(m, dict) and "vpp" in m:
                freq = _eng(m["frequency_hz"], "Hz") if m.get("frequency_hz") else "-"
                lines.append(f"{ch.upper()}: Vpp={m['vpp']:.4g} V  Vrms={m['vrms']:.4g} V  f={freq}")
        if lines:
            ax.text(0.01, 0.02, "\n".join(lines), transform=ax.transAxes,
                    color="#e6edf3", fontsize=9, family="monospace",
                    bbox=dict(facecolor="#161c24", edgecolor="#3a4552", alpha=0.9))
    leg = ax.legend(loc="upper right", fontsize=8, facecolor="#161c24", edgecolor="#3a4552")
    for text in leg.get_texts():
        text.set_color("#e6edf3")
    fig.tight_layout()
    fig.savefig(path, facecolor=fig.get_facecolor())
    plt.close(fig)
    return path


def render_logic(cfg: LogicConfig, data: dict[str, np.ndarray], path: str,
                 title: str = "") -> str:
    t = data["time_s"]
    chans = [c for c in cfg.channels if f"d{c}" in data]
    fig, axes = plt.subplots(len(chans), 1, figsize=(12, max(2.5, 0.55 * len(chans))),
                             dpi=110, sharex=True, squeeze=False)
    fig.patch.set_facecolor("#101418")
    for ax, ch in zip(axes[:, 0], chans):
        ax.set_facecolor("#101418")
        ax.step(t, data[f"d{ch}"], where="post", color="#7ee787", lw=1.0)
        ax.set_ylim(-0.25, 1.35)
        ax.set_yticks([0, 1])
        ax.set_ylabel(f"D{ch}", color="#c9d1d9", fontsize=8, rotation=0, labelpad=22)
        ax.tick_params(colors="#c9d1d9", labelsize=7)
        ax.grid(True, axis="x", color="#2a333f", lw=0.5)
        for spine in ax.spines.values():
            spine.set_color("#3a4552")
    axes[-1, 0].set_xlabel("time (s)", color="#c9d1d9")
    fig.suptitle(title or f"Hantek 6022BL logic  |  {_eng(cfg.sample_rate, 'S/s')}  |  {len(t)} samples",
                 color="#e6edf3", fontsize=11, x=0.02, ha="left")
    fig.tight_layout(rect=(0, 0, 1, 0.96))
    fig.savefig(path, facecolor=fig.get_facecolor())
    plt.close(fig)
    return path
