#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 the OpenRAC contributors
"""The Xbox game thread's profile by function.

The Xbox build samples the game thread's instruction pointer about every millisecond and appends
the samples to T:\\openrac-profile.bin every 10 s of play (xbox/platform/sampler.c): chunks of
"PRF1", the frame, the count, then the addresses. This reads such a file and the build's symbols
(`llvm-nm -n --demangle` of the .exe the XBE was made from) and prints where the time went.

    profile_report.py openrac-profile.bin boot37.syms [--from FRAME] [--to FRAME] [--top N]
"""

import argparse
import bisect
import collections
import struct
import sys


def read_chunks(path):
    data = open(path, "rb").read()
    at = 0
    while at + 12 <= len(data):
        magic, frame, count = struct.unpack_from("<4sII", data, at)
        if magic != b"PRF1":
            raise SystemExit(f"{path}: no chunk at byte {at}")
        at += 12
        samples = struct.unpack_from(f"<{count}I", data, at)
        at += 4 * count
        yield frame, samples


def read_symbols(path):
    syms = []
    for line in open(path, errors="replace"):
        parts = line.split(None, 2)
        if len(parts) == 3 and parts[1] in "TtWw" and not parts[2].startswith(".L"):
            try:
                syms.append((int(parts[0], 16), parts[2].strip()))
            except ValueError:
                pass
    syms.sort()
    return syms


# What the sampler (from boot157 on) marks an address with when it is not where the thread was but who had
# called what it was in.
CALLED_KERNEL, CALLED_MEMORY = 0x40000000, 0x20000000


def name_of(a, syms, starts):
    if a >= 0x80000000:
        return "(the kernel: interrupts, the scheduler, DPCs)"
    i = bisect.bisect_right(starts, a & 0x1FFFFFFF) - 1
    name = syms[i][1] if i >= 0 else "?"
    if a & CALLED_KERNEL:
        return "(the kernel, from) " + name
    if a & CALLED_MEMORY:
        return "(copying or comparing, for) " + name
    return name


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("profile")
    ap.add_argument("symbols")
    ap.add_argument("--from", dest="first", type=int, default=0, help="first chunk frame to count")
    ap.add_argument("--to", dest="last", type=int, default=1 << 31, help="last chunk frame to count")
    ap.add_argument("--top", type=int, default=40)
    ap.add_argument("--width", type=int, default=110, help="characters of each name shown")
    args = ap.parse_args()

    syms = read_symbols(args.symbols)
    starts = [a for a, _ in syms]
    by_function = collections.Counter()
    total = 0
    frames = []
    for frame, samples in read_chunks(args.profile):
        if not args.first <= frame <= args.last:
            continue
        frames.append(frame)
        for a in samples:
            total += 1
            by_function[name_of(a, syms, starts)] += 1
    if total == 0:
        raise SystemExit("no samples in that range")
    print(f"{total} samples, chunks at frames {frames[0]}..{frames[-1]}")
    for name, n in by_function.most_common(args.top):
        print(f"{100.0 * n / total:6.2f}%  {n:7d}  {name[:args.width]}")


if __name__ == "__main__":
    sys.exit(main())
