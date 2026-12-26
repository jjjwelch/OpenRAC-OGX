#!/usr/bin/env python3
"""Make the Xbox's shine.bin: what the game draws over its objects' metal and glass, a second time.

    python3 port/xbox/tools/make_shine.py DISC.iso OUT/shine.bin [--level N ...] [--jobs N]

A moby's model has "metal" packets beside its own: the parts that shine (the Gadgetron vendor's ball,
Clank, the ships, the weapons' steel), drawn again over themselves with the level's chrome or glass
picture, the coordinates taken from each vertex's normal as the camera sees it (a sphere map;
moby_class.metal_packet, port/viewer/shaders/mesh.vert). The level files (make_levels.py) leave them
out; this one file has them for every level, and goes beside them: D:\\data\\xbox\\shine.bin. Needs numpy.

The file, little-endian: "OXSH", version 1, the number of levels; per level its number, its block's
offset and bytes. A block: the counts of classes, parts, vertices and indices; the two pictures'
offsets in it (0 for none), chrome 128 x 128 and glass 64 x 64, A8R8G8B8 in the chip's own order; the offsets of
the four tables. A class: its number, first part, parts. A part: 1 for glass, its first vertex and vertices, first
index and indices, its joints' count, then the joints' numbers (57 bytes, 3 to pad). A vertex: its place (three
floats), its normal as the level files have it, its joints as places in the part's list and their
weights (three used of four bytes each). Indices are 16 bits, from the part's first vertex.
"""
import argparse
import concurrent.futures as cf
import struct
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "extractor"))

JOINTS = 57


