#!/usr/bin/env python3
"""Convert the port's level export for the original Xbox.

    python3 port/xbox/tools/make_levels.py EXPORT OUT [--level N ...]

EXPORT is what `extractor/extract.py port ISO EXPORT` wrote (level_NN/ folders: manifest.json,
placements.json, terrain.glb, sky.glb, ties/, shrubs/, textures/). Each level becomes OUT/level_NN.xlv,
one file the Xbox reads whole at level load (port/xbox/platform/world_d3d.c). Copy OUT to the
Xbox as D:\\data\\xbox\\. Needs numpy and Pillow. Like the export, the files hold the game's own
data: they stay on the player's machines and are never committed (docs/policy/SOURCING.md).

What it keeps of the export, and how:

  - textures: every PNG a drawn mesh uses, as 16-bit texels (R5G6B5 when opaque, A4R4G4B4 when
    not), in raster order (the Xbox swizzles them at load), with the sampler's clamping;
  - meshes: the terrain's fragments, the tie and shrub classes and the sky's shells; vertices of
    24 bytes (position, a colour in the chip's units where 0x80 is 1.0, texture coordinates) and
    16-bit indices, split into submeshes by material;
  - instances: the terrain's fragments where they are, each tie and shrub with its matrix and its
    draw distance, the sky's shells; a tie's or a shrub's colours (the game's lighting at level
    load, a palette per instance indexed by each vertex's light slot) resolved per vertex into a
    colour stream of its own.

  - moby classes: each class's mesh in its bind pose (the characters and objects the game moves;
    their places are the running game's, read from its memory each frame), with its scale.

  - skins: for each moby class whose mesh is skinned, each vertex's four joints (the game's
    joint numbers, from the skin's joint_NNN nodes) and weights (summing to 255), so the Xbox can
    pose the mesh with the joint palette the running game's animation gives.

The file, little-endian (version 3):

  header   "OXLV", u32 version, u32 level, u32 background (0xAARRGGBB),
           then for textures, vertices, indices, meshes, submeshes, instances, colours, moby
           classes, skins: u32 count, u32 offset (from the start of the file)
  texture  u16 width, u16 height, u8 format (1 R5G6B5, 2 A4R4G4B4, 3 DXT1, 4 DXT5,
           5 A8R8G8B8, 6 256 colours: 256 A8R8G8B8, then a byte a texel), u8 flags (1 clamp u,
           2 clamp v), u16 pad, u32 offset, u32 bytes
  vertex   f32 x, y, z, u32 colour (0xAARRGGBB, the chip's units), f32 u, v
  index    u16
  mesh     u32 first submesh, u32 submeshes, f32 centre x, y, z, radius (its own space)
  submesh  u32 first vertex, u32 vertices, u32 first index, u32 indices, i16 texture (-1 none),
           u8 alpha (0 opaque, 1 cut out at 0.5, 2 blended), u8 pad
  instance u32 mesh, u8 kind (0 terrain, 1 tie, 2 shrub, 3 sky), u8 pad[3], f32 matrix[16]
           (column-major, game units, Z up), f32 centre x, y, z, radius (world), f32 draw
           distance (0 none), u32 first colour (0xFFFFFFFF: the mesh's own)
  colour   u32 (0xAARRGGBB), one per vertex of the instance's mesh, in its submeshes' order
  class    u32 moby class, u32 mesh, f32 scale (the mesh drawn at the moby's matrix times it),
           u32 first skin (0xFFFFFFFF: not skinned; else the skin of the mesh's first vertex,
           the rest following in its vertices' order)
  skin     u8 joints[4], u8 weights[4]
  (version 4) then two more sections after skins in the header: occlusion (u16 per instance, the
           game's visibility word: byte index in the high byte, one bit in the low byte; 0x7F80
           always visible) and pvs (the game's baked camera grid, pvs.bin as it is, count = bytes;
           scene/pvs.h reads it)
  (version 5) a shrub instance's kind word names its billboard's mesh
  (version 6) a moby class's vertices have, in the colour's place, their normal (R, G, B: x, y, z
           from -1 to 1) and alpha 0 where the moby glows (else 255), its lighting worked out as it
           is drawn; and each of its submeshes uses at most SKIN_JOINTS joints, in the first three
           places of a skin

With --lods DISC (the game's disc image) each level also gets level_NN.lod: the ties' three levels of
detail as the disc has them, with equal vertices merged. The PS2 draws a tie nearer than its class's
mid distance with the first, nearer than its far distance with the second and beyond with the third
(often empty), and moves the vertices of the first two towards the next on the way
(port/renderer/world/tie_lod.h). The Xbox then draws those in place of the .xlv's ties (--lods-only
writes the .lod files alone; they go with the .xlv files of the same export). Little-endian:

  header   "OXLD", u32 version (2), u32 level, u32 instances and u32 textures of the .xlv, then for classes,
           meshes, submeshes, vertices, deltas, blends, slots, indices, ties, palettes, normals, ground
           (version 1: not the last two): u32 count, u32 offset
  class    u32 mesh in the .xlv, u32 mesh[3] (0xFFFFFFFF: nothing to draw), f32 near, mid, far, f32 move[2]
           (what a delta of 1.0 is in the first and the second, 0: no vertex moves), f32 centre[3]
  mesh, submesh, vertex, index: as the .xlv's, the numbers from the start of this file's own
  delta    u32 per vertex: how far it moves, x and y in 11 bits and z in 10, signed
  blend    u8[2] per vertex: the two light slots whose colours it blends towards (not used yet)
  slot     u8 per vertex: its light slot
  tie      u32 instance in the .xlv, u32 class
  palette  u32[64] per tie: its colour for each light slot (0xAARRGGBB)
  normal   u32[64] per class: its normal for each light slot, packed as a delta (1.0 whole)
  ground   u32 per vertex of the .xlv's terrain meshes, the first in it: its normal, the same way
"""

import io
import argparse
import json
import struct
import sys
from pathlib import Path

import numpy as np
from PIL import Image

import dxt

VERSION = 6
SKIN_JOINTS = 57  # joints a submesh may use: what the posing shader has room for (world_d3d.c)
ALWAYS = 0x7F80  # the visibility word every mask sets (scene/pvs.h's kAlways)
KINDS = {"terrain": 0, "tie": 1, "shrub": 2, "sky": 3}
CLAMP_TO_EDGE = 33071
SMALL, POOR = 64 * 64, 5.0  # a texture up to this many texels, this far off as DXT (0-255, rms), is kept whole
DXT = "--no-dxt" not in __import__("sys").argv  # textures as DXT (xbox: formats 3 and 4)
MAX_TEXTURE = 512


