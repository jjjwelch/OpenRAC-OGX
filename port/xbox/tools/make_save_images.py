#!/usr/bin/env python3
"""Turn pictures into the save games' images, the icons the dashboards show beside each save.

    python3 port/xbox/tools/make_save_images.py FOLDER OUT.c [PREVIEW.png]

Reads save0.png to save4.png in FOLDER (your own pictures: they are not in the repository) and writes
the C file storage.c takes them from: for each slot the Xbox's own form of a SaveImage.xbx, an XPR0
resource with one 64 x 64 DXT1 texture after a 2048-byte header. A picture's clear parts stay clear
(DXT1's own on-or-off transparency; black where a dashboard draws none). A slot with no picture gets
none, and the dashboard shows the title's. Needs Pillow and numpy.
"""
import itertools
import struct
import sys
from pathlib import Path

import numpy as np
from PIL import Image, ImageOps

import dxt

SIZE = 64
HEADER = 2048
SLOTS = 5


def cut_block(px, solid):
    """A block with clear pixels: three colours and clear (the first end not above the second)."""
    if not solid.any():
        return 0, 0xFFFFFFFF
    p = px[solid].astype(np.float32)
    ends = np.unique(dxt._to565(p))
    best = (np.inf, 0, 0, None)
    for a, b in itertools.combinations_with_replacement(ends.tolist(), 2):
        c = dxt._from565(np.array([a, b], np.uint32))
        pal = np.stack([c[0], c[1], (c[0] + c[1]) / 2])
        d = ((p[:, None] - pal[None]) ** 2).sum(-1)
        err = d.min(1).sum()
        if err < best[0]:
            best = (err, a, b, d.argmin(1))
    idx = np.full(16, 3, np.uint32)
    idx[solid] = best[3]
    return best[1] | best[2] << 16, int((idx << (2 * np.arange(16, dtype=np.uint32))).sum(dtype=np.uint64))


def save_image(path):
    # The edge's colours as they are, not darkened by the clear pixels' own (whatever they hold).
    big = np.asarray(ImageOps.exif_transpose(Image.open(path)).convert("RGBA")).astype(np.float32)
    pre = np.dstack([big[..., :3] * big[..., 3:] / 255, big[..., 3]])
    small = np.dstack([np.asarray(ImageOps.fit(Image.fromarray(pre[..., k]), (SIZE, SIZE), Image.LANCZOS))
                       for k in range(4)])
    solid = small[..., 3] >= 128
    rgb = np.clip(small[..., :3] * 255 / np.maximum(small[..., 3:], 1), 0, 255)
    rgb[~solid] = 0
    blocks = dxt.colour_blocks(rgb.astype(np.uint8))
    for y in range(SIZE // 4):
        for x in range(SIZE // 4):
            s = solid[y * 4:y * 4 + 4, x * 4:x * 4 + 4].reshape(16)
            if not s.all():
                blocks[y * SIZE // 4 + x] = cut_block(rgb[y * 4:y * 4 + 4, x * 4:x * 4 + 4].reshape(16, 3), s)
    data = np.asarray(blocks).tobytes()
    assert len(data) == SIZE * SIZE // 2
    # D3DBaseTexture as in make_title_image.py, 64 x 64.
    fmt = 0xA | 2 << 4 | 0x0C << 8 | 1 << 16 | 6 << 20 | 6 << 24
    head = struct.pack("<4sII5II", b"XPR0", HEADER + len(data), HEADER, 0x00040001, 0, 0, fmt, 0, 0xFFFFFFFF)
    return head.ljust(HEADER, b"\xAD") + data


def source(folder):
    """The C file's text for the pictures in `folder`, those there are."""
    out = ["/* Made by port/xbox/tools/make_save_images.py; not in the repository. */"]
    names = []
    for slot in range(SLOTS):
        path = Path(folder) / f"save{slot}.png"
        if not path.exists():
            names.append("0")
            continue
        data = save_image(path)
        rows = [", ".join(map(str, data[i:i + 32])) for i in range(0, len(data), 32)]
        out.append(f"static const unsigned char image{slot}[{len(data)}] = {{\n" + ",\n".join(rows) + "};")
        names.append(f"image{slot}")
    out.append(f"const unsigned openrac_xbox_save_image_bytes = {HEADER + SIZE * SIZE // 2};")
    out.append(f"const unsigned char *const openrac_xbox_save_images[{SLOTS}] = {{{', '.join(names)}}};")
    return "\n".join(out) + "\n"


def preview(folder, out):
    """The images as the chip decodes them, on black and on grey."""
    sheet = np.zeros((SIZE * 2, SIZE * SLOTS, 3), np.uint8)
    sheet[SIZE:] = 96
    for slot in range(SLOTS):
        path = Path(folder) / f"save{slot}.png"
        if not path.exists():
            continue
        b = np.frombuffer(save_image(path)[HEADER:], "<u4").reshape(-1, 2)
        for n, (ends, bits) in enumerate(b.tolist()):
            a, c = ends & 0xFFFF, ends >> 16
            e = dxt._from565(np.array([a, c], np.uint32))
            four = a > c
            pal = [e[0], e[1], (2 * e[0] + e[1]) / 3 if four else (e[0] + e[1]) / 2, (e[0] + 2 * e[1]) / 3]
            for k in range(16):
                i = bits >> (2 * k) & 3
                if i == 3 and not four:
                    continue
                y, x = n // 16 * 4 + k // 4, n % 16 * 4 + k % 4 + slot * SIZE
                sheet[y, x] = sheet[y + SIZE, x] = np.rint(pal[i])
    Image.fromarray(sheet).resize((SIZE * SLOTS * 3, SIZE * 6), Image.NEAREST).save(out)


if __name__ == "__main__":
    if len(sys.argv) not in (3, 4):
        sys.exit(__doc__)
    text = source(sys.argv[1])
    if not Path(sys.argv[2]).exists() or Path(sys.argv[2]).read_text() != text:
        Path(sys.argv[2]).write_text(text)
    if len(sys.argv) == 4:
        preview(sys.argv[1], sys.argv[3])
