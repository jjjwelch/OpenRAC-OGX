# The original Xbox build (OpenRAC-OGX)

Ratchet & Clank (PAL v2.00, `SCES_509.16`) on the original Xbox, built from OpenRAC's port: the
same hostgen C, runtime and library replacements as the PC build, with an Xbox platform layer and a
Direct3D 8 renderer in place of SDL3 and OpenGL/Vulkan. Branch: `xbox-port`.

Target: a modded Xbox with **128 MB** RAM; video follows the console's setting (50 Hz on PAL,
60 Hz otherwise). Toolchain: Team-Resurgent's RXDK (clang/lld fork, `i686-pc-windows-gnu`,
`-march=pentium3`, RXDK SDK); the known-good build recipe is
[jjjwelch/rxdk-hello](https://github.com/jjjwelch/rxdk-hello).

Game data comes from the player's own disc, as for the PC build; nothing from it is committed.

## Status (2026-12-13)

| Part | State |
|---|---|
| hostgen for rac1-pal | runs unchanged: 383 units, 6,043 functions translated (127 from assembly), 1 stub, 350 without C (library code `game/common` replaces), ~100 s |
| hostgen's C for Xbox | **all 397 files compile** with RXDK clang `-O2` (`port/xbox/tools/compile_gen.sh`); 6.3 MB code + 1.1 MB data for the whole game, every level included |
| `game/rac1/host`, `game/rac1-pal/host` | all 66 files compile |
| `runtime/`, `game/common/lib`, `common/` | syntax check: 7 errors left, all OS-specific (crash backtraces, memory reservation, memory-card folders, process/system info) |
| `audio/`, `assets/`, `renderer/`, `platform/` | not tried yet; `platform/` (SDL3) and the renderer (OpenGL 4.1/Vulkan) are replaced for Xbox |

### What needed changing so far

- **`__int128`**: x86-32 has none. `port/xbox/include/openrac_xbox_compat.h`, force-included in
  every Xbox compile, maps it to `_BitInt(128)` (16 bytes, arithmetic inline, no helper calls).
  No upstream file changes.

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

## Reproduce

```sh
python3 tools/sources.py apply rac1/pal          # after: git submodule update --init games/rac1/decomp
python3 tools/openrac.py setup rac1/pal          # with the disc image in baserom/
python3 port/tools/hostgen/hostgen.py --game port/game/rac1-pal/hostgen.json \
    --source games/rac1/decomp --out build/hostgen/rac1-pal
RXDK_LLVM=<xbox-linux-x64> RXDK_SDK=<rxdk sdk> \
    port/xbox/tools/compile_gen.sh build/hostgen/rac1-pal build/xbox/rac1-pal
```

## Next

1. Xbox branches for the seven OS-specific errors; memory map with base 0x08000000.
2. Trial-compile `audio/`, `assets/`, `renderer/`; decide what the first Xbox build leaves out.
3. Link: hostgen objects + runtime + game/common + stub platform into one XBE, and read the list
   of unresolved symbols.
4. Boot on hardware to the game's main loop with no drawing (log over the debug channel).
5. Direct3D 8 renderer, sound, pads.
