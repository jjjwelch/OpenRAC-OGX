#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 the OpenRAC contributors
"""The help desk's spoken lines with the Xbox's button names, cut from her own recordings.

    helpdesk_voice.py <iso_data/rac1/lumps/global/help_audio> <out dir> [--wav DIR]

English only (clips 0-147 of the PAL disc). Each line in LINES has the stretches where she names a
PlayStation button; each is replaced by words or parts of words she says in other lines (PIECES),
given the pitch and the loudness of what they replace. Times are seconds, from an alignment of the
disc's own help texts with the clips (pocketsphinx), which also chose between the candidates for a piece. A clip keeps its size, and every byte before its first
change. The results are the game's data: keep them off GitHub.

Needs numpy, praat-parselmouth and vag_edit (cc -O3 -o vag_edit vag_edit.c -lm) beside this file.
"""
import argparse
import os
import subprocess
import tempfile

import numpy as np
import parselmouth as pm
from parselmouth.praat import call

RATE = 44100
HERE = os.path.dirname(os.path.abspath(__file__))

# Her sounds: clip, from, to; and how much longer than recorded they are said.
PIECES = {
    "bee": [(137, 2.625, 2.82, 1.2)],                             # "will BE eliminated"
    "why": [(29, 0.03, 0.30, 0.95)],                              # "WHY not"
    "ay": [(122, 3.62, 3.84, 1.0)],                               # "Morph-o-rAY"
    "the ex": [(114, 3.82, 4.22, 1.0)],                           # "THE X button"
    "back": [(28, 4.08, 4.39, 1.0)],                              # "sit BACK and"
    "black": [(59, 1.50, 1.83, 1.0)],                             # "BLACK market"
    "the black": [(68, 0.36, 0.45, 1.0), (59, 1.50, 1.83, 1.0)],
    # WHIle, rIGHT
    "the white": [(68, 0.36, 0.45, 1.0), (23, 4.07, 4.20, 1.0), (76, 0.80, 1.00, 1.0)],
    "the left": [(71, 0.33, 0.77, 1.0)],                          # "THE LEFT analog stick"
    "the right": [(76, 0.49, 0.99, 1.0)],                         # "THE RIGHT analog stick"
    "trigger": [(59, 3.04, 3.13, 1.0), (59, 5.16, 5.32, 1.0), (7, 2.605, 2.67, 1.8)],  # TRicks, bIG, lonGER
    "button.": [(78, 2.64, 3.07, 1.0)],                           # at a sentence's end
}
LEFT, RIGHT = ("the left", "trigger"), ("the right", "trigger")

# clip: (from, to, what is said there). A piece whose name ends in "." keeps its own pitch.
LINES = {}


def add(clip, start, end, *what):
    LINES.setdefault(clip, []).append((start, end, what))


# Circle, Triangle, Square ("the" goes with it: she says "thee X") and Cross.
for clip, a, b in ((0, 1.89, 2.27), (0, 3.65, 4.00), (26, 2.24, 2.60), (51, 9.77, 10.20), (78, 2.27, 2.64),
                   (85, 3.37, 3.77), (86, 8.08, 8.46), (122, 4.99, 5.40), (124, 3.93, 4.32), (125, 2.17, 2.57),
                   (129, 2.09, 2.50), (131, 1.81, 2.21), (142, 16.93, 17.29), (142, 25.58, 25.96),
                   (143, 7.03, 7.38), (143, 14.56, 14.91)):
    add(clip, a, b, "bee")
for clip, a, b in ((41, 4.73, 5.19), (79, 4.84, 5.29), (116, 2.61, 3.11), (119, 0.92, 1.42), (128, 2.44, 2.94)):
    add(clip, a, b, "why")
for clip, a, b in ((8, 4.54, 5.06), (9, 8.87, 9.36), (34, 4.41, 4.88), (66, 1.94, 2.42), (68, 0.36, 0.83),
                   (85, 0.33, 0.86), (89, 1.89, 2.38)):
    add(clip, a, b, "the ex")
for clip, a, b in ((20, 5.50, 5.76), (42, 2.05, 2.32), (68, 2.36, 2.66), (68, 4.72, 4.98), (81, 2.17, 2.44),
                   (85, 7.72, 8.01), (114, 2.12, 2.35), (114, 3.98, 4.22)):
    add(clip, a, b, "ay")
# Select, which is Back.
for clip, a, b in ((4, 4.13, 4.57), (6, 4.67, 5.07), (24, 4.24, 4.67), (67, 2.55, 2.99), (72, 0.50, 0.94)):
    add(clip, a, b, "back")


# R3, whose click she no longer mentions: "... or the R3 button" goes, the sentence of clip 67 closed.
add(72, 1.30, 3.29)
add(67, 2.99, 6.19, "button.")
add(21, 3.52, 3.70)  # a pause shortened, for the clip to end in time
# L1, R1, L2, R2, with their "the" (and "button", for the triggers).
for clip, a, b in ((0, 8.86, 9.90), (25, 8.84, 9.91), (64, 2.80, 3.91), (74, 3.27, 4.10), (121, 2.50, 3.71)):
    add(clip, a, b, *LEFT)
for clip, a, b in ((9, 6.16, 7.17), (21, 4.24, 5.00), (23, 5.82, 6.77), (61, 4.40, 5.44), (94, 4.31, 5.23),
                   (108, 4.76, 5.84), (109, 0.49, 1.46), (120, 4.64, 5.79), (133, 4.47, 5.57), (140, 4.91, 5.93)):
    add(clip, a, b, *RIGHT)
add(109, 3.33, 4.21, "the white")
add(109, 4.41, 4.95, "black")
add(110, 0.75, 1.72, "the black")
add(110, 2.16, 2.77, "the white")


