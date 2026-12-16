# SPDX-License-Identifier: GPL-2.0-or-later
"""Hardware verification of the DSO-6082BE protocol.

Needs a DSO-6082BE with the probe of CH1 (switch on 1x) on the probe compensation output and
nothing connected to CH2. The firmware is loaded if the scope has none yet.

    pip install pyusb pytest
    pytest -v utils/dso6082be/test_hardware.py

All tests are skipped when no scope is connected. DSO6082BE_FIRMWARE may point to the firmware
file, default is the OpenHantek data directory (see extract_firmware.py).
"""
import os
import statistics

import pytest
import usb.core

import dso6082
from dso6082 import DSO6082, SAMPLERATES, VDIV, COUNTS_PER_DIV, BLOCK_SAMPLES
from extract_firmware import default_output

CAL_FREQUENCY = 1000.0  # probe compensation output, measured 999.4 Hz
ZERO = 128


@pytest.fixture(scope='module')
def scope():
    if usb.core.find(idVendor=dso6082.VID_NOFW, idProduct=dso6082.PID):
        firmware = os.environ.get('DSO6082BE_FIRMWARE', str(default_output()))
        if not os.path.exists(firmware):
            pytest.skip('firmware %s not found, run extract_firmware.py' % firmware)
        dso6082.load_firmware(firmware)
    if not usb.core.find(idVendor=dso6082.VID_FW, idProduct=dso6082.PID):
        pytest.skip('no DSO-6082BE connected')
    s = DSO6082()
    yield s
    s.close()


def levels(x):
    """Low and high level of a square wave (medians, robust against overshoot and noise)."""
    mid = (max(x) + min(x)) / 2
    return statistics.median(v for v in x if v < mid), statistics.median(v for v in x if v >= mid)


def edges(x, rising):
    """Edge positions with hysteresis (30 % / 70 % of the amplitude) to ignore noise."""
    lo, hi = min(x), max(x)
    low, high = lo + 0.3 * (hi - lo), lo + 0.7 * (hi - lo)
    result, state = [], None
    for i, v in enumerate(x):
        if v <= low:
            if state is True and not rising:
                result.append(i)
            state = False
        elif v >= high:
            if state is False and rising:
                result.append(i)
            state = True
    return result


def rising_edges(x):
    return edges(x, True)


def falling_edges(x):
    return edges(x, False)


def periods(x):
    e = rising_edges(x)
    return [b - a for a, b in zip(e, e[1:])]


def phases(x):
    """Durations of all complete high and low phases (edge to next edge)."""
    e = sorted(rising_edges(x) + falling_edges(x))
    return [b - a for a, b in zip(e, e[1:])]


# --- USB and firmware ---

def test_high_speed(scope):
    assert scope.high_speed()


def test_calibration_plausible(scope):
    assert len(scope.cal_raw) == 88
    for lo, hi in scope.cal:
        assert 0 < lo < hi <= 0xff  # (min, max) of the offset DAC / 16


# --- capture sequence ---

def test_capture_state_sequence(scope):
    scope.configure(sid=7)
    ch1, ch2, states = scope.acquire()
    assert states[-1] == 3                 # 3 = data ready
    assert set(states) <= {0, 1, 3}         # 0 = filling pre-trigger, 1 = triggered
    assert len(ch1) == len(ch2) == BLOCK_SAMPLES


def test_repeated_capture(scope):
    """A new block must be captured every time, not the old one returned (state stays 3)."""
    scope.configure(sid=7)
    blocks = [scope.acquire()[0] for _ in range(3)]
    assert blocks[0] != blocks[1] != blocks[2]


def test_ring_buffer_rotation(scope):
    """The block is a ring buffer, the newest sample is at the Gray coded position of the state
    reply. Unrotated blocks show a phase jump of the periodic signal, rotated ones must not."""
    scope.configure(v1=6, sid=7)  # 1 MS/s: 32 periods per block
    jumps = 0
    for _ in range(5):
        ch1, _, _ = scope.acquire(rotate=False)
        position = scope.position
        unrotated = periods(ch1)
        p = (position + 1) % BLOCK_SAMPLES
        rotated = periods(ch1[p:] + ch1[:p])
        median = statistics.median(rotated)
        assert max(abs(t - median) for t in rotated) <= 0.01 * median
        jumps += max(abs(t - median) for t in unrotated) > 0.05 * median
    assert jumps >= 3  # the discontinuity is real (it is only missing if it falls onto an edge)


# --- data format ---

def test_channel_mapping(scope):
    """Odd bytes = CH1 (probe compensation square wave), even bytes = CH2 (open input)."""
    scope.configure(v1=6, v2=6, sid=9)
    ch1, ch2, _ = scope.acquire()
    assert max(ch1) - min(ch1) > 30
    assert max(ch2) - min(ch2) < 10


