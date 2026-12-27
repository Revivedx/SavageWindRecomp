#!/usr/bin/env python3
"""Make runtime/data/game_files_<version>.bin: the size and CRC-32 of each game file of a clean dump, for the setup's
check of the game files (runtime/game_file_check.c). Only hashes: no file names (each path is a 64-bit FNV-1a hash)
and nothing of the files themselves.

    tools/game_file_hashes.py <exefs> <romfs> <dlc romfs> <version> [out]

Layout (little-endian): "SWGF", u32 format (1), char version[16], u32 count per section (exefs, romfs, aoc), then
each section's entries sorted by path hash: u64 FNV-1a 64 of the path relative to the section's folder ('/'
separators), u32 size, u32 CRC-32.

    tools/game_file_hashes.py names <romfs> <dlc romfs> <version> [out]

Makes runtime/data/game_names_<version>.bin: the names of the files inside the game's and the DLC's packs (packs inside
packs too) that aren't files of romfs/ themselves, as sorted u32 CRC-32s after "SWGN", u32 format (1), char version[16],
u32 count. A file in romfs/ that is in neither table has a name the game doesn't know: the setup leaves it out (#1847).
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


def yaz0(d):
    if d[:4] != b"Yaz0":
        return d
    n, out, i = struct.unpack(">I", d[4:8])[0], bytearray(), 16
    while len(out) < n:
        code, i = d[i], i + 1
        for bit in range(8):
            if len(out) >= n:
                break
            if code & (0x80 >> bit):
                out.append(d[i])
                i += 1
                continue
            back, count = ((d[i] & 15) << 8 | d[i + 1]) + 1, d[i] >> 4
            i += 2
            if count:
                count += 2
            else:
                count, i = d[i] + 0x12, i + 1
            for _ in range(count):
                out.append(out[-back])
    return bytes(out[:n])


def names_in(d, out):
    """The names of a pack's files (a SARC, compressed or not), and of the packs inside it."""
    d = yaz0(d)
    if d[:4] != b"SARC":
        return
    e = "<" if d[6:8] == b"\xff\xfe" else ">"
    data, count = struct.unpack(e + "I", d[12:16])[0], struct.unpack(e + "H", d[0x1A:0x1C])[0]
    text = 0x20 + 16 * count + 8
    for i in range(count):
        _, name, start, end = struct.unpack(e + "4I", d[0x20 + 16 * i:0x30 + 16 * i])
        at = text + (name & 0xFFFFFF) * 4
        out.add(d[at:d.index(b"\0", at)].decode("utf-8").lstrip("/"))
        inner = d[data + start:data + end]
        if inner[:4] == b"SARC" or (inner[:4] == b"Yaz0" and inner[17:21] == b"SARC"):
            names_in(inner, out)


def names(romfs, aoc, version, out):
    loose, inside = set(), set()
    for top in (romfs, aoc):
        for dirpath, _, files in os.walk(top, followlinks=True):
            for n in files:
                full = os.path.join(dirpath, n)
                if top == romfs:
                    loose.add(os.path.relpath(full, top).replace(os.sep, "/"))
                with open(full, "rb") as f:
                    head = f.read(21)
                    if head[:4] == b"SARC" or (head[:4] == b"Yaz0" and head[17:21] == b"SARC"):
                        names_in(head + f.read(), inside)
    sums = sorted({zlib.crc32(n.encode("utf-8")) for n in inside - loose})
    with open(out, "wb") as f:
        f.write(b"SWGN" + struct.pack("<I16sI", 1, version.encode(), len(sums)) + struct.pack(f"<{len(sums)}I", *sums))
    print(f"{out}: {len(sums)} names")


def main():
    if len(sys.argv) > 4 and sys.argv[1] == "names":
        romfs, aoc, version = sys.argv[2:5]
        return names(romfs, aoc, version, sys.argv[5] if len(sys.argv) > 5 else f"runtime/data/game_names_{version}.bin")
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
