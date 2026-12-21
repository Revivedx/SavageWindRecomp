#!/usr/bin/env python3
"""Make runtime/data/game_files_<version>.bin: the size and CRC-32 of each game file of a clean dump, for the setup's
check of the game files (runtime/game_file_check.c). Only hashes: no file names (each path is a 64-bit FNV-1a hash)
and nothing of the files themselves.

    tools/game_file_hashes.py <exefs> <romfs> <dlc romfs> <version> [out]

Layout (little-endian): "SWGF", u32 format (1), char version[16], u32 count per section (exefs, romfs, aoc), then
each section's entries sorted by path hash: u64 FNV-1a 64 of the path relative to the section's folder ('/'
separators), u32 size, u32 CRC-32.
"""
import os
import struct
import sys
import zlib
from concurrent.futures import ThreadPoolExecutor

FNV_OFFSET, FNV_PRIME = 0xCBF29CE484222325, 0x100000001B3


def fnv1a64(s):
    h = FNV_OFFSET
    for b in s.encode("utf-8"):
        h = ((h ^ b) * FNV_PRIME) & 0xFFFFFFFFFFFFFFFF
    return h


def crc_file(path):
    crc = 0
    with open(path, "rb") as f:
        while True:
            b = f.read(8 << 20)
            if not b:
                return crc
            crc = zlib.crc32(b, crc)


def section(top):
    rels = []
    for dirpath, _, files in os.walk(top, followlinks=True):
        for n in files:
            full = os.path.join(dirpath, n)
            rels.append((os.path.relpath(full, top).replace(os.sep, "/"), full))
    with ThreadPoolExecutor(8) as pool:
        crcs = list(pool.map(lambda r: crc_file(r[1]), rels))
    out = []
    for (rel, full), crc in zip(rels, crcs):
        size = os.path.getsize(full)
        if size >= 1 << 32:
            sys.exit(f"{rel}: 4 GB or more")
        out.append((fnv1a64(rel), size, crc))
    out.sort()
    if len({h for h, _, _ in out}) != len(out):
        sys.exit(f"{top}: two paths with the same hash")
    return out


def main():
    if len(sys.argv) < 5:
        sys.exit(__doc__)
    exefs, romfs, aoc, version = sys.argv[1:5]
    out = sys.argv[5] if len(sys.argv) > 5 else f"runtime/data/game_files_{version}.bin"
    secs = [section(exefs), section(romfs), section(aoc)]
    blob = b"SWGF" + struct.pack("<I16s3I", 1, version.encode(), *(len(s) for s in secs))
    for s in secs:
        blob += b"".join(struct.pack("<QII", *e) for e in s)
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "wb") as f:
        f.write(blob)
    print(f"{out}: {len(secs[0])} exefs, {len(secs[1])} romfs, {len(secs[2])} aoc files, {len(blob)} bytes")


if __name__ == "__main__":
    main()