class Voice:
    """One clip's samples and its pitch."""

    def __init__(self, folder, clip):
        with tempfile.NamedTemporaryFile(suffix=".raw") as f:
            subprocess.run([os.path.join(HERE, "vag_edit"), "decode", f"{folder}/{clip:03d}.bin", f.name], check=True)
            self.x = np.fromfile(f.name, "<i2").astype(float) / 32768
        pitch = pm.Sound(self.x, RATE).to_pitch_ac(0.005, 120, pitch_ceiling=420)
        self.t, self.f = pitch.xs(), pitch.selected_array["frequency"]

    def tune(self, a, b, points=24):
        """The pitch from a to b, the unvoiced parts bridged, as `points` values."""
        near = (self.t > a - 0.25) & (self.t < b + 0.25) & (self.f > 0)
        if near.sum() < 4:
            return None
        t, f = self.t[near], self.f[near]
        middle = np.median(f)
        keep = (f > middle * 0.62) & (f < middle * 1.6)  # octave slips out
        t, f = t[keep], f[keep]
        v = np.interp(np.linspace(a, b, points), t, f)
        return np.convolve(np.pad(v, 2, mode="edge"), np.ones(5) / 5, "valid")

    def level(self, a, b):
        """How loud its loudest 60 ms from a to b are."""
        return loudness(self.x[int(a * RATE):int(b * RATE)])


def loudness(x):
    n = int(0.06 * RATE)
    if len(x) < n:
        return float(np.sqrt(np.mean(x**2) + 1e-12))
    c = np.cumsum(np.concatenate(([0.0], x**2)))
    return float(np.sqrt(((c[n:] - c[:-n]) / n).max() + 1e-12))


def join(a, b, over=0.012):
    """a then b, crossed over `over` seconds."""
    n = min(int(over * RATE), len(a), len(b))
    if n == 0:
        return np.concatenate((a, b))
    up = np.sin(np.linspace(0, np.pi / 2, n))**2
    return np.concatenate((a[:-n], a[-n:] * (1 - up) + b[:n] * up, b[n:]))


def said(voices, name):
    """A piece as recorded, its parts evened out, each stretched as it says."""
    out = None
    for clip, a, b, slower in PIECES[name]:
        x = voices(clip).x[int(a * RATE):int(b * RATE)]
        if abs(slower - 1) > 0.02:
            x = resing(x, None, slower)
        if out is not None:
            x = x * min(3.0, loudness(out) / loudness(x)) * (0.8 if name == "trigger" else 1.0)
            out = join(out, x, 0.02)
        else:
            out = x
    return out


def resing(x, tune, slower=1.0):
    """x at the pitch of `tune` (spread over it), `slower` times as long (overlap-add: her voice)."""
    s = pm.Sound(np.pad(x, int(0.03 * RATE)), RATE)
    m = call(s, "To Manipulation", 0.005, 120, 420)
    if tune is not None:
        tier = call("Create PitchTier", "tune", 0, s.duration)
        for i, v in enumerate(tune):
            call(tier, "Add point", 0.03 + (s.duration - 0.06) * i / (len(tune) - 1), float(v))
        call([m, tier], "Replace pitch tier")
    length = call("Create DurationTier", "length", 0, s.duration)
    call(length, "Add point", s.duration / 2, slower)
    call([m, length], "Replace duration tier")
    y = call(m, "Get resynthesis (overlap-add)").values[0]
    edge = int(0.03 * slower * RATE)
    return y[edge:len(y) - edge]


def spoken(voices, clip, a, b, what):
    """`what` said as the clip has it from a to b."""
    here = voices(clip)
    x = None
    for name in what:
        p = said(voices, name)
        x = p if x is None else join(x, p, 0.01)
    tune = None if what[-1].endswith(".") else here.tune(a, b)
    if tune is not None:
        x = resing(x, tune)
    return np.clip(x * here.level(a, b) / loudness(x), -0.99, 0.99)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("folder")
    ap.add_argument("out")
    ap.add_argument("--wav")
    args = ap.parse_args()
    os.makedirs(args.out, exist_ok=True)
    kept = {}

    def voices(clip):
        if clip not in kept:
            kept[clip] = Voice(args.folder, clip)
        return kept[clip]

    for clip, edits in sorted(LINES.items()):
        x, out, at = voices(clip).x, np.zeros(0), 0.0
        for a, b, what in sorted(edits):
            part = x[int(at * RATE):int(a * RATE)]
            out = join(out, part, 0.008) if len(out) else part
            if what:
                out = join(out, spoken(voices, clip, a, b, what), 0.008)
            at = b
        out = join(out, x[int(at * RATE):], 0.008)
        # What is past the clip's size is its silent end; faded should there be any sound in it.
        lost = out[len(x):]
        if len(lost) and np.abs(lost).max() > 0.01:
            print(f"clip {clip}: {len(lost) / RATE:.2f} s cut from its end")
        out = out[:len(x)]
        first = int(sorted(edits)[0][0] * RATE) - int(0.01 * RATE)
        with tempfile.NamedTemporaryFile(suffix=".raw") as f:
            np.round(out * 32767).astype("<i2").tofile(f.name)
            subprocess.run([os.path.join(HERE, "vag_edit"), "encode", f"{args.folder}/{clip:03d}.bin", f.name,
                            str(first), f"{args.out}/{clip:03d}.bin"], check=True)
        if args.wav:
            os.makedirs(args.wav, exist_ok=True)
            pm.Sound(out, RATE).save(f"{args.wav}/{clip:03d}.wav", "WAV")
    print(len(LINES), "clips")


if __name__ == "__main__":
    main()
