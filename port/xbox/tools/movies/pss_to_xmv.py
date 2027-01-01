#!/usr/bin/env python3
"""Converts the game's PSS movies (MPEG-2 video, PS2 audio) to XMV for the original Xbox.

An XMV here is what the RXDK's libxmv reads (libs/libxmv/src/xmvdemux.c): WMV8 ("wmv2") video and
Xbox ADPCM sound (IMA ADPCM, 36 bytes a channel a block), in fixed 128 KB packets like Microsoft's
encoder wrote (the RXDK sample test.xmv). The picture is encoded by ffmpeg; the sound comes from the
port's own PSS reader (pss_audio, built against port/media), since ffmpeg does not read PS2 audio.

    pss_to_xmv.py in.pss out.xmv [--bitrate 5000k] [--qmin 3] [--sharpen 0.5] [--pss-audio ./pss_audio]

The files made are the game's own data: keep them off GitHub like the level files.
"""
import argparse
import os
import struct
import subprocess
import sys
import tempfile

PACKET = 128 * 1024           # every packet this size (the sample's), padded with zeros
HEADER = 36 + 12              # the file header with one audio track
WAVE_FORMAT_XBOX_ADPCM = 0x0069
RATE = 48000                  # pss_audio's output
CHANNELS = 2
BLOCK = 36 * CHANNELS         # bytes of an ADPCM block (64 samples a channel)
SAMPLES_PER_BLOCK = 64


def run(cmd):
    r = subprocess.run(cmd, capture_output=True)
    if r.returncode != 0:
        sys.exit(f"{' '.join(cmd)}\n{r.stderr.decode(errors='replace')}")
    return r


def avi_video(path):
    """The WMV2 extradata and the frames, in order, from ffmpeg's AVI."""
    d = open(path, 'rb').read()
    extradata, frames, fps = b'', [], None

    def walk(off, end):
        nonlocal extradata, fps
        while off + 8 <= end:
            cid, size = d[off:off + 4], struct.unpack_from('<I', d, off + 4)[0]
            body = off + 8
            if cid in (b'RIFF', b'LIST'):
                walk(body + 4, body + size)
            elif cid == b'strh' and d[body:body + 4] == b'vids':
                scale, rate = struct.unpack_from('<II', d, body + 20)
                fps = rate / scale
            elif cid == b'strf' and not extradata and size > 40:
                extradata = d[body + 40:body + size]
            elif cid[2:4] in (b'dc', b'db') and cid[:2] == b'00':
                frames.append(d[body:body + size])
            off = body + size + (size & 1)

    walk(0, len(d))
    return extradata, frames, fps


def wav_data(path):
    d = open(path, 'rb').read()
    off = 12
    while off + 8 <= len(d):
        cid, size = d[off:off + 4], struct.unpack_from('<I', d, off + 4)[0]
        if cid == b'data':
            return d[off + 8:off + 8 + size]
        off += 8 + size + (size & 1)
    return b''


def xmv_extradata(std):
    """ffmpeg's WMV2 extradata (the standard layout: 5 bits frame rate, 11 bits bit rate, then the
    mspel, loop filter, abt, j_type, top-left MV and per-MB RL flags and 3 bits of slice code, read
    from the top) as XMV keeps it: a little-endian dword with mspel in bit 0, then loop filter, abt,
    j_type, top-left MV, per-MB RL, and the slice code in bits 6-8 (libxmv wmv2dec.c; ffmpeg's XMV
    demuxer converts back). Copying the bytes as they were made every P frame decode wrong."""
    v = int.from_bytes(std, 'big')
    flags = [(v >> (31 - 16 - k)) & 1 for k in range(6)]  # after 5 + 11 bits
    code = (v >> (31 - 22 - 2)) & 7
    out = sum(f << k for k, f in enumerate(flags)) | (code << 6)
    return struct.pack('<I', out)


def swap_dwords(b):
    """The frame as XMV keeps it: the bitstream padded to dwords, each dword byte-reversed."""
    b = b + b'\0' * (-len(b) % 4)
    out = bytearray(len(b))
    out[0::4], out[1::4], out[2::4], out[3::4] = b[3::4], b[2::4], b[1::4], b[0::4]
    return bytes(out)


