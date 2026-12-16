# SPDX-License-Identifier: GPL-2.0-or-later
"""Stand-alone reference driver for the Hantek DSO-6082BE (stock Hantek firmware).

It mirrors openhantek/src/hantekprotocol/dso6082.cpp and is used by test_hardware.py to verify
the protocol on a real scope. See 6082BE.md for the protocol description. Needs pyusb.

Never send vendor request 0xF1: it writes the calibration EEPROM.
"""
import struct
import time

import usb.core
import usb.util

VID_NOFW, VID_FW, PID = 0x04b4, 0x04b5, 0x6081
VDIV = [10e-3, 20e-3, 50e-3, 100e-3, 200e-3, 500e-3, 1.0, 2.0, 5.0]
COUNTS_PER_DIV = 28  # the DLLs use 25, which reads 12 % high
# (samplerate, mode, divider), same order as Dso6082::samplerates()
SAMPLERATES = [
    (250e6, 5, 0), (100e6, 7, 0), (50e6, 6, 0), (25e6, 2, 2), (10e6, 2, 8), (5e6, 2, 18), (2.5e6, 2, 38),
    (1e6, 2, 98), (500e3, 2, 198), (250e3, 2, 398), (100e3, 2, 998), (50e3, 2, 1998), (25e3, 2, 3998),
    (10e3, 2, 9998),
]
BLOCK_SAMPLES = 32768


def load_firmware(hexfile, timeout=5.0):
    """Upload the firmware into the FX2 RAM (volatile) and wait for the renumeration."""
    dev = usb.core.find(idVendor=VID_NOFW, idProduct=PID)
    if dev is None:
        raise RuntimeError('no DSO-6082BE without firmware (04b4:6081) found')

    def poke(addr, data):
        if dev.ctrl_transfer(0x40, 0xA0, addr, 0, data, timeout=1000) != len(data):
            raise RuntimeError('firmware write failed at 0x%04x' % addr)

    poke(0xE600, b'\x01')  # hold the CPU in reset
    for line in open(hexfile):
        line = line.strip()
        if not line.startswith(':'):
            continue
        b = bytes.fromhex(line[1:])
        n, addr, typ = b[0], b[1] << 8 | b[2], b[3]
        if typ == 1:
            break
        if typ == 0:
            poke(addr, b[4:4 + n])
            if bytes(dev.ctrl_transfer(0xC0, 0xA0, addr, 0, n, timeout=1000)) != b[4:4 + n]:
                raise RuntimeError('firmware verify failed at 0x%04x' % addr)
    try:
        poke(0xE600, b'\x00')  # start the CPU, the device renumerates
    except usb.core.USBError:
        pass
    t0 = time.time()
    while time.time() - t0 < timeout:
        time.sleep(0.1)
        if usb.core.find(idVendor=VID_FW, idProduct=PID):
            time.sleep(0.2)
            return
    raise RuntimeError('no renumeration as 04b5:6081')


def gray_decode(value):
    """The capture state reply carries the ring buffer position Gray coded (as the DSO-2090)."""
    result, bit = value, 1
    while bit <= 0xffff:
        if result & bit:
            result ^= bit - 1
        bit <<= 1
    return result


