#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Extract the DSO-6082BE firmware from the Hantek Windows driver.

The firmware is proprietary and cannot be distributed with OpenHantek. The Hantek loader driver
(Hantek6082BEX861.sys, ...AMD641.sys, ...IA641.sys) contains it as an array of Cypress
INTEL_HEX_RECORD structs (22 bytes: length, pad, address LE16, type, 16 data bytes, pad).

Usage:
    extract_firmware.py Hantek6082BE-Win11.zip        (driver archive from hantek.com)
    extract_firmware.py Hantek6082BEAMD641.sys        (or a loader driver file)

The result is written as dso6082be-firmware.hex into the OpenHantek data directory
(~/.local/share/OpenHantek/OpenHantek6022/firmware/ on Linux) or to --output.
"""
import argparse
import hashlib
import os
import pathlib
import struct
import sys
import zipfile

RECORD_SIZE = 22
MIN_RECORDS = 100
# SHA-256 of the firmware image (code bytes) of the known driver versions
KNOWN_IMAGES = {
    '134bdee63ad64de1a6bbbdf8a92a7113afa18a2b9ffc0ec3824a7e16b285aaf1': 'Hantek6082BE-Win11.zip (2025-11-25), HT6082_Software.zip',
}


def find_records(data):
    """Return the longest run of valid hex records that ends with an EOF record."""
    best = []
    for start in range(len(data) - RECORD_SIZE):
        if data[start] != 16 or data[start + 2:start + 5] != b'\0\0\0':  # first record: 16 bytes at 0x0000
            continue
        records, pos = [], start
        while pos + RECORD_SIZE <= len(data):
            length, address, rtype = data[pos], struct.unpack_from('<H', data, pos + 2)[0], data[pos + 4]
            if rtype == 1:
                records.append((0, 0, 1, b''))
                break
            if rtype != 0 or length > 16:
                break
            records.append((length, address, rtype, data[pos + 5:pos + 5 + length]))
            pos += RECORD_SIZE
        if len(records) > max(len(best), MIN_RECORDS) and records[-1][2] == 1:
            best = records
    return best


def intel_hex(records):
    lines = []
    for length, address, rtype, payload in records:
        b = bytes([length, address >> 8, address & 0xff, rtype]) + payload
        lines.append(':%s%02X' % (b.hex().upper(), -sum(b) & 0xff))
    return '\n'.join(lines) + '\n'


def image_hash(records):
    image = bytearray(0x4000)
    for length, address, rtype, payload in records:
        if rtype == 0:
            image[address:address + length] = payload
    return hashlib.sha256(bytes(image)).hexdigest()


def driver_files(path):
    if zipfile.is_zipfile(path):
        with zipfile.ZipFile(path) as z:
            for name in z.namelist():
                base = os.path.basename(name).lower()
                if base.startswith('hantek6082be') and base.endswith('1.sys'):  # loader drivers
                    yield name, z.read(name)
    else:
        yield str(path), pathlib.Path(path).read_bytes()


def default_output():
    if sys.platform.startswith('win'):
        base = pathlib.Path(os.environ.get('APPDATA', '~')) / 'OpenHantek' / 'OpenHantek6022'
    elif sys.platform == 'darwin':
        base = pathlib.Path('~/Library/Application Support/OpenHantek/OpenHantek6022')
    else:
        base = pathlib.Path(os.environ.get('XDG_DATA_HOME', '~/.local/share')) / 'OpenHantek' / 'OpenHantek6022'
    return base.expanduser() / 'firmware' / 'dso6082be-firmware.hex'


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('driver', help='Hantek driver zip or loader .sys file')
    parser.add_argument('-o', '--output', type=pathlib.Path, default=default_output())
    args = parser.parse_args()

    found = {}
    for name, data in driver_files(args.driver):
        records = find_records(data)
        if records:
            found[name] = records
            print('%s: %d records, %d bytes' % (name, len(records), sum(r[0] for r in records)))
    if not found:
        sys.exit('no firmware found in %s' % args.driver)
    texts = {intel_hex(r) for r in found.values()}
    if len(texts) > 1:
        sys.exit('the driver files contain different firmware images, please report this')
    records = next(iter(found.values()))
    digest = image_hash(records)
    print('image sha256', digest, '(known)' if digest in KNOWN_IMAGES else '(unknown version, use with care)')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(texts.pop())
    print('written to', args.output)


if __name__ == '__main__':
    main()
