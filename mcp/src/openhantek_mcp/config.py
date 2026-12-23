"""Validated configuration model for the 6022BE/BL.

Values mirror what the hardware / OpenHantek6022 actually support, so an
agent gets a clear error (with the valid range) instead of a silent clamp.
"""
from __future__ import annotations

from dataclasses import asdict, dataclass, field

# OpenHantek6022 sample rates (S/s); 24/30 MS/s are CH1-only on real HW.
SAMPLE_RATES = [
    100, 200, 500,
    1_000, 2_000, 5_000, 10_000, 20_000, 50_000, 100_000, 200_000, 500_000,
    1_000_000, 2_000_000, 5_000_000, 10_000_000, 12_000_000, 15_000_000,
    24_000_000, 30_000_000,
]
# Vertical sensitivity steps (V/div), 8 vertical divisions on screen.
VOLTS_PER_DIV = [0.02, 0.05, 0.1, 0.2, 0.5, 1.0, 2.0, 5.0]
TIME_PER_DIV = [
    1e-8, 2e-8, 5e-8, 1e-7, 2e-7, 5e-7, 1e-6, 2e-6, 5e-6, 1e-5, 2e-5, 5e-5,
    1e-4, 2e-4, 5e-4, 1e-3, 2e-3, 5e-3, 1e-2, 2e-2, 5e-2, 0.1, 0.2, 0.5,
    1.0, 2.0, 5.0, 10.0,
]
TRIGGER_MODES = ("auto", "normal", "single", "roll")
TRIGGER_EDGES = ("rising", "falling")
TRIGGER_SOURCES = ("ch1", "ch2")
COUPLINGS = ("dc", "ac")  # ac needs the hardware mod on a stock 6022
MAX_INPUT_V = 5.0  # direct input range of the 6022 front end (+-5 V)


def _nearest(value: float, options: list[float]) -> float:
    return min(options, key=lambda o: abs(o - value))


@dataclass
class ChannelConfig:
    enabled: bool = True
    volts_per_div: float = 1.0
    probe_attenuation: float = 1.0  # 1, 10, 100...
    coupling: str = "dc"
    offset_v: float = 0.0  # display offset (software), in volts at the probe tip

    def validate(self, name: str) -> None:
        if self.volts_per_div not in VOLTS_PER_DIV:
            raise ValueError(
                f"{name}.volts_per_div={self.volts_per_div} invalid; "
                f"use one of {VOLTS_PER_DIV} (nearest: {_nearest(self.volts_per_div, VOLTS_PER_DIV)})"
            )
        if self.probe_attenuation <= 0:
            raise ValueError(f"{name}.probe_attenuation must be > 0")
        if self.coupling not in COUPLINGS:
            raise ValueError(f"{name}.coupling must be one of {COUPLINGS}")

    @property
    def full_scale_v(self) -> float:
        """Peak voltage that fills half the screen, at the probe tip."""
        return 4.0 * self.volts_per_div * self.probe_attenuation


@dataclass
class TriggerConfig:
    source: str = "ch1"
    level_v: float = 0.0
    edge: str = "rising"
    mode: str = "auto"
    position: float = 0.5  # fraction of the record before the trigger point
    filter: str = "normal"  # hf | normal | lf (software, as in OpenHantek6022)

    def validate(self) -> None:
        if self.source not in TRIGGER_SOURCES:
            raise ValueError(f"trigger.source must be one of {TRIGGER_SOURCES}")
        if self.edge not in TRIGGER_EDGES:
            raise ValueError(f"trigger.edge must be one of {TRIGGER_EDGES}")
        if self.mode not in TRIGGER_MODES:
            raise ValueError(f"trigger.mode must be one of {TRIGGER_MODES}")
        if not 0.0 <= self.position <= 1.0:
            raise ValueError("trigger.position must be between 0 and 1")
        if self.filter not in ("hf", "normal", "lf"):
            raise ValueError("trigger.filter must be hf, normal or lf")


@dataclass
class ScopeConfig:
    ch1: ChannelConfig = field(default_factory=ChannelConfig)
    ch2: ChannelConfig = field(default_factory=lambda: ChannelConfig(enabled=False))
    sample_rate: int = 1_000_000
    record_length: int = 20_000  # samples per channel (OpenHantek6022 default)
    time_per_div: float = 1e-3
    trigger: TriggerConfig = field(default_factory=TriggerConfig)
    cal_output_hz: float = 1_000.0  # calibration square wave, 32 Hz..100 kHz

    def validate(self) -> None:
        self.ch1.validate("ch1")
        self.ch2.validate("ch2")
        if not self.ch1.enabled and not self.ch2.enabled:
            raise ValueError("at least one channel must be enabled")
        if self.sample_rate not in SAMPLE_RATES:
            raise ValueError(
                f"sample_rate={self.sample_rate} invalid; use one of {SAMPLE_RATES} "
                f"(nearest: {_nearest(self.sample_rate, SAMPLE_RATES)})"
            )
        if self.ch1.enabled and self.ch2.enabled and self.sample_rate > 15_000_000:
            raise ValueError("sample_rate above 15 MS/s is CH1-only on the 6022; disable ch2")
        if not 100 <= self.record_length <= 10_000_000:
            raise ValueError("record_length must be between 100 and 10,000,000")
        if self.time_per_div not in TIME_PER_DIV:
            raise ValueError(
                f"time_per_div={self.time_per_div} invalid; use one of {TIME_PER_DIV} "
                f"(nearest: {_nearest(self.time_per_div, TIME_PER_DIV)})"
            )
        if not 32.0 <= self.cal_output_hz <= 100_000.0:
            raise ValueError("cal_output_hz must be between 32 and 100000")
        self.trigger.validate()

    def to_dict(self) -> dict:
        return asdict(self)


@dataclass
class LogicConfig:
    """6022BL logic analyzer (P position of the H/P switch, fx2lafw)."""

    sample_rate: int = 1_000_000
    channels: list[int] = field(default_factory=lambda: list(range(16)))
    record_length: int = 100_000
    trigger_channel: int | None = None
    trigger_edge: str = "rising"  # rising | falling | high | low
    pretrigger_fraction: float = 0.1

    def validate(self) -> None:
        if not 1_000 <= self.sample_rate <= 24_000_000:
            raise ValueError("logic sample_rate must be between 1 kS/s and 24 MS/s")
        if not self.channels or any(not 0 <= c <= 15 for c in self.channels):
            raise ValueError("logic channels must be a non-empty subset of 0..15")
        if not 100 <= self.record_length <= 100_000_000:
            raise ValueError("logic record_length must be between 100 and 100,000,000")
        if self.trigger_channel is not None and not 0 <= self.trigger_channel <= 15:
            raise ValueError("logic trigger_channel must be 0..15 or null")
        if self.trigger_edge not in ("rising", "falling", "high", "low"):
            raise ValueError("logic trigger_edge must be rising, falling, high or low")
        if not 0.0 <= self.pretrigger_fraction <= 0.9:
            raise ValueError("logic pretrigger_fraction must be between 0 and 0.9")

    def to_dict(self) -> dict:
        return asdict(self)