class Glb:
    """A binary glTF file: its JSON and its buffer, and its accessors as numpy arrays."""

    def __init__(self, path):
        data = path.read_bytes()
        length = struct.unpack_from("<I", data, 12)[0]
        self.json = json.loads(data[20 : 20 + length])
        self.bin = data[20 + length + 8 :]
        self.path = path

    def accessor(self, index):
        a = self.json["accessors"][index]
        view = self.json["bufferViews"][a["bufferView"]]
        dtype = {5120: np.int8, 5121: np.uint8, 5122: np.int16, 5123: np.uint16, 5125: np.uint32, 5126: np.float32}[
            a["componentType"]
        ]
        width = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4, "MAT4": 16}[a["type"]]
        start = view.get("byteOffset", 0) + a.get("byteOffset", 0)
        item = np.dtype(dtype).itemsize * width
        stride = view.get("byteStride", item)
        count = a["count"]
        raw = np.frombuffer(self.bin, dtype=np.uint8, count=stride * (count - 1) + item, offset=start)
        rows = np.lib.stride_tricks.as_strided(raw, shape=(count, item), strides=(stride, 1))
        out = np.ascontiguousarray(rows).view(dtype).reshape(count, width)
        if a.get("normalized") and dtype != np.float32:
            out = out.astype(np.float32) / float(np.iinfo(dtype).max)
        return out