def samplerate_command(sid):
    _, mode, d = SAMPLERATES[sid]
    a = b = 0
    if mode == 6:
        a, b = 0xffff, 0x0001
    elif mode == 2:
        a, b = ~d & 0xffff, ~(d // 2 - 1) & 0xffff
    return bytes([0x0e, 0x00, mode, 0x00]) + struct.pack('<H', a) + b'\0\0' + struct.pack('<H', b)


def offset_dac(lo, hi, position):
    return (hi * 16 * 255 - (hi - lo) * 16 * position) // 255


def relay_bits(v1, v2, dc1=True, dc2=True):
    bits = 0x04
    if v1 >= 6: bits |= 0x01
    if v1 >= 3: bits |= 0x40
    if v2 >= 6: bits |= 0x02
    if v2 >= 3: bits |= 0x20
    if not dc1: bits |= 0x08
    if not dc2: bits |= 0x80
    return bits


class DSO6082:
    def __init__(self):
        self.dev = usb.core.find(idVendor=VID_FW, idProduct=PID)
        if self.dev is None:
            raise RuntimeError('no DSO-6082BE with firmware (04b5:6081) found')
        self.dev.set_configuration()
        usb.util.claim_interface(self.dev, 0)
        self.flush()
        self.cal_raw = bytes(self.dev.ctrl_transfer(0xC0, 0xA2, 0x08, 0, 88, timeout=1000))
        w = struct.unpack('>44H', self.cal_raw)
        self.cal = [(w[2 * i], w[2 * i + 1]) for i in range(20)]  # CH1 0..8, CH2 9..17, EXT 18..19

    def close(self):
        usb.util.release_interface(self.dev, 0)
        usb.util.dispose_resources(self.dev)

    def flush(self):
        while True:
            try:
                self.dev.read(0x86, 512, timeout=50)
            except usb.core.USBError:
                break

    def high_speed(self):
        return bytes(self.dev.ctrl_transfer(0xC0, 0xB2, 0, 0, 10, timeout=1000))[0] == 1

    def cmd(self, data):
        self.dev.ctrl_transfer(0x40, 0xB3, 0, 0, bytes([0x0f, 3, 3, 3, 0, 0, 0, 0, 0, 0]), timeout=1000)
        self.dev.write(0x02, bytes(data), timeout=1000)

    def relays(self, bits):
        for i in (0, 1, 2, 3, 5, 6, 7):
            v = (1 << i) if bits & (1 << i) else ~(1 << i) & 0xff
            self.dev.ctrl_transfer(0x40, 0xE4, 0, 0, bytes([v]), timeout=1000)
            time.sleep(0.010)  # the coil needs the pulse for a few ms (2 ms suffice)
        self.dev.ctrl_transfer(0x40, 0xE4, 0, 0, b'\x00', timeout=1000)

    def configure(self, v1=6, v2=6, dc1=True, dc2=True, sid=7, cal_pair2=None, dac2=None):
        """Same sequence as Dso6082::configure(). cal_pair2 / dac2 override the CH2 offset (tests)."""
        self.cmd([0x0c, 0x0f, 0x02, 0x00, 0x02, 0x00, 0x00, 0x00])
        self.cmd([0x0b, 0x0f, 0x02, 0x00])
        self.cmd([0x0d, 0x0f, 0x02, 0x00])
        self.cmd(samplerate_command(sid))
        self.cmd([0x0f, 0x00, 0xfe, 0x3f, 0x00, 0x00, 0xfe, 0x3f, 0x00, 0x00, 0x00, 0x00])
        self.cmd([0x00, 0x0f, 0, 0, 0, 0, 0, 0])
        self.cmd([0x07, 0x0f, 0x30 | v1 % 3 | (v2 % 3) << 2, 0, 0, 0, 0, 0])
        self.relays(relay_bits(v1, v2, dc1, dc2))
        o1 = offset_dac(*self.cal[v1], 128)
        o2 = offset_dac(*self.cal[9 + v2 if cal_pair2 is None else cal_pair2], 128)
        if dac2 is not None:
            o2 = dac2
        self.cmd(bytes([0x12, 0x0f]) + struct.pack('<HHH', o1, o2, o1))

    def state(self):
        """Capture state; the ring buffer position of the last reply (index of the newest sample)
        is kept in self.position."""
        self.cmd([0x06, 0x00])
        st = bytes(self.dev.read(0x86, 512, timeout=2000))
        self.position = gray_decode(st[2] | st[3] << 8) % BLOCK_SAMPLES
        return st[0]

    def acquire(self, timeout=10.0, rotate=True):
        """Forced block, returns (ch1, ch2, states seen while waiting).
        The block is a ring buffer, rotate=True puts the oldest sample (position + 1) first."""
        self.cmd([0x03, 0x00])
        self.cmd([0x04, 0x00])
        t0 = time.time()
        states = []
        while True:
            s = self.state()
            states.append(s)
            if s == 3 and any(x != 3 for x in states):
                break
            if s == 0:
                self.cmd([0x02, 0x00])
            if time.time() - t0 > timeout:
                raise TimeoutError('capture states %r' % states[-10:])
            time.sleep(0.001)
        self.cmd([0x05, 0x00])
        data = bytearray()
        while len(data) < 2 * BLOCK_SAMPLES:
            data += bytes(self.dev.read(0x86, 2 * BLOCK_SAMPLES - len(data), timeout=2000))
        if rotate:
            p = 2 * ((self.position + 1) % BLOCK_SAMPLES)
            data = data[p:] + data[:p]
        return bytes(data[1::2]), bytes(data[0::2]), states
