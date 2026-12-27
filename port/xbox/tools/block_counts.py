#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 the OpenRAC contributors
"""How often each block of the Xbox build's code ran, for the compiler (rac1-pal.profdata).

`build_xbox.py --count` makes a build whose every block counts its runs. Play it in an emulator with
a debugger's port (xemu -s), then

    block_counts.py EXE OUT.proftext [--gdb gdb-multiarch] [--remote :1234]

reads the counters out of its memory and writes them as LLVM's text profile. Several such files make
the profile build_xbox.py uses:

    llvm-profdata merge -o port/xbox/rac1-pal.profdata A.proftext B.proftext ...

(any llvm-profdata not newer than RXDK's clang).
"""
import argparse
import hashlib
import struct
import subprocess
import tempfile

RECORD = 56  # LLVM's record of a function (InstrProfData.inc, 32-bit): name, hash, counters, ...


def sections(path):
    data = open(path, "rb").read()
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    count, optional = struct.unpack_from("<H", data, pe + 6)[0], struct.unpack_from("<H", data, pe + 20)[0]
    base = struct.unpack_from("<I", data, pe + 24 + 28)[0]
    found = {}
    for i in range(count):
        at = pe + 24 + optional + 40 * i
        name = data[at:at + 8].rstrip(b"\0").decode("latin1")
        size, va, raw, offset = struct.unpack_from("<4I", data, at + 8)
        found.setdefault(name, (base + va, size, data[offset:offset + min(size, raw)]))
    return found


def uleb(b, at):
    value = shift = 0
    while True:
        value |= (b[at] & 127) << shift
        at += 1
        if b[at - 1] < 128:
            return value, at
        shift += 7


def names(b):
    """Each unit's names, not compressed: two lengths, then the names with 0x01 between them."""
    at, found = 0, {}
    while at < len(b):
        if b[at] == 0:
            at += 1
            continue
        length, at = uleb(b, at)
        packed, at = uleb(b, at)
        if packed:
            raise SystemExit("compressed names: build with build_xbox.py --count")
        for name in b[at:at + length].split(b"\1"):
            found[struct.unpack("<Q", hashlib.md5(name).digest()[:8])[0]] = name.decode()
        at += length
    return found


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("exe")
    ap.add_argument("out")
    ap.add_argument("--gdb", default="gdb-multiarch")
    ap.add_argument("--remote", default=":1234")
    args = ap.parse_args()

    found = sections(args.exe)
    counters_at, counters_size, _ = found[".lprfc"]
    data_at, _, data = found[".lprfd"]
    known = names(found[".lprfn"][2])
    with tempfile.NamedTemporaryFile() as f:
        subprocess.run([args.gdb, "-batch", "-ex", "set pagination off", "-ex", f"target remote {args.remote}",
                        "-ex", f"dump binary memory {f.name} {counters_at:#x} {counters_at + counters_size:#x}",
                        "-ex", "detach"], check=True, capture_output=True)
        counters = open(f.name, "rb").read()

    functions, ran, seen = 0, 0, set()
    with open(args.out, "w") as out:
        out.write(":ir\n")
        for at in range(0, len(data) - RECORD + 1, 8):
            name, code, relative = struct.unpack_from("<QQi", data, at)
            count = struct.unpack_from("<I", data, at + 36)[0]
            where = data_at + at + relative - counters_at
            if name not in known or not count or where < 0 or where + 8 * count > len(counters):
                continue
            if (name, code) in seen:
                continue
            seen.add((name, code))
            values = struct.unpack_from(f"<{count}Q", counters, where)
            functions += 1
            ran += any(values)
            out.write(f"{known[name]}\n{code}\n{count}\n" + "".join(f"{v}\n" for v in values) + "\n")
    print(f"{functions} functions of {len(known)} names, {ran} ran")


if __name__ == "__main__":
    main()