def split_by_joints(idx, skin):
    """A skinned primitive's triangles in pieces of at most SKIN_JOINTS joints each (usually one)."""
    tris = idx[: len(idx) // 3 * 3].reshape(-1, 3)
    used = np.where(skin[:, 4:7] > 0, skin[:, :3], skin[:, :1])
    if len(np.unique(used)) <= SKIN_JOINTS:
        return [idx]
    pieces = []  # [the joints, the triangles]
    for t, joints in zip(tris, (set(used[t].reshape(-1).tolist()) for t in tris)):
        best = None
        for p in pieces:
            grown = len(p[0] | joints)
            if grown <= SKIN_JOINTS and (best is None or grown - len(p[0]) < best[0]):
                best = (grown - len(p[0]), p)
        if best is None:
            pieces.append([set(joints), [t]])
        else:
            best[1][0] |= joints
            best[1][1].append(t)
    return [np.concatenate(p[1]) for p in pieces]


class Writer:
    def __init__(self, level_dir):
        self.dir = level_dir
        self.textures = []  # (path, flags)
        self.texture_index = {}
        self.sky_textures = set()  # those kept in all their colours
        self.vertices = []  # numpy arrays of the vertex dtype
        self.vertex_count = 0
        self.indices = []
        self.index_count = 0
        self.meshes = []
        self.submeshes = []
        self.instances = []
        self.occlusion = []
        self.pvs = b""
        self.colours = []
        self.colour_count = 0
        self.mesh_files = {}  # path -> (mesh index, slots per submesh vertex)
        self.moby_classes = []  # (class, mesh, scale, first skin)
        self.moby_surfaces = {}  # class -> its surfaces in the export's order: (texture, alpha, triangles)
        self.mesh_skins = {}  # mesh index -> (n, 8) uint8 array over the mesh's vertices
        self.skins = []  # arrays of (n, 8) uint8
        self.skin_count = 0
        self.skin_first = {}  # mesh index -> first skin

    def texture(self, glb, material):
        """The texture index a glTF material samples, -1 for none."""
        info = material.get("pbrMetallicRoughness", {}).get("baseColorTexture")
        if info is None:
            return -1
        tex = glb.json["textures"][info["index"]]
        uri = glb.json["images"][tex["source"]]["uri"]
        sampler = glb.json.get("samplers", [{}])[tex.get("sampler", 0)] if "sampler" in tex else {}
        flags = (1 if sampler.get("wrapS") == CLAMP_TO_EDGE else 0) | (2 if sampler.get("wrapT") == CLAMP_TO_EDGE else 0)
        path = (glb.path.parent / uri).resolve()
        if not path.exists():
            path = (self.dir / uri).resolve()
        key = (str(path), flags)
        if key not in self.texture_index:
            self.texture_index[key] = len(self.textures)
            self.textures.append(key)
        return self.texture_index[key]

    def add_mesh(self, glb, mesh, moby=False):
        """Adds one glTF mesh; returns its index and each submesh's light slots (or None)."""
        first_sub = len(self.submeshes)
        slots = []
        points = []
        skin_parts = []
        any_skin = False
        # The skin's joints by the game's numbers (joint_NNN), for JOINTS_0's indices.
        joint_numbers = None
        if glb.json.get("skins"):
            names = [glb.json["nodes"][i].get("name", "") for i in glb.json["skins"][0]["joints"]]
            joint_numbers = np.array(
                [int(nm[6:9]) if nm.startswith("joint_") and nm[6:9].isdigit() else k for k, nm in enumerate(names)],
                np.int32,
            )
        for prim in mesh["primitives"]:
            if prim.get("mode", 4) != 4:
                continue
            attrs = prim["attributes"]
            pos = glb.accessor(attrs["POSITION"]).astype(np.float32)
            n = len(pos)
            uv = glb.accessor(attrs["TEXCOORD_0"]).astype(np.float32) if "TEXCOORD_0" in attrs else np.zeros((n, 2), np.float32)
            if "COLOR_0" in attrs:
                c = glb.accessor(attrs["COLOR_0"]).astype(np.float32)
                if c.shape[1] == 3:
                    c = np.concatenate([c, np.ones((n, 1), np.float32)], axis=1)
                # The export's 1.0 is the chip's 0x80 (the terrain's go up to 0xFF, 2.0), and what an
                # untextured part of the sky shows is half of it, as the Xbox doubles every colour.
                # Up to version 5 1.0 was written as 0xFF: terrain and sky twice too bright.
                rgba = np.clip(np.rint(c * 128.0), 0, 255).astype(np.uint32)
            else:
                rgba = np.tile(np.array([128, 128, 128, 128], np.uint32), (n, 1))
            argb = (rgba[:, 3] << 24) | (rgba[:, 0] << 16) | (rgba[:, 1] << 8) | rgba[:, 2]
            if moby:
                # A moby's vertex has its normal in the colour's place, a byte an axis from -1 to 1
                # (every moby's colour is the same 0x80), and alpha 0 where it glows.
                nrm = glb.accessor(attrs["NORMAL"]).astype(np.float32) if "NORMAL" in attrs else np.tile(np.array([0, 0, 1], np.float32), (n, 1))
                nb = np.clip(np.rint((nrm + 1.0) * 127.5), 0, 255).astype(np.uint32)
                glows = glb.accessor(attrs["_LIGHT_SLOT"]).reshape(-1) < -1.5 if "_LIGHT_SLOT" in attrs else np.zeros(n, bool)
                argb = (np.where(glows, 0, 255).astype(np.uint32) << 24) | (nb[:, 0] << 16) | (nb[:, 1] << 8) | nb[:, 2]
            slot = glb.accessor(attrs["_LIGHT_SLOT"]).reshape(-1).astype(np.int32) if "_LIGHT_SLOT" in attrs else None
            idx = glb.accessor(prim["indices"]).reshape(-1).astype(np.uint32) if "indices" in prim else np.arange(n, dtype=np.uint32)
            skin = np.zeros((n, 8), np.uint8)
            if joint_numbers is not None and "JOINTS_0" in attrs and "WEIGHTS_0" in attrs:
                joints = glb.accessor(attrs["JOINTS_0"]).astype(np.int64)
                weights = glb.accessor(attrs["WEIGHTS_0"]).astype(np.float32)
                order = np.argsort(-weights, axis=1, kind="stable")  # the largest first, so the used come first
                weights = np.take_along_axis(weights, order, 1)
                joints = np.take_along_axis(joints, order, 1)
                if (weights[:, 3] > 0).any():
                    raise SystemExit(f"{glb.path}: a vertex with four joints (the posing shader reads three)")
                game = joint_numbers[np.clip(joints, 0, len(joint_numbers) - 1)]
                total = weights.sum(1, keepdims=True)
                w8 = np.where(total > 0, np.rint(weights / np.maximum(total, 1e-9) * 255.0), 0).astype(np.int32)
                # The largest weight takes what rounding left over, so a skinned vertex sums to 255.
                if len(w8):
                    biggest = w8.argmax(1)
                    fix = np.where(total[:, 0] > 0, 255 - w8.sum(1), 0)
                    w8[np.arange(len(w8)), biggest] += fix
                skin[:, :4] = np.clip(game, 0, 255).astype(np.uint8)
                skin[:, 4:] = np.clip(w8, 0, 255).astype(np.uint8)
                any_skin = True
            material = glb.json["materials"][prim["material"]] if "material" in prim else {}
            tex = self.texture(glb, material)
            mode = material.get("alphaMode", "OPAQUE")
            alpha = 1 if mode == "MASK" else 2 if mode == "BLEND" else 0
            # 16-bit indices: a primitive past 65536 vertices is cut into pieces.
            pieces = [idx[start : start + 3 * 21000] for start in range(0, len(idx), 3 * 21000)] if n > 65535 else [idx]
            if moby and n <= 65535:
                pieces = split_by_joints(idx, skin)
            for piece in pieces:
                if len(pieces) > 1:
                    used, local = np.unique(piece, return_inverse=True)
                else:
                    used, local = np.arange(n, dtype=np.uint32), piece
                verts = np.zeros(len(used), dtype=[("p", "<f4", 3), ("c", "<u4"), ("t", "<f4", 2)])
                verts["p"] = pos[used]
                verts["c"] = argb[used]
                verts["t"] = uv[used]
                self.submeshes.append((self.vertex_count, len(used), self.index_count, len(local), tex, alpha))
                self.vertices.append(verts)
                self.vertex_count += len(used)
                self.indices.append(local.astype(np.uint16))
                self.index_count += len(local)
                slots.append(slot[used] if slot is not None else None)
                points.append(pos[used])
                skin_parts.append(skin[used])
        allp = np.concatenate(points) if points else np.zeros((1, 3), np.float32)
        lo, hi = allp.min(0), allp.max(0)
        centre = (lo + hi) / 2
        radius = float(np.sqrt(((allp - centre) ** 2).sum(1).max())) if len(allp) else 0.0
        self.meshes.append((first_sub, len(self.submeshes) - first_sub, *centre.tolist(), radius))
        if any_skin and skin_parts:
            self.mesh_skins[len(self.meshes) - 1] = np.concatenate(skin_parts)
        return len(self.meshes) - 1, slots

    def skin_of(self, mesh):
        """The first skin of a skinned mesh's vertices (written once), else 0xFFFFFFFF."""
        if mesh not in self.mesh_skins:
            return 0xFFFFFFFF
        if mesh not in self.skin_first:
            self.skin_first[mesh] = self.skin_count
            self.skins.append(self.mesh_skins[mesh])
            self.skin_count += len(self.mesh_skins[mesh])
        return self.skin_first[mesh]

    def class_mesh(self, rel, moby=False):
        """A class's mesh file (all its meshes merged as one), once."""
        if rel not in self.mesh_files:
            glb = Glb(self.dir / rel)
            # A moby's chrome and glass pass (its "_metal" mesh) is a shine over the mesh, not drawn.
            meshes = [m for m in glb.json["meshes"] if not m.get("name", "").endswith("_metal")]
            if len(meshes) == 1:
                self.mesh_files[rel] = self.add_mesh(glb, meshes[0], moby)
            else:
                merged = {"primitives": [p for m in meshes for p in m["primitives"]]}
                self.mesh_files[rel] = self.add_mesh(glb, merged, moby)
        return self.mesh_files[rel]

    def instance(self, mesh, kind, matrix, draw_distance=0.0, colours=None, occlusion=ALWAYS, billboard=None):
        m = np.array(matrix, np.float32).reshape(4, 4).T  # column-major to a row-major array
        _, _, cx, cy, cz, r = self.meshes[mesh]
        world = m @ np.array([cx, cy, cz, 1.0], np.float32)
        scale = float(np.sqrt((m[:3, :3] ** 2).sum(0)).max())
        first = 0xFFFFFFFF
        if colours is not None:
            first = self.colour_count
            self.colours.append(colours)
            self.colour_count += len(colours)
        kind_word = KINDS[kind] | ((billboard + 1) << 8 if billboard is not None else 0)
        self.instances.append((mesh, kind_word, list(np.array(matrix, np.float32)), *world[:3].tolist(), r * scale, draw_distance, first))
        self.occlusion.append(int(occlusion) & 0xFFFF)

    def write(self, out, level, background):
        textures = []
        blobs = []
        for path, flags in self.textures:
            img = Image.open(path).convert("RGBA")
            w, h = img.size
            if w > MAX_TEXTURE or h > MAX_TEXTURE:
                img = img.resize((min(w, MAX_TEXTURE), min(h, MAX_TEXTURE)), Image.BILINEAR)
                w, h = img.size
            a = np.asarray(img).astype(np.uint32)
            alpha = (a[:, :, 3] < 255).any()
            if len(textures) in self.sky_textures and w & (w - 1) == 0 and h & (h - 1) == 0:
                # A sky's: DXT's blocks show on black, a dim square round each star. The console's
                # pictures have 256 colours, and the Xbox takes them so, a byte a texel.
                texel = (a[:, :, 3] << 24) | (a[:, :, 0] << 16) | (a[:, :, 1] << 8) | a[:, :, 2]
                colours, index = np.unique(texel, return_inverse=True)
                if len(colours) <= 256:
                    palette = np.zeros(256, "<u4")
                    palette[: len(colours)] = colours
                    textures.append((w, h, 6, flags))
                    blobs.append(palette.tobytes() + index.reshape(h, w).astype(np.uint8).tobytes())
                    continue
            if DXT and w >= 4 and h >= 4 and w & (w - 1) == 0 and h & (h - 1) == 0:
                # DXT, which the chip reads compressed (not swizzled): DXT1 (4 bits a texel) when
                # opaque, DXT5 (8, with an 8-bit alpha) when not - a quarter and a half of the
                # 16-bit formats, and the alpha finer than A4R4G4B4's.
                fmt = 4 if alpha else 3
                rgb = a[:, :, :3].astype(np.float32)
                colours = dxt.colour_blocks(rgb)
                off = np.sqrt(((dxt.decode(colours, w, h) - rgb) ** 2).mean())
                if w * h <= SMALL and off > POOR:
                    # Small and many-coloured (an object's whole skin in 64 x 64): blocks of four
                    # colours show, and the texels as they are cost a few KB.
                    if alpha:
                        fmt = 5
                        texel = (a[:, :, 3] << 24) | (a[:, :, 0] << 16) | (a[:, :, 1] << 8) | a[:, :, 2]
                        blobs.append(texel.astype("<u4").tobytes())
                    else:
                        fmt = 1
                        r, g, b = (a[:, :, k].astype(np.float32) for k in range(3))
                        texel = (np.rint(r * 31 / 255).astype(np.uint32) << 11) | (
                            np.rint(g * 63 / 255).astype(np.uint32) << 5) | np.rint(b * 31 / 255).astype(np.uint32)
                        blobs.append(texel.astype("<u2").tobytes())
                    textures.append((w, h, fmt, flags))
                    continue
                if not alpha:
                    textures.append((w, h, fmt, flags))
                    blobs.append(colours.tobytes())
                    continue
                # DXT5: the alpha's blocks are Pillow's, the colours' ours.
                dds = io.BytesIO()
                img.save(dds, format="DDS", pixel_format="DXT5")
                data = dds.getvalue()
                if data[84:88] == b"DX10":
                    raise SystemExit(f"{path}: Pillow wrote a DX10 DDS header")
                blob = np.frombuffer(data[128:128 + w * h], "<u4").reshape(-1, 4).copy()
                blob[:, 2:] = colours
                blob = blob.tobytes()
                textures.append((w, h, fmt, flags))
                blobs.append(blob)
                continue
            if alpha:
                texel = ((a[:, :, 3] >> 4) << 12) | ((a[:, :, 0] >> 4) << 8) | ((a[:, :, 1] >> 4) << 4) | (a[:, :, 2] >> 4)
                fmt = 2
            else:
                texel = ((a[:, :, 0] >> 3) << 11) | ((a[:, :, 1] >> 2) << 5) | (a[:, :, 2] >> 3)
                fmt = 1
            textures.append((w, h, fmt, flags))
            blobs.append(texel.astype("<u2").tobytes())

        vertices = np.concatenate(self.vertices).tobytes() if self.vertices else b""
        indices = np.concatenate(self.indices).astype("<u2").tobytes() if self.indices else b""
        if len(indices) % 4:
            indices += b"\0\0"
        colours = np.concatenate(self.colours).astype("<u4").tobytes() if self.colours else b""

        header_size = 16 + 8 * 11
        tex_table = header_size
        tex_size = 16 * len(textures)
        offset = tex_table + tex_size
        tex_data_offsets = []
        for blob in blobs:
            offset = (offset + 15) & ~15
            tex_data_offsets.append(offset)
            offset += len(blob)
        def align(x):
            return (x + 15) & ~15
        v_off = align(offset)
        i_off = align(v_off + len(vertices))
        m_off = align(i_off + len(indices))
        s_off = align(m_off + 24 * len(self.meshes))
        n_off = align(s_off + 20 * len(self.submeshes))
        c_off = align(n_off + 96 * len(self.instances))
        k_off = align(c_off + len(colours))
        j_off = align(k_off + 16 * len(self.moby_classes))
        skins = np.concatenate(self.skins).tobytes() if self.skins else b""
        o_off = align(j_off + len(skins))
        occlusion = np.array(self.occlusion, "<u2").tobytes()
        p_off = align(o_off + len(occlusion))
        end = p_off + len(self.pvs)

        buf = bytearray(end)
        struct.pack_into("<4sIII", buf, 0, b"OXLV", VERSION, level, background)
        for k, (count, off) in enumerate([
            (len(textures), tex_table), (self.vertex_count, v_off), (self.index_count, i_off),
            (len(self.meshes), m_off), (len(self.submeshes), s_off), (len(self.instances), n_off),
            (self.colour_count, c_off), (len(self.moby_classes), k_off), (self.skin_count, j_off),
            (len(self.occlusion), o_off), (len(self.pvs), p_off),
        ]):
            struct.pack_into("<II", buf, 16 + 8 * k, count, off)
        for k, ((w, h, fmt, flags), blob, off) in enumerate(zip(textures, blobs, tex_data_offsets)):
            struct.pack_into("<HHBBHII", buf, tex_table + 16 * k, w, h, fmt, flags, 0, off, len(blob))
            buf[off : off + len(blob)] = blob
        buf[v_off : v_off + len(vertices)] = vertices
        buf[i_off : i_off + len(indices)] = indices
        for k, m in enumerate(self.meshes):
            struct.pack_into("<II4f", buf, m_off + 24 * k, *m)
        for k, s in enumerate(self.submeshes):
            struct.pack_into("<IIIIhBB", buf, s_off + 20 * k, *s[:4], s[4], s[5], 0)
        for k, n in enumerate(self.instances):
            mesh, kind, matrix, cx, cy, cz, r, dd, first = n
            struct.pack_into("<II16f4ffI", buf, n_off + 96 * k, mesh, kind, *matrix, cx, cy, cz, r, dd, first)
        buf[c_off : c_off + len(colours)] = colours
        for k, (cls, mesh, scale, first_skin) in enumerate(self.moby_classes):
            struct.pack_into("<IIfI", buf, k_off + 16 * k, cls, mesh, scale, first_skin)
        buf[j_off : j_off + len(skins)] = skins
        buf[o_off : o_off + len(occlusion)] = occlusion
        buf[p_off : p_off + len(self.pvs)] = self.pvs
        out.write_bytes(bytes(buf))
        return end


def palette_colours(slots, palette):
    """An instance's colour per vertex: its palette's entry for each vertex's light slot, from the
    game's 0xAABBGGRR to 0xAARRGGBB."""
    pal = np.array(palette, np.uint32)
    pal = (pal & 0xFF00FF00) | ((pal & 0xFF) << 16) | ((pal >> 16) & 0xFF)
    parts = []
    for s in slots:
        if s is None:
            continue
        parts.append(pal[np.clip(s, 0, len(pal) - 1)])
    return np.concatenate(parts) if parts else None


def align(n):
    return (n + 15) & ~15


def cache_order(tris, cache=14):
    """A mesh's triangles in an order that finds more of their vertices in the chip's cache of the last
    few (Forsyth's greedy way: the next is the one whose vertices were used last and are needed least)."""
    tris = [tuple(t) for t in tris.tolist()]
    users = {}
    for k, t in enumerate(tris):
        for v in t:
            users.setdefault(v, set()).add(k)
    place = {}

    def worth(v):
        left = len(users[v])
        if not left:
            return 0.0
        at = place.get(v, -1)
        return (0.0 if at < 0 else 0.75 if at < 3 else (1.0 - (at - 3) / (cache - 3)) ** 1.5) + 2.0 / left**0.5

    value = {v: worth(v) for v in users}
    left, recent, out = set(range(len(tris))), [], []
    while left:
        near = {k for v in recent for k in users[v]}
        k = max(near or left, key=lambda k: (sum(value[v] for v in tris[k]), -k))
        left.discard(k)
        out.append(tris[k])
        for v in set(tris[k]):
            users[v].discard(k)
        old = recent
        recent = list(dict.fromkeys(tris[k])) + [v for v in recent if v not in tris[k]]
        recent, gone = recent[:cache], recent[cache:]
        for v in gone:
            place.pop(v, None)
        for at, v in enumerate(recent):
            place[v] = at
        for v in {*recent, *old}:
            value[v] = worth(v)
    return np.array(out, np.uint32)


def packed3(v):
    """Vectors from -1 to 1 in 32 bits each: x and y in 11, z in 10."""
    d = np.rint(np.clip(v, -1, 1) * np.array([1023, 1023, 511])).astype(np.int64)
    return ((d[:, 0] & 2047) | (d[:, 1] & 2047) << 11 | (d[:, 2] & 1023) << 22).astype("<u4")


def write_lods(w, disc, level, mesh_of_class, ties, ground, out):
    """level_NN.lod (the top of this file) for the level `w` has."""
    sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "extractor"))
    import level as levels
    from ties import tie_mesh

    world = levels.load_title(disc, disc.survey()) if level == 99 else levels.load_flight(disc, disc.survey()) \
        if level == 98 else levels.load_level(disc, disc.survey()["levels"][level])
    classes, meshes, submeshes, class_at = [], [], [], {}
    vertices, deltas, blends, slots, indices, normals = [], [], [], [], [], []
    nv = ni = 0
    for entry in world.table(0x20, 32):
        start, number = struct.unpack_from("<II", entry)
        if number not in mesh_of_class:
            continue
        data = world.block(start)
        of, move = [], []
        surface = {}  # a face's texture: the .xlv's texture and alpha, from the .xlv's own mesh of the class
        first, count = w.meshes[mesh_of_class[number]][:2]
        for lod in range(3):
            mesh = tie_mesh(data, entry[16:32], f"tie_{number}", lod=lod)
            if lod == 0:
                if len(mesh.faces) != count:
                    raise SystemExit(f"tie {number}: {len(mesh.faces)} surfaces on the disc, {count} in the export")
                surface = {key: w.submeshes[first + k][4:6] for k, key in enumerate(mesh.faces)}
            if not mesh.triangles:
                of.append(0xFFFFFFFF)
                move.append(0.0)
                continue
            far = max(abs(d) for delta, _ in mesh.morphs for d in delta)
            sub_first, points = len(submeshes), []
            for key, faces in mesh.faces.items():
                at, tris = {}, []
                for face in faces:
                    t = [at.setdefault((mesh.positions[v], mesh.uvs[v], mesh.light_slots[v], mesh.morphs[v]), len(at))
                         for v in face]
                    if len({tuple(mesh.positions[v]) for v in face}) == 3:
                        tris.append(t)
                if not tris:
                    continue
                tris = np.array(tris, np.uint32)
                texture, alpha = surface[key]
                if alpha != 2:
                    tris = cache_order(tris)
                # The vertices in the order the triangles first use them.
                used, where, back = np.unique(tris.reshape(-1), return_index=True, return_inverse=True)
                order = np.argsort(where)
                rank = np.empty(len(order), np.uint32)
                rank[order] = np.arange(len(order), dtype=np.uint32)
                keys = list(at)
                chosen = [keys[v] for v in used[order]]
                verts = np.zeros(len(chosen), dtype=[("p", "<f4", 3), ("c", "<u4"), ("t", "<f4", 2)])
                verts["p"] = [k[0] for k in chosen]
                verts["c"] = 0x80808080
                verts["t"] = [k[1] for k in chosen]
                d = np.array([k[3][0] for k in chosen], np.float64) / (far or 1.0)
                deltas.append(packed3(d))
                blends.append(np.array([k[3][1] for k in chosen], np.uint8))
                slots.append(np.array([k[2] for k in chosen], np.uint8))
                submeshes.append((nv, len(chosen), ni, tris.size, texture, alpha))
                vertices.append(verts)
                indices.append(rank[back].astype("<u2"))
                points.append(verts["p"])
                nv += len(chosen)
                ni += tris.size
            allp = np.concatenate(points)
            centre = (allp.min(0) + allp.max(0)) / 2
            of.append(len(meshes))
            move.append(far)
            meshes.append((sub_first, len(submeshes) - sub_first, *centre.tolist(),
                           float(np.sqrt(((allp - centre) ** 2).sum(1).max()))))
        class_at[number] = len(classes)
        at = struct.unpack_from("<I", data, 0x0C)[0]
        normals.append(packed3(np.frombuffer(data, "<i2", 256, at).reshape(64, 4)[:, :3] / 32767.0))
        classes.append((mesh_of_class[number], *of, *struct.unpack_from("<3f", data, 0x10), *move[:2],
                        *struct.unpack_from("<3f", data, 0x30)))
    ties = [(k, class_at[number], palette) for k, number, palette in ties if number in class_at]
    palettes = np.array([p for _, _, p in ties], np.uint32).reshape(-1, 64)
    palettes = (palettes & 0xFF00FF00) | ((palettes & 0xFF) << 16) | ((palettes >> 16) & 0xFF)

    def joined(parts):
        return b"".join(p.tobytes() for p in parts)

    sections = [
        (len(classes), b"".join(struct.pack("<4I8f", *c) for c in classes)),
        (len(meshes), b"".join(struct.pack("<II4f", *m) for m in meshes)),
        (len(submeshes), b"".join(struct.pack("<IIIIhBB", *s, 0) for s in submeshes)),
        (nv, joined(vertices)), (nv, joined(deltas)), (nv, joined(blends)), (nv, joined(slots)), (ni, joined(indices)),
        (len(ties), b"".join(struct.pack("<II", k, c) for k, c, _ in ties)),
        (len(ties), palettes.astype("<u4").tobytes()),
        (len(classes), joined(normals)), (len(ground), ground.tobytes()),
    ]
    at = align(20 + 8 * len(sections))
    head, body = struct.pack("<4s4I", b"OXLD", 2, level, len(w.instances), len(w.textures)), b""
    for count, blob in sections:
        head += struct.pack("<II", count, at + len(body))
        body += blob + b"\0" * (align(len(blob)) - len(blob))
    out.write_bytes(head + b"\0" * (at - len(head)) + body)
    print(f"level {level:02d}: {len(classes)} ties in up to three levels of detail, {len(ties)} placed: {out} "
          f"({(at + len(body)) / 2**20:.1f} MB)")


