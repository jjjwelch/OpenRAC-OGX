# Movies for the Xbox (XMV)

The game's PSS movies (MPEG-2, PS2 audio) converted to XMV as the RXDK's libxmv reads it
(libs/libxmv/src/xmvdemux.c): WMV8 video (ffmpeg's wmv2, qmin 4: lower steps make DC overflows the
decoder warns about), Xbox ADPCM sound at 48 kHz stereo, fixed 128 KB packets like the RXDK sample.

    gcc -O2 -o xbox_adpcm xbox_adpcm.c
    g++ -m32 -std=c++20 -O2 -I.. ... pss_audio.cpp (port/media and its libraries, see the header)
    python3 pss_to_xmv.py lumps/global/mpeg/001.bin movies/001.xmv
    gcc -I<RXDK-Libs>/libs/libxmv/src walk.c xmvdemux.c -o walk && ./walk movies/001.xmv

Files are named by the movie lump (lumps/global/mpeg/NNN.bin; sectors.tsv maps a disc sector to it)
and go in D:\data\xbox\movies\. They are the game's data: never commit them.

## Music

    g++ -m32 ... vag_pcm.cpp (port/assets/sound and its libraries)
    python3 music_to_xbox.py <iso_data/rac1> music/

Each VAG stream the sector map names (lumps/**/music/NNN.bin) becomes music/<first sector>.xad:
'XADP', rate, channels, frames (u32 LE), then Xbox ADPCM blocks. They go in D:\data\xbox\music\.

Xbox ADPCM is 64 samples a 36-byte block (the header sample and 63 nibbles; the last nibble is not
played: RXDK libdsound imaadpcm.cpp). xbox_adpcm.c wrote 65 before the fix, which ran the sound
1.5% fast against the picture.

## The HD collection's movies

`bik_to_xmv.py` makes the same files from the HD collection's Bink movies at 640 x 480, the whole of the
Xbox's picture, with the PS2 movie's sound and brightness. They go in D:\data\xbox\movies_hd\, which is looked in
first, by the number of the disc's 25-a-second movie: logo_movie 001 (--splice), infobots[1-18] 022-039,
story[0-11] 052-063, help[0-2] 067-069, special[0-3] 075-078 (the last with --own-sound), attract[0-3] 084-087. The disc's other set,
at 30 a second, plays the same ones (game/common/program/movie.cpp, xmv_path_for).

## Movies made 16:9

With the widescreen picture on, D:\data\xbox\movies_wide\NNN.xmv (the same numbers) is played before the
others, over the whole picture: 640 x 480 pixels that hold a 16:9 picture. `wide/` makes them where the movie was filmed
in one of the game's levels: its camera is found from what both show, and the sides the movie lacks are
drawn from the level (`level_view.py`), in the movie's light. `blackwater.py` is the first, 026. The new view goes
where nobody crosses the movie's edge: what the movie cuts off of a character is nowhere to be had.
