# The original Xbox build (OpenRAC-OGX)

Ratchet & Clank (PAL v2.00, `SCES_509.16`) on the original Xbox, built from OpenRAC's port: the
same hostgen C, runtime and library replacements as the PC build, with an Xbox platform layer and a
Direct3D 8 renderer in place of SDL3 and OpenGL/Vulkan. Branch: `xbox-port`.

Target: a stock Xbox with **64 MB** RAM, and a modded Xbox with **128 MB**. Video follows the
console's setting (50 Hz on PAL, 60 Hz otherwise). Toolchain: Team-Resurgent's RXDK (clang/lld
fork, `i686-pc-windows-gnu`, `-march=pentium3`, RXDK SDK); the known-good build recipe is
[jjjwelch/rxdk-hello](https://github.com/jjjwelch/rxdk-hello).

Game data comes from the player's own disc, as for the PC build; nothing from it is committed.

## Status (2026-12-13)

| Part | State |
|---|---|
| hostgen for rac1-pal | runs unchanged: 383 units, 6,043 functions translated (127 from assembly), 1 stub, 350 without C (library code `game/common` replaces), ~100 s |
| Xbox build (`port/xbox/tools/build_xbox.py`) | **compiles all 621 files and links one XBE**: the headless program (no window, no renderer), 18.9 MB, image 0x10000-0x1265000 |
| On hardware (`boot11`, 128 MB console) | **boots, runs the menus and plays level 0 at 60 fps** (headless: no picture yet); controller input works; saves in U:, settings/logs in T:; **44 MB free in level 0** (7 MB before the memory work) |
| Picture (`boot12`) | **the game's 2D path drawn with Direct3D 8**: title, menus, dialogs, text, HUD, fades (`xbox/gfx`, below). The 3D world (VU1 microcode) is not drawn yet. Sound: not yet |
| Memory | level loads decompress straight into game memory (no large transient buffers); the port's regions (32 MB, ~20 KB used) are committed on first touch by the fault handler; decoded sounds kept 16-bit; the sector map keeps relative names; a failed allocation logs its size and caller. Left on the heap if more is needed: the level program copies (3.5 MB), a whole decoded music track (2.5 MB), bank files kept for snapshots (1.7 MB) |

The graphics chip can be given contiguous memory only from the first 64 MB. On 128 MB the game's
32 MB of RAM is placed above that, and the caches that used to grow until about 4 MB was left
now stop at 20 triangle-list chunks (2.5 MB) and 96 command-block pieces (6 MB). On a stock
64 MB console that high placement does not exist: the search for it is skipped (it used to hold
almost every free page, which is what ran a stock machine out of memory before the first movie),
the 32 MB is placed in the top half of the 64 MB so the bottom stays free for the chip, and the
caches stop at 12 list chunks and 48 block pieces.

### What the Xbox build changes

- **`__int128`**: x86-32 has none; `port/xbox/include/openrac_xbox_compat.h` (force-included) maps
  it to `_BitInt(128)`.
- **`_WIN32` is undefined** for OpenRAC's code: it takes neither desktop-Windows paths nor POSIX
  ones without asking for `OPENRAC_XBOX`.
- **Game memory** (`runtime/memory.cpp`, `OPENRAC_XBOX`): base 0x08000000; main RAM is physically
  contiguous and mapped with large pages at its cached and uncached aliases. `GUEST_PORT` moves to 0x5C000000
  (`guest.h`), below 2 GB - base.
- **Replaced for Xbox** (`port/xbox/`): `runtime/crash.cpp`, `common/process.cpp`,
  `common/system_info.cpp`, `game/common/mod_library.cpp` and `mod_scripts.cpp` (no library or
  script mods; no Luau), `<execinfo.h>`, `<dlfcn.h>`.
- **Small upstream edits, guarded**: `common/log.cpp` sends lines to the on-screen console;
  `game/common/program/tools.cpp` skips its POSIX stuck-run watchdog.
- **Entry point** (`port/xbox/platform/xbox_main.cpp`): XAPI calls `main()` with no arguments; it
  runs the port's main (compiled as `openrac_main`) with `--data D:\data`.
- **On-screen console** (`port/xbox/platform/console.c`): the log on the TV; on exit or crash it
  keeps the reason up until BACK or START.

## Memory

hostgen's C addresses game memory as `G(addr)` = base + console address (`runtime/include/openrac/guest.h`).
On a PC the base is a 4 GB reservation; the Xbox has a 2 GB user address space, so the Xbox build
reserves only the regions the game uses, at base + their console addresses, and moves the port's
own regions (`GUEST_PORT` at 0xE0000000 and friends) to addresses that fit.

Measured on the user's console with `memprobe` (OpenRAC1-OGX `port/probes/memprobe`):

| Request | Result |
|---|---|
| fixed 0x00100000 + 31 MB (identity-mapped EE RAM) | **fails**: low addresses are already in use when `main` runs, so the base cannot be 0 |
| fixed 0x70000000 + 16 KB, 0x10000000 + 64 KB, 0x12000000 + 8 KB | ok |
| fixed 0x04000000 + 16 MB, and running code placed there | ok |
| RAM | 128 MB, 110 MB free at start |
| video standard | NTSC-M (60 Hz) on this console |

So the Xbox build uses a non-zero base (planned 0x08000000: RAM 0x08000000–0x0A000000,
registers 0x18000000, scratchpad 0x78000000), all below the 0x80000000 kernel boundary.
The PS2 RAM's uncached aliases (0x20000000, 0x30000000) must reach the same pages: through
`G()` masking or a second mapping, to be decided with the runtime's `memory.cpp`.

## Layout

```
port/xbox/
  include/openrac_xbox_compat.h   force-included compiler compatibility
  tools/compile_gen.sh            compile hostgen's C for Xbox, one object per unit
  tools/trial_compile.sh          syntax-check any port sources for Xbox
```

Planned: `port/xbox/platform/` (entry point, video modes, XInput, DirectSound, HDD files, timing),
`port/xbox/renderer/` (Direct3D 8 backend), and Xbox branches in `runtime/memory.cpp`,
`runtime/crash.cpp`, `common/crash.cpp`, `common/process.cpp`, `common/system_info.cpp`,
`game/common/lib/mc.c`.

## A 32-bit stand-in on Linux

OpenRAC's PC code had only ever run 64-bit. A 32-bit Linux build with the Xbox's instruction set
reproduces the Xbox's 32-bit bugs where gdb can find them (the first: calls through a code address
handed floats from the integers' place, because the register thunks were off on 32-bit x86):

```sh
sudo apt install g++-multilib
F="-m32 -march=pentium3 -mfpmath=sse -include $PWD/port/xbox/include/openrac_xbox_compat.h"
cmake -S port -B port/build/headless32 -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DOPENRAC_PORT_WINDOW=OFF -DOPENRAC_ALLOW_32BIT=ON -DOPENRAC_ENHANCED_RENDERING=OFF \
    -DOPENRAC_BAKE_LZ4=OFF -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
    "-DCMAKE_C_FLAGS=$F" "-DCMAKE_CXX_FLAGS=$F" -DCMAKE_EXE_LINKER_FLAGS=-m32
ninja -C port/build/headless32 openrac-rac1-pal
OPENRAC_DIRECT=1 port/build/headless32/openrac-rac1-pal --data <data> --no-card --level 1 --frames 4000
```

It maps game memory at 0x10000000 region by region (no 4 GB reservation), with the main RAM's
aliases, and plays level 1 as the 64-bit build does.

## The player's files on the console

As every Xbox title: each of the player's saves is a save game of its own, "Save 1" to "Save 5", in U:
(E:\UDATA\<title id>), which the dashboard lists with its own picture and can copy or delete alone;
settings, logs, crash reports and the game's own save folder with its empty slots (T:\memcard) are in
T: (E:\TDATA\<title id>). A slot becomes a save game when a game is first saved in it. The single
"Memory Card" save game of earlier builds is split at the first start, and a copy of it stays in
T:\memcard_before (`port/xbox/platform/storage.c`).

The pictures come from `build/xbox/icon/save0.png` to `save4.png`, yours to supply (they are not in
the repository); without them the dashboard shows the title's own. The title ID is 0x4F524331 (`build_xbox.py`).

## The shine of metal and glass

`data\xbox\shine.bin`, one file for every level beside the `level_NN.xlv` files, made from your disc with
`python3 port/xbox/tools/make_shine.py DISC.iso OUT/shine.bin`. Without it metal and glass are drawn
without their shine.

## Data on the console

```
<folder>\default.xbe
<folder>\data\iso_data\rac1\{SCES_509.16, SYSTEM.CNF, IOPRP243.IMG, sectors.tsv, buildinfo.json, lumps\}
```

Made with `python3 tools/extractor.py <your disc>.iso -g rac1 --proj-path out --extract` (about
4 GB of lumps, at most 669 files in one folder, well inside FATX's limits). The port reads the disc
through `sectors.tsv`, so `disc.iso` is not copied.

## Reproduce

```sh
python3 tools/sources.py apply rac1/pal          # after: git submodule update --init games/rac1/decomp
python3 tools/openrac.py setup rac1/pal          # with the disc image in baserom/
python3 port/tools/hostgen/hostgen.py --game port/game/rac1-pal/hostgen.json \
    --source games/rac1/decomp --out build/hostgen/rac1-pal
# the files CMake generates (build info, the fixes table): a headless configure, then one target
cmake --preset headless -DOPENRAC_ENHANCED_RENDERING=OFF -DOPENRAC_BAKE_LZ4=OFF   # in port/
ninja -C port/build/headless openrac_build_info
RXDK_LLVM=<xbox-linux-x64> RXDK_SDK=<rxdk sdk> RXDK_TOOLS=<rxdk tools> \
    python3 port/xbox/tools/build_xbox.py          # build/xbox/rac1-pal/default.xbe
```

The two enhanced-rendering switches only skip dependencies the Xbox never uses (Compressonator,
LZ4); they are needed where those archives cannot be downloaded.

## Next

1. Xbox branches for the seven OS-specific errors; memory map with base 0x08000000.
2. Trial-compile `audio/`, `assets/`, `renderer/`; decide what the first Xbox build leaves out.
3. Link: hostgen objects + runtime + game/common + stub platform into one XBE, and read the list
   of unresolved symbols.
4. Boot on hardware to the game's main loop with no drawing (log over the debug channel).
5. Direct3D 8 renderer, sound, pads.

## The picture (xbox/gfx, xbox/platform/gs_d3d.c)

The Xbox draws what the game sends the PS2's GS, translated:

- `xbox/gfx/gs_view.{h,cpp}`: each frame, at `openrac_game_dma_send` to VIF1, the DMA chain is
  walked (tags, VIF codes with UNPACK sizes by the write cycle, DIRECT data at qword boundaries)
  and its GIF data (PACKED, REGLIST, IMAGE) run against a model of the chip's registers and its
  4 MB of memory (texture uploads in the chip's block layout, `renderer/textures/texture.h`).
  Primitives become a draw list in frame-buffer pixels. Textures are read back by TEX0 as RGBA8
  (alpha doubled), cached by page generation, with up to 8 versions per address found again by
  their texels (a font uploaded three times a frame keeps three ids).
- Targets: full-width frame buffers are the screen; narrower ones (the menu's 128-wide panels)
  are off-screen targets, sampled when a texture has their address. Draws that sample a full-width
  frame buffer (the copy of the draw buffer into the display) are left out.
- `xbox/platform/gs_d3d.c`: the render thread draws the newest frame (mailbox in
  `openrac/xbox_gs.h`) with fixed-function Direct3D 8: MODULATE2X, the chip's blend as factors,
  alpha test at AREF x 2, Xbox scissors, linear render-target textures for the panels, 512 x 448
  stretched to 640 x 480. The log shows over the picture for 8 s after a warning or error, or when
  both thumbsticks are clicked.
- Linux check: `cmake -S port -B port/build/headless32 -DOPENRAC_ALLOW_32BIT=ON -DOPENRAC_GS_VIEW=ON`
  builds the same translation into the 32-bit stand-in; `OPENRAC_GSVIEW_DUMP=600,1500` writes
  those frames to `/tmp/gsview_<frame>.ppm` through a software rasteriser (`gs_soft.cpp`).
