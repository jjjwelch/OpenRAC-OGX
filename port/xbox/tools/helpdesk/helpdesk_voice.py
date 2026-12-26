#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 the OpenRAC contributors
"""The help desk's spoken lines with the Xbox's button names, cut from her own recordings.

    helpdesk_voice.py <iso_data/rac1/lumps/global/help_audio> <out dir> [--wav DIR] [--joins]

English only (clips 0-147 of the PAL disc). Each line in LINES has the stretches where she names a
PlayStation button; each is replaced by a phrase put together of words or parts of words she says in
other lines (PHRASES). Two parts are joined where they sound most alike near the times given, both
first brought to the pitch of what they replace, and crossed over in step with the voice. Times are
seconds, from an alignment of the disc's own help texts with the clips (pocketsphinx) and from the
clips' levels and formants. A clip keeps its size, and every byte before its first change. The
results are the game's data: keep them off GitHub.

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

# A phrase: parts (clip, from, to, how much longer than recorded). "|" is where "the" ends and the
# name begins, for the pitch (what SHAPES has gives a melody of its own). The letters are said slowly: B as the insect, a third of a second of
# vowel. A part with a fifth value begins exactly where it says,
# and with "both" the one before it ends so too.
THE = (122, 6.185, 6.262, 1.0)                                              # "keep THE Beam"
PHRASES = {
    "the B": [THE, "|", (122, 6.262, 6.365, 1.0), (122, 6.365, 6.402, 1.3),  # "BEam"
              (122, 7.778, 7.950, 1.6)],                                    # "enemY"
    "the Y": [(27, 2.365, 2.450, 1.0), "|", (27, 2.450, 2.560, 1.15),       # "under THE WIre"
              (27, 2.560, 2.638, 1.35), (12, 4.142, 4.345, 1.25)],          # "trY"
    "the X": [(81, 2.025, 2.170, 1.0), "|", (81, 2.170, 2.205, 1.0),        # "push THE X button"
              (81, 2.205, 2.310, 1.5), (81, 2.310, 2.370, 1.0), (81, 2.370, 2.445, 1.4)],
    "A": [(14, 3.915, 4.055, 2.3)],                                         # "rAce"
    "the back": [THE, "|", (122, 6.262, 6.320, 1.0), (28, 4.160, 4.400, 1.1)],     # "sit BACK"
    "the black": [THE, "|", (122, 6.262, 6.320, 1.0), (59, 1.555, 1.830, 1.1)],    # "BLACK market"
    "the white": [(27, 2.365, 2.450, 1.0), "|", (27, 2.450, 2.500, 1.0),
                  (23, 4.130, 4.250, 1.0), (76, 0.788, 0.980, 1.1)],        # "WHIle", "rIGHT"
    "the left trigger": [(71, 0.330, 0.725, 1.0), "|"],                     # "THE LEFT analog stick"
    "the right trigger": [(76, 0.535, 0.925, 1.0), "|"],                    # "THE RIGHT analog stick"
    "button.": [(78, 2.670, 3.000, 1.0)],                                   # at a sentence's end
}
# "TRIcks", "sIGnals", "lonGER", "hardER".
TRIGGER = [(34, 2.525, 2.720, 1.0, "both"), (142, 9.411, 9.500, 1.0, "both"), (7, 2.600, 2.660, 1.0, True), (68, 5.632, 5.790, 1.0)]
PHRASES["the left trigger"] += TRIGGER
PHRASES["the right trigger"] += TRIGGER

# The phrases whose words are not stressed where the ones they replace are: a melody instead of the
# old words'. Points (part, how far into it, height), 0 the clip's pitch on the old "the", 1 its
# highest on the old name, "end" its pitch as the old name ended; then where a word or a syllable begins,
# by its part, and how loud it is beside what came before; and the most the high note may be.
RIGHT_LEFT = [(1, 0.00, 0.62), (1, 0.75, 0.72), (2, 0.50, 0.70), (3, 0.40, 0.30), (4, 0.30, 0.12), (4, 1.00, "end")]
SHAPES = {
    "the left trigger": ([(0, 0.00, 0.0), (0, 0.30, 0.0), (0, 0.62, 0.95), (0, 0.80, 0.90)] + RIGHT_LEFT,
                         {1: 0.95, 3: 0.60}, 250),
    "the right trigger": ([(0, 0.00, 0.0), (0, 0.32, 0.0), (0, 0.66, 0.95), (0, 0.88, 0.88)] + RIGHT_LEFT,
                          {1: 0.95, 3: 0.60}, 250),
    "the black": ([(0, 0.0, 0.0), (0, 1.0, 0.05), (1, 1.0, 0.45), (2, 0.15, 0.60), (2, 0.50, 1.0), (2, 0.80, 0.80),
                   (2, 1.0, 0.65)], {1: 1.3}, 240),
    "the white": ([(0, 0.0, 0.0), (0, 1.0, 0.10), (1, 1.0, 0.35), (2, 0.60, 0.80), (3, 0.25, 1.0), (3, 0.60, 0.72),
                   (3, 1.0, 0.60)], {1: 1.3}, 255),
}

# clip: (from, where "the" ends, to, the phrase; None for nothing).
LINES = {}


def add(clip, start, name, end, what):
    LINES.setdefault(clip, []).append((start, name, end, what))


# Circle, Triangle, Square: "the" goes with them.
for clip, a, n, b in ((0, 1.79, 1.89, 2.27), (0, 3.59, 3.65, 4.00), (26, 2.17, 2.24, 2.60), (51, 9.68, 9.77, 10.20),
                      (78, 2.19, 2.27, 2.64), (85, 3.28, 3.37, 3.77), (86, 7.98, 8.08, 8.46), (122, 4.91, 4.99, 5.40),
                      (124, 3.81, 3.93, 4.32), (125, 2.06, 2.17, 2.57), (129, 1.99, 2.09, 2.50), (131, 1.71, 1.81, 2.21),
                      (142, 16.84, 16.93, 17.29), (142, 25.52, 25.58, 25.96), (143, 6.92, 7.03, 7.38), (143, 14.49, 14.56, 14.91)):
    add(clip, a, n, b, "the B")
for clip, a, n, b in ((41, 4.65, 4.73, 5.19), (79, 4.77, 4.84, 5.29), (116, 2.53, 2.61, 3.11), (119, 0.85, 0.92, 1.42),
                      (128, 2.33, 2.44, 2.94)):
    add(clip, a, n, b, "the Y")
for clip, a, n, b in ((8, 4.54, 4.62, 5.06), (9, 8.87, 8.97, 9.36), (34, 4.41, 4.51, 4.88), (66, 1.94, 2.04, 2.42),
                      (68, 0.36, 0.45, 0.83), (85, 0.33, 0.45, 0.86), (89, 1.89, 1.96, 2.38)):
    add(clip, a, n, b, "the X")
# Cross: her "the" stays, she says it as "thee" already.
for clip, a, b in ((20, 5.50, 5.76), (42, 2.05, 2.32), (68, 2.36, 2.66), (68, 4.72, 4.98), (81, 2.17, 2.44),
                   (85, 7.72, 8.01), (114, 2.12, 2.35), (114, 3.98, 4.22)):
    add(clip, a, a, b, "A")
# Select, which is Back.
for clip, a, n, b in ((4, 4.03, 4.13, 4.57), (6, 4.57, 4.67, 5.07), (24, 4.14, 4.24, 4.67), (67, 2.47, 2.55, 2.99),
                      (72, 0.37, 0.50, 0.94)):
    add(clip, a, n, b, "the back")
# R3, whose click she no longer mentions: "... or the R3 button" goes, the sentence of clip 67 closed.
add(72, 1.30, 1.30, 3.29, None)
add(67, 2.99, 2.99, 6.19, "button.")
# L1, R1, L2, R2, with their "the" (and "button", for the triggers).
for clip, a, b in ((0, 8.86, 9.90), (25, 8.84, 9.91), (64, 2.80, 3.91), (74, 3.30, 4.39), (121, 2.50, 3.71)):
    add(clip, a, a + 0.55 * (b - a), b, "the left trigger")
for clip, a, b in ((9, 6.16, 7.17), (21, 4.24, 5.00), (23, 5.82, 6.77), (61, 4.40, 5.44), (94, 4.31, 5.23),
                   (108, 4.76, 5.84), (109, 0.49, 1.46), (120, 4.64, 5.79), (133, 4.47, 5.57), (140, 4.91, 5.93)):
    add(clip, a, a + 0.55 * (b - a), b, "the right trigger")
add(109, 3.33, 3.52, 4.21, "the white")
add(109, 4.38, 4.44, 4.95, "the black")
add(110, 0.75, 1.05, 1.72, "the black")
add(110, 2.16, 2.34, 2.77, "the white")

SPARE = 0.045   # Seconds of its own sound a part has past each end, for the crossings.
LOOK = 0.022    # How far from the time given a join may go.
STEP = 0.002


def db(x):
    return 20 * np.log10(np.sqrt(np.mean(x**2)) + 1e-6) if len(x) else -120.0


def loudness(x):
    """The level of the loudest 60 ms."""
    n = int(0.06 * RATE)
    if len(x) < n:
        return float(np.sqrt(np.mean(x**2) + 1e-12))
    c = np.cumsum(np.concatenate(([0.0], x**2)))
    return float(np.sqrt(((c[n:] - c[:-n]) / n).max() + 1e-12))


def mel_bank(size, bands=26, low=100, high=9000):
    mel = lambda f: 2595 * np.log10(1 + f / 700)
    edges = 700 * (10**(np.linspace(mel(low), mel(high), bands + 2) / 2595) - 1)
    f = np.fft.rfftfreq(size, 1 / RATE)
    return np.array([np.clip(np.minimum((f - a) / (b - a), (c - f) / (c - b)), 0, None)
                     for a, b, c in zip(edges, edges[1:], edges[2:])])


WINDOW = 882
BANK = mel_bank(WINDOW)
COSINES = np.cos(np.pi / 26 * np.outer(np.arange(1, 13), np.arange(26) + 0.5)) * np.sqrt(2 / 26)


def colour(x, t):
    """What the sound at t is like, its level apart: 12 cepstral coefficients."""
    k = int(t * RATE)
    w = np.zeros(WINDOW)
    have = x[max(0, k - WINDOW // 2):max(0, k + WINDOW // 2)]
    w[:len(have)] = have
    p = np.abs(np.fft.rfft(w * np.hanning(WINDOW)))**2
    return COSINES @ (10 * np.log10(BANK @ p + 1e-7))


class Voice:
    """One clip's samples and its pitch."""

    def __init__(self, folder, clip):
        with tempfile.NamedTemporaryFile(suffix=".raw") as f:
            subprocess.run([os.path.join(HERE, "vag_edit"), "decode", f"{folder}/{clip:03d}.bin", f.name], check=True)
            self.x = np.fromfile(f.name, "<i2").astype(float) / 32768
        pitch = pm.Sound(self.x, RATE).to_pitch_ac(0.005, 120, pitch_ceiling=420)
        self.t, self.f = pitch.xs(), pitch.selected_array["frequency"]

    def part(self, a, b):
        i, j = int(round(a * RATE)), int(round(b * RATE))
        out = np.zeros(j - i)
        have = self.x[max(0, i):max(0, j)]
        out[max(0, -i):max(0, -i) + len(have)] = have
        return out

    def level(self, t, wide=0.012):
        return db(self.part(t - wide / 2, t + wide / 2))

    def quietest(self, a, b):
        t = np.arange(a, b, 0.002)
        return float(t[np.argmin([self.level(v) for v in t])])

    def tune(self, a, b):
        """The pitch from a to b as (times, values), the unvoiced parts bridged and slips left out."""
        near = (self.t > a - 0.25) & (self.t < b + 0.25) & (self.f > 0)
        if near.sum() < 4:
            return None
        t, f = self.t[near], self.f[near]
        middle = np.median(f)
        keep = (f > middle * 0.62) & (f < middle * 1.6)
        at = np.arange(a - 0.1, b + 0.1, 0.005)
        v = np.interp(at, t[keep], f[keep])
        n = 9
        return at, np.convolve(np.pad(v, n // 2, mode="edge"), np.hanning(n + 2)[1:-1] / np.hanning(n + 2).sum(), "valid")

    def heights(self, a, name, b, top):
        """Her pitch on "the" from a, at its highest on the name, and as the name ends."""
        def of(p, q, part, least, most):
            f = self.f[(self.t >= p) & (self.t <= q) & (self.f > 0)]
            f = f[(f > least) & (f < most)]
            return float(np.percentile(f, part)) if len(f) > 3 else None
        low = of(a, max(name, a + 0.12), 50, 130, 190) or 160.0
        final = of(b - 0.12, b, 50, 120, 180) or low * 0.93
        high = of(a + 0.12, b, 95, 150, 330) or low * 1.4
        return low, max(low * 1.25, min(high * 0.95, top)), final

    def tones(self):
        """The colour of her voice in the clip as a whole: 26 bands, dB, its level apart."""
        if not hasattr(self, "kept_tones"):
            frames = [self.x[i:i + WINDOW] for i in range(0, len(self.x) - WINDOW, WINDOW // 2)]
            p = [BANK @ np.abs(np.fft.rfft(w * np.hanning(WINDOW)))**2 for w in frames if db(w) > -24]
            m = 10 * np.log10(np.mean(p, 0) + 1e-9)
            self.kept_tones = m - m.mean()
        return self.kept_tones

    def like(self, other):
        """This clip with most of the difference in colour to `other` taken out: she was not as
        near the microphone, or as bright, in every one."""
        made = self.__dict__.setdefault("kept_like", {})
        if id(other) not in made:
            d = other.tones() - self.tones()
            d = np.convolve(np.pad(d, 2, mode="edge"), np.array([1, 2, 3, 2, 1]) / 9, "valid")
            d = np.clip(0.75 * d, -6, 6)
            mel = 2595 * np.log10(1 + np.fft.rfftfreq(len(self.x), 1 / RATE) / 700)
            low, high = (2595 * np.log10(1 + f / 700) for f in (100, 9000))
            gain = 10**(np.interp(mel, np.linspace(low, high, 28)[1:-1], d) / 20)
            v = object.__new__(Voice)
            v.t, v.f = self.t, self.f
            v.x = np.fft.irfft(np.fft.rfft(self.x) * gain, len(self.x))
            made[id(other)] = v
        return made[id(other)]

    def voiced(self, a, b):
        near = (self.t >= a) & (self.t <= b)
        return near.any() and (self.f[near] > 0).mean() > 0.7


def meet(one, end, two, start, fixed=False):
    """Where to leave `one` near `end` and enter `two` near `start`: the times at which they sound
    most alike, now and 10 ms on, and how unlike they still are."""
    ends = np.arange(end - LOOK, end + LOOK + 1e-6, STEP * 2)
    starts = np.array([start]) if fixed else np.arange(start - LOOK, start + LOOK + 1e-6, STEP * 2)
    a = np.array([np.concatenate((colour(one.x, t), colour(one.x, t + 0.01))) for t in ends])
    b = np.array([np.concatenate((colour(two.x, t), colour(two.x, t + 0.01))) for t in starts])
    cost = np.sqrt(((a[:, None] - b[None])**2).mean(2))
    far = np.abs(ends - end)[:, None] + np.abs(starts - start)[None]
    # Sound against silence is no join, however alike their colours; two sounds are made as loud.
    la, lb = np.array([one.level(t) for t in ends]), np.array([two.level(t) for t in starts])
    apart = np.abs(la[:, None] - lb[None])
    cost = cost + 60 * far + np.where(np.minimum(la[:, None], lb[None]) > -28, 0.05, 0.15) * apart
    i, j = np.unravel_index(np.argmin(cost), cost.shape)
    return float(ends[i]), float(starts[j]), float(cost[i, j])


def sung(voice, a, b, slower, pitch):
    """voice from a to b with SPARE to each side, `slower` times as long, at `pitch` (its value at a
    fraction 0..1 of the part, and past both ends). By overlap-add: it stays her voice. Returns it
    and how many samples of it come before a."""
    pad = 0.03
    x = np.pad(voice.part(a - SPARE, b + SPARE), int(pad * RATE))
    s = pm.Sound(x, RATE)
    lead, long = pad + SPARE, b - a
    m = call(s, "To Manipulation", 0.005, 120, 420)
    if pitch is not None:
        tier = call("Create PitchTier", "tune", 0, s.duration)
        for t in np.arange(0.0, s.duration, 0.005):
            call(tier, "Add point", t, float(pitch((t - lead) / long)))
        call([m, tier], "Replace pitch tier")
    if abs(slower - 1) > 0.01:
        length = call("Create DurationTier", "length", 0, s.duration)
        # Eased in and out over 12 ms.
        ease = min(0.012, long / 4)
        for t, v in ((lead, 1), (lead + ease, slower), (lead + long - ease, slower), (lead + long, 1)):
            call(length, "Add point", t, v)
        call([m, length], "Replace duration tier")
    y = call(m, "Get resynthesis (overlap-add)").values[0]
    cut = int(pad * RATE)
    return y[cut:len(y) - cut], int(SPARE * RATE)


def cross(one, end, two, start, seconds, in_step):
    """`one` up to sample `end`, then `two` from `start`, crossed over `seconds` around the two.
    in_step: `two` moved by up to half a period of her voice for the waves to lie on each other."""
    half = int(seconds * RATE / 2)
    half = min(half, end, len(one) - end, start, len(two) - start)
    if in_step and half > 200:
        a = one[end - half:end + half]
        best, move = -2.0, 0
        for d in range(-150, 151, 3):
            b = two[max(0, start + d - half):start + d + half]
            if start + d - half < 0 or len(b) < len(a):
                continue
            c = float(a @ b) / (np.sqrt(float(a @ a) * float(b @ b)) + 1e-9)
            if c > best:
                best, move = c, d
        start += move
    if half < 8:
        return np.concatenate((one[:end], two[start:])), end - start
    up = np.sin(np.linspace(0, np.pi / 2, 2 * half))**2
    mixed = one[end - half:end + half] * (1 - up) + two[start - half:start + half] * up
    return np.concatenate((one[:end - half], mixed, two[start + half:])), end - start


def spoken(voices, clip, a, name, b, what, report):
    """The phrase as the clip would have it from a to b: its samples with SPARE before and after, the
    first and last sample of it proper."""
    here = voices(clip)
    parts, bar, before = [], None, 0
    for p in PHRASES[what]:
        if p == "|":
            bar = len(parts)
        else:
            parts.append(list(p))
    # Where the parts meet; those that follow on in one recording just do.
    follow = []
    for p, q in zip(parts, parts[1:]):
        on = p[0] == q[0] and abs(p[2] - q[1]) < 1e-6
        if len(q) > 4 and q[4] == "both":
            pass
        elif not on:
            p[2], q[1], cost = meet(voices(p[0]), p[2], voices(q[0]), q[1], len(q) > 4)
            report.append((clip, what, f"{p[0]}@{p[2]:.3f}-{q[0]}@{q[1]:.3f}", cost))
        follow.append(on)
    lengths = [(q[2] - q[1]) * q[3] for q in parts]
    whole = sum(lengths)
    head = sum(lengths[:bar]) if bar else 0.0
    tune = None if what.endswith(".") else here.tune(a, b)

    shape, words, top = SHAPES.get(what, (None, {}, 0))
    if shape:
        low, high, final = here.heights(a, name, b, top)
        value = lambda h: final if h == "end" else low + (high - low) * h
        tune = np.array([(sum(lengths[:i]) + u * lengths[i], value(h)) for i, u, h in shape]).T

    def original(t):
        """The clip's time that second t of the phrase stands for."""
        if head and t < head:
            return a + (name - a) * t / head
        return name + (b - name) * (t - head) / max(1e-6, whole - head)

    out, first, end, gain = None, 0, 0, 1.0
    for i, (n, p0, p1, slower) in enumerate(p[:4] for p in parts):
        t0 = sum(lengths[:i])
        pitch = None
        if tune is not None:
            at = (lambda t: t) if shape else original
            pitch = lambda u, t0=t0, l=lengths[i], at=at: np.interp(at(t0 + u * l), *tune)
        x, lead = sung(voices(n).like(here) if shape else voices(n), p0, p1, slower, pitch)
        stop = len(x) - int(SPARE * RATE)
        if out is None:
            out, first, end = x, lead, stop
            continue
        both = voices(parts[i - 1][0]).voiced(parts[i - 1][2] - 0.012, parts[i - 1][2]) and \
            voices(n).voiced(p0, p0 + 0.012)
        if i in words:
            # After shut lips or tongue: by the words' own loudness, not the silence's.
            gain = words[i] * loudness(out[first:end]) / loudness(x[lead:stop])
        elif not follow[i - 1]:
            # As loud where it comes in as what it follows is there.
            w = int(0.012 * RATE)
            step = db(out[end - w:end + w]) - db(x[lead - w:lead + w])
            gain = 10**(np.clip(step, -9, 9) / 20)
        else:
            gain = db_ratio(out[end - 300:end + 300], x[lead - 300:lead + 300])
        x = x * gain
        out, shift = cross(out, end, x, lead, 0.034 if both else 0.010, both)
        end = stop + shift
    return out * min(4.0, loudness(here.part(a, b)) / loudness(out[first:end])), first, end


def db_ratio(a, b):
    """The gain that brings b to a's level, for a part that goes on in its own recording."""
    return float(np.clip(np.sqrt((np.mean(a**2) + 1e-9) / (np.mean(b**2) + 1e-9)), 0.7, 1.4))


def shorten(x, over):
    """x with `over` samples less, out of its longest pauses."""
    n = int(0.02 * RATE)
    quiet = np.array([db(x[i:i + n]) < -36 for i in range(0, len(x) - n, n)])
    runs, i = [], 0
    while i < len(quiet):
        if quiet[i]:
            j = i
            while j < len(quiet) and quiet[j]:
                j += 1
            if i > 0 and j < len(quiet):
                runs.append([(j - i) * n, i * n])
            i = j
        i += 1
    cuts = []
    for size, at in sorted(runs, reverse=True):
        take = min(over, size - int(0.08 * RATE))
        if take > 0:
            cuts.append((at + (size - take) // 2, take))
            over -= take
        if over <= 0:
            break
    for at, take in sorted(cuts, reverse=True):
        x = cross(x[:at + 400], at, x[at + take - 400:], 400, 0.012, False)[0]
    return x


def rebuild(voices, clip, report):
    """The clip with its new phrases, as long as it was."""
    here = voices(clip)
    x = here.x
    out, end = x, None  # `out` holds the clip up to sample `end`, and past it
    shift = 0           # what a time of the clip is off by in `out`
    for a, name, b, what in sorted(LINES[clip]):
        if what is None:
            i, j = int(a * RATE), int(b * RATE)
            out = cross(out[:i + shift + 900], i + shift, x[j - 900:], 900, 0.012, False)[0]
            shift += i - j
            continue
        # From the quietest moment near a to the one near b: the breath of "th", the lips shut for
        # the "b" of "button".
        a = here.quietest(a - 0.035, a + 0.03)
        b = here.quietest(b - 0.02, b + 0.075)
        name = max(name, a)
        new, first, last = spoken(voices, clip, a, name, b, what, report)
        i, j, spare = int(a * RATE), int(b * RATE), int(SPARE * RATE)
        out, moved = cross(out[:i + shift + spare], i + shift, new, first, 0.014, False)
        at = last + moved
        out, moved = cross(out[:at + spare], at, x[j - spare:], spare, 0.016, False)
        shift = at - j
    if len(out) > len(x):
        n = int(0.02 * RATE)
        loud = [i for i in range(0, len(out) - n, n) if db(out[i:i + n]) > -45]
        over = min(len(out), loud[-1] + 3 * n) - len(x)
        if over > 0:
            out = shorten(out, over)
        if len(out) > len(x) and db(out[len(x):]) > -40:
            print(f"clip {clip}: {(len(out) - len(x)) / RATE:.2f} s cut from its end")
        out = out[:len(x)]
    return np.clip(out, -0.99, 0.99)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("folder")
    ap.add_argument("out")
    ap.add_argument("--wav")
    ap.add_argument("--joins", action="store_true", help="say where parts were joined and how unlike they are")
    args = ap.parse_args()
    os.makedirs(args.out, exist_ok=True)
    kept, report = {}, []

    def voices(clip):
        if clip not in kept:
            kept[clip] = Voice(args.folder, clip)
        return kept[clip]

    for clip in sorted(LINES):
        x, out = voices(clip).x, rebuild(voices, clip, report)
        n = min(len(x), len(out))
        first = max(0, int(np.argmax(np.abs(out[:n] - x[:n]) > 1e-6)) - 1)
        with tempfile.NamedTemporaryFile(suffix=".raw") as f:
            np.round(out * 32767).astype("<i2").tofile(f.name)
            subprocess.run([os.path.join(HERE, "vag_edit"), "encode", f"{args.folder}/{clip:03d}.bin", f.name,
                            str(first), f"{args.out}/{clip:03d}.bin"], check=True)
        if args.wav:
            os.makedirs(args.wav, exist_ok=True)
            pm.Sound(out, RATE).save(f"{args.wav}/{clip:03d}.wav", "WAV")
    if args.joins:
        for name in PHRASES:
            parts = [p for p in PHRASES[name] if p != "|"]
            print("%-18s %.2f s" % (name, sum((p[2] - p[1]) * p[3] for p in parts)))
        for join in sorted({r[1:] for r in report}, key=lambda r: -r[2]):
            print("%-18s %s  %.1f" % join)
    print(len(LINES), "clips")


if __name__ == "__main__":
    main()
