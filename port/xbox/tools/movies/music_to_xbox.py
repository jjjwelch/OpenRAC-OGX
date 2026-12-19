#!/usr/bin/env python3
"""The game's music (VAG streams: mono PS2 ADPCM) as Xbox ADPCM for the Xbox's sound chip.

    music_to_xbox.py <iso_data/rac1> <out dir>

Each music file the sector map names (lumps/**/music/NNN.bin) becomes <out>/<first sector>.xad:
'XADP', the rate, the channels (1), the frames (u32 each, little-endian), then Xbox ADPCM blocks
(36 bytes, 64 samples). The game asks for music by sector; the Xbox plays these on a hardware voice
(xbox/platform/music_xbox.c). The game's own data: keep it off GitHub.
"""
import os, struct, subprocess, sys
here = os.path.dirname(os.path.abspath(__file__))
src, out = sys.argv[1], sys.argv[2]
os.makedirs(out, exist_ok=True)
done = 0
for line in open(os.path.join(src, 'sectors.tsv')):
    if line.startswith('#'):
        continue
    first, count, size, name = line.rstrip('\n').split('\t')
    if '/music/' not in name:
        continue
    raw, adp = '/tmp/music.raw', '/tmp/music.adp'
    r = subprocess.run([os.path.join(here, 'vag_pcm'), os.path.join(src, name), raw], capture_output=True, text=True)
    if r.returncode != 0:
        print('skipped', name, r.stderr.strip()); continue
    rate, frames = map(int, r.stdout.split())
    subprocess.run([os.path.join(here, 'xbox_adpcm'), '1', raw, adp], check=True)
    with open(os.path.join(out, f'{first}.xad'), 'wb') as f:
        f.write(b'XADP' + struct.pack('<III', rate, 1, frames) + open(adp, 'rb').read())
    done += 1
print(done, 'music files')
