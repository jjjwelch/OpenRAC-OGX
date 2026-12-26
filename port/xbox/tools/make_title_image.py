#!/usr/bin/env python3
"""Turn a picture into the XBE's title image, the icon the dashboards show.

    python3 port/xbox/tools/make_title_image.py PICTURE OUT.xbx

The Xbox's own form: an XPR0 resource, one 128 x 128 DXT1 texture after a 2048-byte header.
build_xbox.py runs this on build/xbox/icon/title.png when there is one (your own picture: it is not
in the repository) and gives the result to the XBE as its $$XTIMAGE section. Needs Pillow and numpy.
"""
import struct
import sys
from pathlib import Path

import numpy as np
from PIL import Image, ImageOps

import dxt

SIZE = 128
HEADER = 2048


def title_image(path):
    im = ImageOps.exif_transpose(Image.open(path)).convert("RGB")
    im = ImageOps.fit(im, (SIZE, SIZE), Image.LANCZOS)  # the middle square of an oblong picture
    blocks = np.asarray(dxt.colour_blocks(np.asarray(im))).tobytes()
    assert len(blocks) == SIZE * SIZE // 2
    # D3DBaseTexture: Common (a texture, one reference), Data, Lock, Format (2D, border from the
    # texture's colour, DXT1, one level, 128 x 128), Size; then the end mark.
    fmt = 0xA | 2 << 4 | 0x0C << 8 | 1 << 16 | 7 << 20 | 7 << 24
    head = struct.pack("<4sII5II", b"XPR0", HEADER + len(blocks), HEADER, 0x00040001, 0, 0, fmt, 0, 0xFFFFFFFF)
    return head.ljust(HEADER, b"\xAD") + blocks


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    Path(sys.argv[2]).write_bytes(title_image(sys.argv[1]))
