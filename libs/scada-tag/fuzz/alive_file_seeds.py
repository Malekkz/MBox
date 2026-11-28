#!/usr/bin/env python3
"""Writes the seed corpus of alive_file_fuzz (contract 1.2, section 12;
decision D-150): valid files of the format, and files that each fail one
check. Run from the repository root:

    python3 libs/scada-tag/fuzz/alive_file_seeds.py
"""

import os
import struct
import zlib

OUT = os.path.join(os.path.dirname(__file__), "corpus", "alive_file_fuzz")
MAGIC = b"SCADAALV"
SYNCED, TRIPPED, THIS_BOOT = 1, 2, 4
BOOT = bytes([0x11] * 16)
OTHER = bytes([0x22] * 16)
TIME = 1_800_000_000_000_000_000


def entry(name, flags, time, boottime, boot):
    raw = name.encode()
    pad = (8 - len(raw) % 8) % 8
    return (struct.pack("<BB6xqq", len(raw), flags, time, boottime) + boot +
            raw + bytes(pad))


def alive(entries, boot=BOOT, flags=SYNCED, count=None, version=1,
          reserved=0, crc=True):
    body = (MAGIC + struct.pack("<II", version,
                                len(entries) if count is None else count) +
            boot + struct.pack("<qqII", TIME, 3_600_000_000_000, flags,
                               reserved) + b"".join(entries))
    return body + struct.pack("<I", zlib.crc32(body) if crc else 0)


SEEDS = {
    "empty": alive([]),
    "empty-no-boot": alive([], boot=bytes(16), flags=0),
    "three-entries": alive([
        entry("drv-1", SYNCED | THIS_BOOT, TIME - 1, 1000, bytes(16)),
        entry("io", SYNCED, TIME - 2, 7, OTHER),
        entry("web", TRIPPED | THIS_BOOT, TIME - 3, 997, bytes(16)),
    ]),
    "unknown-boot": alive([entry("io", 0, 5, 0, bytes(16))]),
    "long-name": alive([entry("p" * 31, SYNCED, 1, 1, OTHER)]),
    "bad-crc": alive([entry("io", SYNCED, 1, 1, OTHER)], crc=False),
    "bad-version": alive([], version=2),
    "count-too-large": alive([], count=1025),
    "reserved-header": alive([], reserved=1),
    "unknown-entry-flag": alive([entry("io", 8, 1, 1, OTHER)]),
    "out-of-order": alive([entry("web", 0, 1, 1, OTHER),
                           entry("io", 0, 1, 1, OTHER)]),
    "this-boot-without-boot": alive(
        [entry("io", THIS_BOOT, 1, 1, bytes(16))], boot=bytes(16)),
    "boot-spelled-out": alive([entry("io", SYNCED, 1, 1, BOOT)]),
    "negative-time": alive([entry("io", 0, -1, 1, OTHER)]),
    "truncated": alive([entry("io", SYNCED, 1, 1, OTHER)])[:60],
}

os.makedirs(OUT, exist_ok=True)
for name, data in SEEDS.items():
    with open(os.path.join(OUT, name), "wb") as seed:
        seed.write(data)