def picture(texture, size):
    """A texture as A8R8G8B8 texels in the chip's swizzled order (x and y bits by turns, x first)."""
    pal = np.frombuffer(texture.palette, np.uint8).reshape(256, 4).astype(np.uint32)
    # The console's CLUTs keep their second and third groups of eight the other way round.
    n = np.arange(256)
    pal = pal[(n & ~0x18) | ((n & 8) << 1) | ((n & 16) >> 1)]
    a = np.minimum(pal[:, 3] * 255 // 128, 255)
    argb = (a << 24) | (pal[:, 0] << 16) | (pal[:, 1] << 8) | pal[:, 2]
    px = argb[np.frombuffer(texture.pixels, np.uint8).reshape(size, size)]
    y, x = np.mgrid[0:size, 0:size]
    at = np.zeros_like(x)
    for b in range(size.bit_length() - 1):
        at |= ((x >> b & 1) << (2 * b)) | ((y >> b & 1) << (2 * b + 1))
    out = np.empty(size * size, "<u4")
    out[at.reshape(-1)] = px.reshape(-1)
    return out.tobytes()


def parts_of(metal, normal_of):
    """The mesh's triangles in parts: one map, at most JOINTS joints, 65535 vertices."""
    from moby_class import METAL_GLASS

    out = []
    for key, faces in metal.faces.items():
        verts, joints, index, order, tris = {}, {}, [], [], []

        def flush():
            if index:
                out.append((1 if key == METAL_GLASS else 0, list(order), dict(joints), list(index)))
            verts.clear(), joints.clear(), index.clear(), order.clear()

        for tri in faces:
            need = {j for v in tri for j, _ in skin_of(metal, v)}
            if len(need | joints.keys()) > JOINTS or len(order) + 3 > 65535:
                flush()
            for j in sorted(need):
                joints.setdefault(j, len(joints))
            for v in tri:
                if v not in verts:
                    verts[v] = len(order)
                    order.append(v)
                index.append(verts[v])
        flush()
    result = []
    for glass, order, joints, index in out:
        data = bytearray()
        for v in order:
            n = np.clip(np.rint((np.array(normal_of(metal.normals[v]), np.float32) + 1) * 127.5), 0, 255).astype(int)
            pairs = sorted(skin_of(metal, v), key=lambda p: -p[1])[:3]
            w = [min(255, round(p[1] * 255 / 256)) for p in pairs]
            w[0] += 255 - sum(w)
            place = [joints[p[0]] for p in pairs]
            data += struct.pack("<3fI4B4B", *metal.positions[v], 0xFF << 24 | n[0] << 16 | n[1] << 8 | n[2],
                                *(place + [0] * (4 - len(place))), *(w + [0] * (4 - len(w))))
        result.append((glass, bytes(data), sorted(joints, key=joints.get), np.array(index, "<u2").tobytes()))
    return result


def skin_of(metal, v):
    """A vertex's (joint, weight in 256ths) pairs; joint 0 alone for a class with no skeleton."""
    return metal.skins[v] if metal.skins else ((0, 256),)


def block(level, normal_of, classes):
    tables = [bytearray(), bytearray(), bytearray(), bytearray()]
    counts = [0, 0, 0, 0]
    for class_id, moby in sorted(classes.items()):
        if moby is None or moby.metal is None:
            continue
        parts = parts_of(moby.metal, normal_of)
        tables[0] += struct.pack("<iII", class_id, counts[1], len(parts))
        counts[0] += 1
        for glass, verts, joints, index in parts:
            tables[1] += struct.pack("<6I", glass, counts[2], len(verts) // 24, counts[3], len(index) // 2, len(joints))
            tables[1] += bytes(joints).ljust(60, b"\0")
            tables[2] += verts
            tables[3] += index
            counts[1] += 1
            counts[2] += len(verts) // 24
            counts[3] += len(index) // 2
    head = 16 + 8 + 16
    data, maps = bytearray(), []
    for key, size in ((("metal", -2), 128), (("metal", -3), 64)):
        t = level.textures.get(key)
        maps.append(head + len(data) if t is not None else 0)
        if t is not None:
            data += picture(t, size)
    offsets = []
    for t in tables:
        data += bytes(-(head + len(data)) % 16)
        offsets.append(head + len(data))
        data += t
    return struct.pack("<4I2I4I", *counts, *maps, *offsets) + bytes(data), counts


def one(args):
    iso, number = args
    from disc import Disc
    from extract import add_spaceships, normals
    from level import load_flight, load_level, load_title
    from moby_class import moby_classes

    with Disc(Path(iso)) as disc:
        survey = disc.survey()
        if number == 98:
            level = load_flight(disc, survey)
        elif number == 99:
            level = load_title(disc, survey)
        else:
            level = load_level(disc, survey["levels"][number])
            level.extra_moby_classes = add_spaceships(disc, survey, level)
        table = normals(disc)
        classes = {**getattr(level, "extra_moby_classes", {}), **moby_classes(level)}
        # As the exports turn a model's normals (levelwrite.glb): already directions, or numbers in the
        # executable's table of angles.
        def normal_of(n):
            return n if len(n) == 3 else table[n]
        return number, *block(level, normal_of, classes)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("iso")
    ap.add_argument("out", type=Path)
    ap.add_argument("--level", type=int, action="append")
    ap.add_argument("--jobs", type=int, default=2)
    args = ap.parse_args()
    levels = args.level or [*range(19), 98, 99]
    with cf.ProcessPoolExecutor(args.jobs) as pool:
        made = list(pool.map(one, [(args.iso, n) for n in levels]))
    at = (12 + 12 * len(made) + 2047) & ~2047
    head, body = bytearray(struct.pack("<4sII", b"OXSH", 1, len(made))), bytearray()
    for number, data, counts in made:
        head += struct.pack("<iII", number, at + len(body), len(data))
        body += data + bytes(-len(data) % 2048)
        print(f"level {number}: {counts[0]} classes, {counts[1]} parts, {counts[2]} vertices, {counts[3] // 3} "
              f"triangles, {len(data) // 1024} KB")
    args.out.write_bytes(bytes(head).ljust(at, b"\0") + body)
    print(f"{args.out}: {args.out.stat().st_size // 1024} KB")


if __name__ == "__main__":
    main()