@pytest.mark.parametrize('v', range(len(VDIV)))
def test_zero_line(scope, v):
    """Offset DAC from calibration pair 9 + v puts 0 V of the open CH2 to 0x80."""
    scope.configure(v1=6, v2=v, sid=9)
    _, ch2, _ = scope.acquire()
    assert abs(statistics.mean(ch2[100:]) - ZERO) < 3


def test_positive_voltage_gives_larger_values(scope):
    scope.configure(v1=6, sid=9)
    ch1, _, _ = scope.acquire()
    assert abs(min(ch1[100:]) - ZERO) < 4   # low level of the square wave is 0 V
    assert max(ch1) > ZERO + 30


# --- gain and relays ---

def test_gain_scale(scope):
    """About 29 counts per division in all ranges: the amplitude in volts must agree. The
    sensitive ranges clip the probe compensation signal at 0xff, the gain must still rise."""
    volts, previous = {}, None
    for v in range(len(VDIV)):
        scope.configure(v1=v, sid=9)
        ch1, _, _ = scope.acquire()
        x = ch1[100:]
        if max(x) == 0xff:  # clipped
            assert v <= 4, 'only the sensitive ranges may clip the probe compensation signal'
            continue
        low, high = levels(x)
        counts = high - low
        if previous is not None:
            assert counts < previous  # less sensitive with every step
        previous = counts
        if counts >= 25:  # enough resolution for a comparison
            volts[v] = counts / COUNTS_PER_DIV * VDIV[v]
    assert len(volts) >= 2, volts
    median = statistics.median(volts.values())
    assert 1.85 < median < 2.15, volts  # the probe compensation signal is 2 V
    for v, u in volts.items():
        assert abs(u - median) / median < 0.06, volts


def test_relays_switch_both_ways(scope):
    """The attenuator relays have to move in both directions on every change, not only after a
    reset: 2 V/div and 200 mV/div share the fine step (v % 3), only the relays tell them apart.
    Relay pulses that are too short leave both ranges with the same amplitude."""
    amplitude = {}
    for v in (7, 4, 7, 4):
        scope.configure(v1=v, sid=9)
        ch1, _, _ = scope.acquire()
        low, high = levels(ch1[100:])
        amplitude.setdefault(v, []).append(high - low)
    for a2, a200 in zip(amplitude[7], amplitude[4]):
        assert a200 > 5 * a2, amplitude  # 10 x more sensitive, the 200 mV range may clip


def test_coupling_ac_dc(scope):
    scope.configure(v1=6, dc1=True, sid=9)
    dc, _, _ = scope.acquire()
    scope.configure(v1=6, dc1=False, sid=9)
    scope.acquire()                          # let the coupling capacitor settle
    ac, _, _ = scope.acquire()
    assert statistics.mean(dc) > ZERO + 15   # DC: square wave from 0 V up
    assert abs(statistics.mean(ac) - ZERO) < 5  # AC: centred around 0 V
    assert min(ac) < ZERO - 15


# --- sample rates ---

@pytest.mark.parametrize('sid', [i for i, r in enumerate(SAMPLERATES) if r[0] <= 10e6])
def test_samplerate(scope, sid):
    """100 MS/s / (d + 2), measured with the probe compensation signal (999.4 Hz)."""
    rate = SAMPLERATES[sid][0]
    scope.configure(v1=6, sid=sid)
    ch1, _, _ = scope.acquire()
    p = periods(ch1)
    assert len(p) >= 2, 'need at least three rising edges'
    for period in p:
        assert abs(rate / period - CAL_FREQUENCY) / CAL_FREQUENCY < 0.005 + 2 / period


@pytest.mark.parametrize('sid', [i for i, r in enumerate(SAMPLERATES) if 25e6 <= r[0] <= 50e6])
def test_fast_samplerate(scope, sid):
    """Less than one period fits into the block: compare the duration of a complete high or low
    phase of the square wave with the one measured at 1 MS/s."""
    scope.configure(v1=6, sid=7)
    reference = statistics.median(phases(scope.acquire()[0])) / 1e6  # seconds
    rate = SAMPLERATES[sid][0]
    scope.configure(v1=6, sid=sid)
    for _ in range(30):  # the forced trigger point is random, a complete phase is not always captured
        ch1 = scope.acquire()[0]
        if max(ch1) - min(ch1) < 30:  # no edge in the block
            continue
        p = phases(ch1)
        if p:
            assert abs(p[0] / rate - reference) / reference < 0.01
            return
    pytest.fail('no complete phase captured')


@pytest.mark.parametrize('sid', [i for i, r in enumerate(SAMPLERATES) if r[0] > 50e6])
def test_fastest_samplerates_deliver_data(scope, sid):
    """100 and 250 MS/s: the block covers less than half a period of the only available
    reference signal, so only the capture itself is checked."""
    scope.configure(v1=6, sid=sid)
    ch1, ch2, states = scope.acquire()
    assert states[-1] == 3 and len(ch1) == BLOCK_SAMPLES
