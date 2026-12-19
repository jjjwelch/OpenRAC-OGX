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