def joined_vertices(verts, skins, tris):
    """A piece of a character with its equal vertices made one (the disc repeats those its packets share, and
    those alike but for a hair of the normal are one too), its triangles without the flat ones, in an order
    that suits the chip: those whose vertices hang on one joint each first (world_d3d.c draws them by a
    shorter program), each part for the chip's cache. The vertices, their skins and the triangles."""
    skins = skins.copy()
    for k in range(3):  # an unused joint's number says nothing
        skins[:, k] = np.where(skins[:, 4 + k] > 0, skins[:, k], 0)
    skins[:, 3] = 0
    for a, b in ((0, 1), (1, 2), (0, 1)):  # equal weights: the lower joint first
        swap = (skins[:, 4 + a] == skins[:, 4 + b]) & (skins[:, a] > skins[:, b]) & (skins[:, 4 + b] > 0)
        skins[swap, a], skins[swap, b] = skins[swap, b], skins[swap, a]
    n = len(verts)
    normal = np.stack([(verts["c"] >> s) & 255 for s in (16, 8, 0)], 1).astype(np.float64) / 127.5 - 1.0
    normal /= np.maximum(np.linalg.norm(normal, axis=1, keepdims=True), 1e-9)
    groups, to = {}, np.empty(n, np.int64)
    for i in range(n):
        key = (verts["p"][i].tobytes(), verts["t"][i].tobytes(), skins[i].tobytes(), int(verts["c"][i]) >> 24)
        like = groups.setdefault(key, [])
        to[i] = next((j for j in like if normal[i] @ normal[j] > 0.98), i)
        if to[i] == i:
            like.append(i)
    tris = to[tris]
    spot = np.unique(np.concatenate([verts["p"].view("u1").reshape(n, -1), skins], 1), axis=0, return_inverse=True)[1].reshape(-1)
    at = spot[tris]
    return skins, tris[(at[:, 0] != at[:, 1]) & (at[:, 1] != at[:, 2]) & (at[:, 0] != at[:, 2])]


