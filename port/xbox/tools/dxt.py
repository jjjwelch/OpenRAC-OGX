# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 the OpenRAC contributors
"""DXT1 and DXT5 blocks for the level files (make_levels.py). Pillow's encoder takes a block's
extreme colours for its ends, which put another hue through any block with three colours in it: a
pad's plain green came out with yellow and grey squares. Here each block tries several pairs of ends
(along its colours' main direction, and its two colours furthest apart), each refined by least
squares a few times, and keeps the best."""

import numpy as np

_W = np.array([[1, 0], [0, 1], [2 / 3, 1 / 3], [1 / 3, 2 / 3]], np.float32)  # each index's share of the ends


def _to565(c):
    q = np.rint(np.clip(c, 0, 255) * np.array([31, 63, 31], np.float32) / 255).astype(np.uint32)
    return (q[..., 0] << 11) | (q[..., 1] << 5) | q[..., 2]


def _from565(v):
    r, g, b = v >> 11, (v >> 5) & 63, v & 31
    return np.stack([(r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)], -1).astype(np.float32)


def _fit(px, e0, e1):
    """The indices and error (a block's sum) of the ends as the chip will have them."""
    pal = np.einsum("kj,njc->nkc", _W, np.stack([_from565(e0), _from565(e1)], 1))
    d = ((px[:, :, None, :] - pal[:, None, :, :]) ** 2).sum(-1)
    idx = d.argmin(-1)
    return idx, np.take_along_axis(d, idx[..., None], -1)[..., 0].sum(-1)


def _refine(px, idx):
    """The ends that fit the pixels best for these indices, by least squares."""
    w = _W[idx]
    a, b, c = (w[..., 0] ** 2).sum(1), (w[..., 0] * w[..., 1]).sum(1), (w[..., 1] ** 2).sum(1)
    x, y = np.einsum("ni,nic->nc", w[..., 0], px), np.einsum("ni,nic->nc", w[..., 1], px)
    det = a * c - b * b
    ok = det > 1e-3
    det = np.where(ok, det, 1)[:, None]
    mean = px.mean(1)
    e0 = np.where(ok[:, None], (c[:, None] * x - b[:, None] * y) / det, mean)
    e1 = np.where(ok[:, None], (a[:, None] * y - b[:, None] * x) / det, mean)
    return e0, e1


def colour_blocks(rgb):
    """The 8-byte colour blocks of an (h, w, 3) picture, in rows of blocks: always four colours."""
    h, w = rgb.shape[:2]
    px = rgb.astype(np.float32).reshape(h // 4, 4, w // 4, 4, 3).swapaxes(1, 2).reshape(-1, 16, 3)
    n = np.arange(len(px))
    mean = px.mean(1, keepdims=True)
    cov = np.einsum("nic,nid->ncd", px - mean, px - mean)
    axis = np.linalg.eigh(cov)[1][:, :, -1]
    t = np.einsum("nic,nc->ni", px - mean, axis)
    starts = [(px[n, t.argmin(1)], px[n, t.argmax(1)])]
    d = ((px[:, :, None] - px[:, None]) ** 2).sum(-1).reshape(len(px), -1).argmax(1)
    starts.append((px[n, d // 16], px[n, d % 16]))
    # The main direction a third in from each side: a lone odd pixel does not pull the ends.
    order = np.argsort(t, 1)
    starts.append((px[n[:, None], order[:, 1:4]].mean(1), px[n[:, None], order[:, 12:15]].mean(1)))
    best_err = np.full(len(px), np.inf, np.float32)
    best0 = np.zeros(len(px), np.uint32)
    best1 = np.zeros(len(px), np.uint32)
    for e0, e1 in starts:
        for _ in range(5):
            q0, q1 = _to565(e0), _to565(e1)
            idx, err = _fit(px, q0, q1)
            better = err < best_err
            best_err[better], best0[better], best1[better] = err[better], q0[better], q1[better]
            e0, e1 = _refine(px, idx)
    # Four colours only with the first end above the second (equal ones: every index the first).
    lo, hi = np.minimum(best0, best1), np.maximum(best0, best1)
    idx, _ = _fit(px, hi, lo)
    idx[hi == lo] = 0
    bits = (idx.astype(np.uint32) << (2 * np.arange(16, dtype=np.uint32))).sum(1).astype(np.uint32)
    out = np.empty((len(px), 2), "<u4")
    out[:, 0] = hi | (lo << 16)
    out[:, 1] = bits
    return out


def decode(blocks, w, h):
    """The picture (h, w, 3) of colour_blocks' blocks."""
    e0, e1 = blocks[:, 0] & 0xFFFF, blocks[:, 0] >> 16
    pal = np.einsum("kj,njc->nkc", _W, np.stack([_from565(e0), _from565(e1)], 1))
    idx = (blocks[:, 1:2] >> (2 * np.arange(16, dtype=np.uint32))) & 3
    px = np.take_along_axis(pal, idx[..., None].astype(np.int64), 1)
    return px.reshape(h // 4, w // 4, 4, 4, 3).swapaxes(1, 2).reshape(h, w, 3)
