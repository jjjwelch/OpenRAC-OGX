# libxmv (from Team-Resurgent/RXDK-Libs)

The WMV8 decoding kernel of RXDK's libxmv (libs/libxmv at d8226926, 18 Dec 2026), GPL-3.0-or-later
with Microsoft XDK portions as its LICENSE.md says, for the Xbox's XMV movies
(xbox/platform/xmv_movie.c streams them; RXDK's own player, xmvplay.c, reads a whole file into
memory and is left out, as is decoder/decoder.c, which RXDK's build leaves out too).

Changes: decoder/decoder.c's `..\inc\xmvformat.h` include written with a forward slash; inc/xdbg.h
is the port's stand-in for RXDK's internal header (empty release-build checks).