def write_mobs(w, disc, level, out):
    """level_NN.mob: the characters and objects again, in place of the .xlv's (world_d3d.c, mobs_open):
      char magic[4] "OXMB", u32 version 1, level, classes (the .xlv's), textures, then (count, offset) of
      class     u32 mesh, u32 the simpler mesh the PS2 draws further off (its low packets; ~0: it has none),
                u32 skinned
      mesh, submesh, vertex, skin (one per vertex), index: as the .xlv's"""
    sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "extractor"))
    import level as levels
    import moby_class as mc

    world = levels.load_title(disc, disc.survey()) if level == 99 else levels.load_flight(disc, disc.survey()) \
        if level == 98 else levels.load_level(disc, disc.survey()["levels"][level])
    lows, whole = {}, mc.moby_class

    def both(data, remap, name, sequences=None, fmt=mc.games.RAC1, joints=True, mesh_file=None, packet_range=None):
        out = whole(data, remap, name, sequences, fmt, joints, mesh_file, packet_range)
        high, low = (mesh_file[:2] if mesh_file is not None else data[4:6])
        if low and out.mesh is not None and packet_range is None:
            # Its low packets glow from header byte 0xb on, counted from their own first.
            header = bytearray(data)
            header[0xA] = min(high + data[0xB], 255) if data[0xB] < low else 255
            lows[int(name.split("_")[1])] = (out.mesh, whole(bytes(header), remap, name, [], fmt, False, mesh_file, (high, low)))
        return out

    mc.moby_class = both
    try:
        if level != 98:
            mc.moby_classes(world)
    finally:
        mc.moby_class = whole

    allv = np.concatenate(w.vertices)
    alli = np.concatenate(w.indices)
    meshes, submeshes, vertices, skins, indices, classes = [], [], [], [], [], []
    nv = ni = 0
    before = after = simpler = 0

    seen = {-1: False}

    def half_clear(texture):
        """Whether much of a picture is: drawn blended, its triangles in the disc's order."""
        if texture not in seen:
            a = np.asarray(Image.open(w.textures[texture][0]).convert("RGBA"))[:, :, 3]
            seen[texture] = bool(((a > 8) & (a < 240)).mean() > 0.2)
        return seen[texture]

    def add(pieces):
        nonlocal nv, ni
        first, points = len(submeshes), []
        for verts, skin, tris, texture, alpha in pieces:
            skin, tris = joined_vertices(verts, skin, tris)
            if not len(tris):
                continue
            if alpha != 2 and not half_clear(texture):
                lone = (skin[tris][:, :, 4] == 255).all(1)
                tris = np.concatenate([cache_order(t) for t in (tris[lone], tris[~lone]) if len(t)]).astype(np.int64)
            used, where, back = np.unique(tris.reshape(-1), return_index=True, return_inverse=True)
            order = np.argsort(where)
            rank = np.empty(len(order), np.uint32)
            rank[order] = np.arange(len(order), dtype=np.uint32)
            chosen = used[order]
            submeshes.append((nv, len(chosen), ni, tris.size, texture, alpha))
            vertices.append(verts[chosen])
            skins.append(skin[chosen])
            indices.append(rank[back.reshape(-1)].astype("<u2"))
            points.append(verts["p"][chosen])
            nv += len(chosen)
            ni += tris.size
        allp = np.concatenate(points) if points else np.zeros((1, 3), np.float32)
        centre = (allp.min(0) + allp.max(0)) / 2
        meshes.append((first, len(submeshes) - first, *centre.tolist(), float(np.sqrt(((allp - centre) ** 2).sum(1).max()))))
        return len(meshes) - 1

    surfaces = {}  # a face's texture on the disc: the .xlv's texture and alpha
    for cls, *_ in w.moby_classes:
        if cls in lows:
            keys = list(lows[cls][0].faces)
            prims = w.moby_surfaces[cls]
            if len(keys) != len(prims) or any(len(lows[cls][0].faces[k]) != p[2] for k, p in zip(keys, prims)):
                print(f"level {level:02d}: class {cls}: its surfaces are not in the export's order: no simpler model")
                del lows[cls]
                continue
            for k, p in zip(keys, prims):
                surfaces.setdefault(k, p[:2])
                surfaces[cls, k] = p[:2]
    for cls, mesh, _, _ in w.moby_classes:
        first, count = w.meshes[mesh][:2]
        skin = w.mesh_skins.get(mesh)
        start = w.submeshes[first][0] if count else 0
        pieces = []
        for fv, n, fi, m, texture, alpha in w.submeshes[first : first + count]:
            own = skin[fv - start : fv - start + n] if skin is not None else np.tile(np.array([0, 0, 0, 0, 255, 0, 0, 0], np.uint8), (n, 1))
            pieces.append((allv[fv : fv + n], own, alli[fi : fi + m // 3 * 3].reshape(-1, 3).astype(np.int64), texture, alpha))
            before += n
        was = nv
        high = add(pieces)
        after += nv - was
        low, was = 0xFFFFFFFF, nv
        if cls in lows:
            mesh_, hang = lows[cls][1].mesh, lows[cls][1].skins
            if mesh_ is not None and all((cls, k) in surfaces or k in surfaces for k in mesh_.faces):
                n = len(mesh_.positions)
                verts = np.zeros(n, dtype=allv.dtype)
                verts["p"], verts["t"] = mesh_.positions, mesh_.uvs
                nb = np.clip(np.rint((np.array(mesh_.normals) + 1.0) * 127.5), 0, 255).astype(np.uint32)
                glows = np.array(mesh_.light_slots) < -1.5
                verts["c"] = (np.where(glows, 0, 255).astype(np.uint32) << 24) | (nb[:, 0] << 16) | (nb[:, 1] << 8) | nb[:, 2]
                own = np.zeros((n, 8), np.uint8)
                for i, pairs in enumerate(hang):
                    pairs = sorted(pairs, key=lambda jw: -jw[1])[:4]
                    eight = [round(wt * 255 / 256) for _, wt in pairs]
                    eight[0] += 255 - sum(eight)
                    own[i, : len(pairs)] = [j for j, _ in pairs]
                    own[i, 4 : 4 + len(pairs)] = eight
                pieces = []
                for k, faces in mesh_.faces.items():
                    texture, alpha = surfaces.get((cls, k)) or surfaces[k]
                    faces = np.array(faces, np.uint32).reshape(-1, 3)
                    for part in split_by_joints(faces.reshape(-1), own):
                        used, local = np.unique(part, return_inverse=True)
                        pieces.append((verts[used], own[used], local.reshape(-1, 3).astype(np.int64), texture, alpha))
                low = add(pieces)
                simpler += 1
            else:
                print(f"level {level:02d}: class {cls}: a surface of its simpler model has no texture here: left out")
        classes.append((high, low, int(skin is not None)))

    def joined(parts):
        return b"".join(p.tobytes() for p in parts)

    sections = [
        (len(classes), b"".join(struct.pack("<3I", *c) for c in classes)),
        (len(meshes), b"".join(struct.pack("<II4f", *m) for m in meshes)),
        (len(submeshes), b"".join(struct.pack("<IIIIhBB", *s, 0) for s in submeshes)),
        (nv, joined(vertices)), (nv, joined(skins)), (ni, joined(indices)),
    ]
    at = align(20 + 8 * len(sections))
    head, body = struct.pack("<4s4I", b"OXMB", 1, level, len(classes), len(w.textures)), b""
    for count, blob in sections:
        head += struct.pack("<II", count, at + len(body))
        body += blob + b"\0" * (align(len(blob)) - len(blob))
    out.write_bytes(head + b"\0" * (at - len(head)) + body)
    print(f"level {level:02d}: {len(classes)} characters and objects, {before} vertices now {after}, {simpler} with a simpler model "
          f"({nv - after} vertices): {out} ({(at + len(body)) / 2**20:.1f} MB)")


def convert(level_dir, out_dir, disc=None, lods_only=False, mobs=False):
    manifest = json.loads((level_dir / "manifest.json").read_text())
    placements = json.loads((level_dir / "placements.json").read_text())
    level = int(manifest["level"])
    w = Writer(level_dir)

    # The game's baked visibility (pvs.json, pvs.bin), when it matches this export: each terrain
    # fragment's and tie's word, as scene/level.cpp gives them; the rest always visible.
    pvs = None
    try:
        pj = json.loads((level_dir / "pvs.json").read_text())
        if (pj.get("format") == 1 and pj.get("game") == "rac1" and pj.get("version") == manifest.get("version")
                and pj.get("level") == level and pj.get("grid") == "pvs.bin"):
            pvs = pj
            w.pvs = (level_dir / "pvs.bin").read_bytes()
    except (OSError, ValueError):
        pvs = None

    def terrain_word(name):
        # "Terrain_NNN" or "Terrain_cK_NNN": the fragment's number (scene/level.cpp).
        if pvs is None or not name.startswith("Terrain_"):
            return ALWAYS
        rest = name[8:]
        if rest.startswith("c") and "_" in rest:
            rest = rest.split("_", 1)[1]
        if not rest.isdigit() or int(rest) >= len(pvs["terrain"]):
            return ALWAYS
        return int(pvs["terrain"][int(rest)])

    def tie_word(inst):
        if pvs is None or not isinstance(inst.get("occlusion_index"), (int, float)):
            return ALWAYS
        index = inst.get("index", -1)
        words = pvs.get("tie_words") or []
        if isinstance(index, (int, float)) and 0 <= index < len(words):
            return int(words[int(index)])
        return int(pvs.get("ties", {}).get(str(int(inst["occlusion_index"])), ALWAYS))

    # The terrain: one mesh per fragment, where it is.
    ground = []
    terrain = Glb(level_dir / manifest["terrain"])
    for node in terrain.json.get("nodes", []):  # the flight has no terrain
        if "mesh" not in node:
            continue
        before = w.vertex_count
        mesh, _ = w.add_mesh(terrain, terrain.json["meshes"][node["mesh"]])
        for prim in terrain.json["meshes"][node["mesh"]]["primitives"]:
            ground.append(packed3(terrain.accessor(prim["attributes"]["NORMAL"]).astype(np.float64)))
        if sum(len(g) for g in ground) != w.vertex_count or before > w.vertex_count:
            raise SystemExit("the ground's normals do not go with its vertices")
        matrix = node.get("matrix", [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, *node.get("translation", [0, 0, 0]), 1])
        w.instance(mesh, "terrain", matrix, occlusion=terrain_word(node.get("name", "")))

    # The ties and the shrubs, each with its palette resolved per vertex.
    tie_meshes, placed = {}, []  # for the levels of detail: class -> mesh; each instance, its class and palette
    for kind, key in (("tie", "ties"), ("shrub", "shrubs")):
        classes = manifest["classes"].get(kind, {})
        for inst in placements.get(key, []):
            cls = classes.get(str(inst["class"]))
            if not cls or not cls.get("mesh"):
                continue
            mesh, slots = w.class_mesh(cls["mesh"])
            if kind == "tie" and len(inst.get("colours") or []) == 64:
                tie_meshes[int(inst["class"])] = mesh
                placed.append((len(w.instances), int(inst["class"]), inst["colours"]))
            colours = palette_colours(slots, inst["colours"]) if inst.get("colours") else None
            billboard = None
            if kind == "shrub" and (cls.get("billboard") or {}).get("mesh"):
                billboard, _ = w.class_mesh(cls["billboard"]["mesh"])
            w.instance(mesh, kind, inst["matrix"], float(inst.get("draw_distance", 0) or 0), colours,
                       occlusion=tie_word(inst) if kind == "tie" else ALWAYS, billboard=billboard)

    # The moby classes: their meshes in the bind pose, drawn where the running game puts them.
    for cls, info in sorted(manifest["classes"].get("moby", {}).items(), key=lambda kv: int(kv[0])):
        if not info.get("mesh") or not (level_dir / info["mesh"]).exists():
            continue
        mesh, _ = w.class_mesh(info["mesh"], moby=True)
        w.moby_classes.append((int(cls), mesh, float(info.get("scale", 1.0)), w.skin_of(mesh)))
        if mobs:
            glb, prims = Glb(level_dir / info["mesh"]), []
            for p in (p for m in glb.json["meshes"] if not m.get("name", "").endswith("_metal") for p in m["primitives"]):
                material = glb.json["materials"][p["material"]] if "material" in p else {}
                mode = material.get("alphaMode", "OPAQUE")
                prims.append((w.texture(glb, material), 1 if mode == "MASK" else 2 if mode == "BLEND" else 0,
                              glb.json["accessors"][p["indices"]]["count"] // 3))
            w.moby_surfaces[int(cls)] = prims

    # The sky's shells, in drawing order.
    sky = manifest.get("sky") or {}
    if sky.get("mesh") and (level_dir / sky["mesh"]).exists():
        glb = Glb(level_dir / sky["mesh"])
        for node in glb.json["nodes"]:
            if "mesh" in node:
                mesh, _ = w.add_mesh(glb, glb.json["meshes"][node["mesh"]])
                first, count = w.meshes[mesh][:2]
                w.sky_textures.update(s[4] for s in w.submeshes[first : first + count] if s[4] >= 0)
                w.instance(mesh, "sky", [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1])
    r, g, b = (sky.get("background") or [0, 0, 0])[:3]
    background = 0xFF000000 | (r << 16) | (g << 8) | b

    if disc is not None and placed and mobs != "only":
        write_lods(w, disc, level, tie_meshes, placed, np.concatenate(ground) if ground else np.zeros(0, "<u4"), out_dir / f"level_{level:02d}.lod")
    if mobs:
        write_mobs(w, disc, level, out_dir / f"level_{level:02d}.mob")
    if lods_only or mobs == "only":
        return
    out = out_dir / f"level_{level:02d}.xlv"
    size = w.write(out, level, background)
    print(
        f"level {level:02d}: {len(w.textures)} textures, {w.vertex_count} vertices, {w.index_count} indices, "
        f"{len(w.meshes)} meshes, {len(w.instances)} instances, {w.colour_count} instance colours, "
        f"{len(w.moby_classes)} moby classes: "
        f"{out} ({size / 2**20:.1f} MB)"
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("export", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--no-dxt", action="store_true", help="16-bit textures, not DXT")
    parser.add_argument("--level", type=int, action="append", help="a level to convert (repeatable; default: all)")
    parser.add_argument("--lods", type=Path, metavar="DISC", help="also level_NN.lod, from the game's disc image")
    parser.add_argument("--lods-only", action="store_true", help="with --lods: only those")
    parser.add_argument("--mobs", choices=("too", "only"), help="with --lods DISC: level_NN.mob too, or only that")
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    dirs = sorted(p for p in args.export.glob("level_*") if (p / "manifest.json").exists())
    if args.level:
        dirs = [p for p in dirs if int(p.name.split("_")[1]) in args.level]
    if not dirs:
        sys.exit(f"no exported levels in {args.export}")
    disc = None
    if args.lods:
        sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "extractor"))
        from disc import Disc

        disc = Disc(args.lods)
    for d in dirs:
        convert(d, args.out, disc, args.lods_only, args.mobs)


if __name__ == "__main__":
    main()
