#!/usr/bin/env python3
"""Converts one of the HD collection's movies (Bink, 1008 x 720 at 30 a second) to XMV for the Xbox at
the whole of its 640 x 480 picture, with the PS2 movie's own sound.

    bik_to_xmv.py in.bik same_movie.pss out.xmv [--bitrate 4500k] [--splice]

The two are the same movie frame for frame, but the HD ones are not of one brightness: some are half
as bright as the PS2's, one is brighter. Each is brought to the PS2's by a curve worked out from the
pictures of both. --splice: the PS2 movie starts before the HD one does (the logos, whose first cards the
HD collection leaves out); what it has before goes first, from the PS2's.

Both are the game's own data, and so is what comes out: keep them off GitHub.
"""
import argparse
import os
import re
import subprocess
import tempfile

import numpy as np

import pss_to_xmv as xmv

W, H, FPS = 640, 480, 30
KNOTS = (0, 8, 16, 32, 48, 64, 96, 128, 160, 192, 224, 255)


def length(args):
    out = subprocess.run(['ffmpeg', '-hide_banner', *args, '-map', '0:v:0', '-f', 'null', '-progress', '-', '-'],
                         capture_output=True, text=True).stdout
    return int([l for l in out.splitlines() if l.startswith('frame=')][-1][6:])


def small(args, start=0.0):
    raw = subprocess.run(['ffmpeg', '-v', 'error', *args, '-vf', f'trim=start={start},setpts=PTS-STARTPTS,fps=2,'
                          'scale=96:72:flags=area,format=gray', '-f', 'rawvideo', '-'], capture_output=True).stdout
    return np.frombuffer(raw, np.uint8).reshape(-1, 72 * 96).astype(np.float32)


def curve(hd, ps2):
    """The PS2's brightness for the HD's, at the knots there are enough pixels for; between 0 and 255."""
    n = min(len(hd), len(ps2))
    x, y = hd[:n].ravel(), ps2[:n].ravel()
    points = []
    for k in KNOTS:
        near = np.abs(x - k) <= max(2, k / 20)
        if near.sum() >= 400:
            points.append([float(k), float(np.median(y[near]))])
    if len(points) < 3:
        return None
    for a, b in zip(points, points[1:]):  # never downwards
        b[1] = max(b[1], a[1] + 1)
    # Past the ends, as the nearest knot has it.
    if points[0][0] > 0:
        points.insert(0, [0.0, max(0.0, points[0][1] - points[0][0])])
    if points[-1][0] < 255:
        k, v = points[-1]
        points.append([255.0, min(255.0, 255.0 * max(v / k, 0.9) if k else 255.0)])
        points[-1][1] = max(points[-1][1], min(255.0, v + 1))
    return [(a / 255, min(b, 255.0) / 255) for a, b in points]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('bik')
    ap.add_argument('pss')
    ap.add_argument('dst')
    ap.add_argument('--bitrate', default='4500k')
    ap.add_argument('--qmin', type=int, default=3)
    ap.add_argument('--splice', action='store_true')
    ap.add_argument('--picture', help="the same movie made 16:9: its picture instead of the HD movie's, whose curve it gets")
    ap.add_argument('--own-sound', action='store_true', help="the HD movie's sound, as loud as the PS2's: for one that runs at a "
                    "slightly other speed (the making-of, half a second apart by its end)")
    ap.add_argument('--pss-audio', default=os.path.join(os.path.dirname(os.path.abspath(__file__)), 'pss_audio'))
    ap.add_argument('--adpcm', default=os.path.join(os.path.dirname(os.path.abspath(__file__)), 'xbox_adpcm'))
    a = ap.parse_args()

    hd_args, ps2_args = ['-i', a.bik], ['-f', 'mpeg', '-i', a.pss]
    before = 0.0
    if a.splice:
        probe = subprocess.run(['ffprobe', '-v', 'error', '-f', 'mpeg', '-show_entries', 'stream=r_frame_rate', '-of', 'csv=p=0', a.pss],
                               capture_output=True, text=True).stdout
        rate = re.search(r'(\d+)/(\d+)', probe)
        before = length(ps2_args) * int(rate[2]) / int(rate[1]) - length(hd_args) / FPS
    c = curve(small(hd_args), small(ps2_args, before))
    tone = "format=rgb48le,curves=all='" + ' '.join(f'{x:.4f}/{y:.4f}' for x, y in c) + "'," if c else ''
    picture = f'[0:v]fps={FPS},scale={W}:{H}:flags=lanczos+accurate_rnd,{tone}format=yuv420p,setsar=1[hd]'
    graph, inputs, out = picture, hd_args, '[hd]'
    if a.picture:
        inputs = ['-i', a.picture]
    if a.splice:
        graph += (f';[1:v]fps={FPS},trim=end={before},scale={W}:{H}:flags=lanczos,format=yuv420p,setsar=1[first]'
                  ';[first][hd]concat=n=2:v=1[all]')
        inputs, out = hd_args + ps2_args, '[all]'

    with tempfile.TemporaryDirectory(dir=os.path.dirname(os.path.abspath(a.dst))) as tmp:
        avi, raw, wav = (os.path.join(tmp, n) for n in ('v.avi', 'a.raw', 'a.wav'))
        xmv.run(['ffmpeg', '-v', 'error', '-y', *inputs, '-an', '-filter_complex', graph, '-map', out, '-c:v', 'wmv2',
                 '-b:v', a.bitrate, '-maxrate', '6000k', '-bufsize', '900k', '-qmin', str(a.qmin), '-mbd', 'rd',
                 '-trellis', '2', '-cmp', '2', '-subcmp', '2', '-g', '60', '-f', 'avi', avi])
        extradata, frames, fps = xmv.avi_video(avi)
        xmv.run([a.pss_audio, a.pss, raw])
        if a.own_sound:
            ps2 = np.fromfile(raw, np.int16).astype(np.float64)
            own = np.frombuffer(subprocess.run(['ffmpeg', '-v', 'error', '-i', a.bik, '-map', '0:a:0', '-ar', str(xmv.RATE), '-ac', '2',
                                                '-f', 's16le', '-'], capture_output=True).stdout, np.int16).astype(np.float64)
            gain = np.sqrt((ps2 ** 2).mean() / (own ** 2).mean())
            np.clip(np.rint(own * gain), -32768, 32767).astype(np.int16).tofile(raw)
            print(f'its own sound, {20 * np.log10(gain):.1f} dB louder')
        audio = b''
        if os.path.getsize(raw) > 0:
            xmv.run([a.adpcm, str(xmv.CHANNELS), raw, wav])
            audio = open(wav, 'rb').read()
    out = xmv.pack(extradata, frames, fps, audio, W, H, a.bik)
    open(a.dst, 'wb').write(out)
    print(f"{os.path.basename(a.dst)} from {os.path.basename(a.bik)}: {len(frames)} frames at {fps:g}, {before:.2f} s of the PS2's first, "
          f"{len(out) // 1024} KB, curve {[(round(x * 255), round(y * 255)) for x, y in c] if c else None}", flush=True)


if __name__ == '__main__':
    main()