def convert(src, dst, bitrate, pss_audio, qmin=3, sharpen=0.5):
    with tempfile.TemporaryDirectory() as tmp:
        avi, raw, wav = (os.path.join(tmp, n) for n in ('v.avi', 'a.raw', 'a.wav'))
        run(['ffmpeg', '-v', 'error', '-y', '-f', 'mpeg', '-i', src, '-an', '-c:v', 'wmv2',
             *(['-vf', f'cas={sharpen}'] if sharpen > 0 else []),
             '-b:v', bitrate, '-maxrate', '8000k', '-bufsize', '4000k', '-qmin', str(qmin), '-mbd', 'rd',
             '-trellis', '2', '-cmp', '2', '-subcmp', '2', '-g', '60', '-f', 'avi', avi])
        extradata, frames, fps = avi_video(avi)
        if len(extradata) != 4 or not frames or not fps:
            sys.exit(f"{src}: unexpected video from ffmpeg ({len(extradata)} bytes extradata, {len(frames)} frames)")

        run([pss_audio, src, raw])
        audio = b''
        if os.path.getsize(raw) > 0:
            run([os.path.join(os.path.dirname(os.path.abspath(__file__)), 'xbox_adpcm'), str(CHANNELS), raw, wav])
            audio = open(wav, 'rb').read()
            audio = audio[:len(audio) - len(audio) % BLOCK]
    out = pack(extradata, frames, fps, audio, 512, 416, src)
    open(dst, 'wb').write(out)
    return len(frames), fps, len(audio) and len(audio) // BLOCK * SAMPLES_PER_BLOCK / RATE, len(out)


def pack(extradata, frames, fps, audio, width, height, src):
    """The XMV: WMV2 frames and ADPCM blocks in fixed packets."""
    audio = audio[:len(audio) - len(audio) % BLOCK]
    # No sound: a silent track all the same (ADPCM of zeros), so every movie has the same layout.
    blocks_needed = int(len(frames) / fps * RATE / SAMPLES_PER_BLOCK) + 1
    if not audio:
        silent = (b'\0\0\0\0' * CHANNELS) + b'\0' * (BLOCK - 4 * CHANNELS)
        audio = silent * blocks_needed

    # Frame times (ms, cumulative rounding) and each frame's share of the audio blocks.
    times = [round(i * 1000 / fps) for i in range(len(frames) + 1)]
    # (Sound past the last frame would all go with that one, and not fit its packet.)
    total_blocks = min(len(audio) // BLOCK, int(times[-1] / 1000 * RATE / SAMPLES_PER_BLOCK) + 1)

    def blocks_by(frame):  # audio blocks due by the start of `frame`
        if frame >= len(frames):
            return total_blocks
        return min(total_blocks, int(times[frame] / 1000 * RATE / SAMPLES_PER_BLOCK))

    packets = []
    i = 0
    while i < len(frames):
        first = i == 0
        room = PACKET - (HEADER if first else 0) - 16 - (4 if first else 0)
        start = i
        used = 0
        while i < len(frames) and i - start < 255:
            body = len(frames[i]) + (-len(frames[i]) % 4)
            a = (blocks_by(i + 1) - blocks_by(start)) * BLOCK
            if used + 4 + body + a > room and i > start:
                break
            used += 4 + body
            i += 1
        a0, a1 = blocks_by(start), blocks_by(i)
        video = bytearray(xmv_extradata(extradata) if first else b'')
        for k in range(start, i):
            body = swap_dwords(frames[k])
            if len(body) < 4:
                body = b'\0' * 4
            ts = 0 if k == 0 else times[k] - times[k - 1]
            video += struct.pack('<I', (len(body) // 4 - 1) | (ts << 17))
            video += body
        packets.append((bytes(video), i - start, first, audio[a0 * BLOCK:a1 * BLOCK]))

    out = bytearray()
    duration = times[-1]
    out += struct.pack('<IIII', PACKET, PACKET, PACKET, 0x58626F78)  # 'xobX'
    out += struct.pack('<IIII', 1, width, height, duration)
    out += struct.pack('<HH', 1, 0)
    out += struct.pack('<HHIHH', WAVE_FORMAT_XBOX_ADPCM, CHANNELS, RATE, 4, 0)
    for n, (video, count, first, a) in enumerate(packets):
        last = n == len(packets) - 1
        vid = (len(video) + 4) | ((count & 0xFF) << 23) | (0x80000000 if first else 0)
        pkt = struct.pack('<III', 0 if last else PACKET, vid, 0) + struct.pack('<I', len(a)) + video + a
        size = PACKET - (HEADER if n == 0 else 0)
        if len(pkt) > size:
            sys.exit(f"{src}: packet {n} is {len(pkt)} bytes, more than {size}")
        out += pkt + b'\0' * (size - len(pkt))
    # A short last packet is fine for the reader; keep it whole anyway (sector-friendly).
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('src')
    ap.add_argument('dst')
    ap.add_argument('--bitrate', default='5000k', help='at most; plain scenes take less')
    ap.add_argument('--qmin', type=int, default=3, help='the finest step a frame may take')
    ap.add_argument('--sharpen', type=float, default=0.5,
                    help="0 to 1, against the softening of the 512 lines' stretch over the screen (ffmpeg's cas)")
    ap.add_argument('--pss-audio', default=os.path.join(os.path.dirname(os.path.abspath(__file__)), 'pss_audio'))
    a = ap.parse_args()
    frames, fps, seconds, size = convert(a.src, a.dst, a.bitrate, a.pss_audio, a.qmin, a.sharpen)
    print(f"{a.dst}: {frames} frames at {fps:g} fps, {seconds:.1f} s of sound, {size // 1024} KB")


if __name__ == '__main__':
    main()
