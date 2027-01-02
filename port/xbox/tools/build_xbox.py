#!/usr/bin/env python3
"""Build OpenRAC's Ratchet & Clank (PAL) for the original Xbox with RXDK.

    RXDK_LLVM=<xbox-linux-x64> RXDK_SDK=<rxdk sdk> RXDK_TOOLS=<rxdk tools dir> \
        python3 port/xbox/tools/build_xbox.py [--jobs N] [--compile-only]

Inputs (see docs/port/XBOX.md):
  * hostgen's C for rac1-pal in build/hostgen/rac1-pal (port/tools/hostgen)
  * the files CMake generates, from one headless configure in port/build/headless
  * port/xbox/rac1-pal.sources: OpenRAC's own sources, paths under port/

Output: build/xbox/rac1-pal/openrac-rac1-pal.exe and default.xbe. Objects are rebuilt only when
their source or a flag changed (headers are not tracked: --clean after a header change).
"""
import argparse
import concurrent.futures as cf
import hashlib
import json
import os
import re
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
PORT = ROOT / "port"
GEN = ROOT / "build/hostgen/rac1-pal"
GENERATED = PORT / "build/headless/generated"
# How often each block of the code runs, measured in play (tools/block_counts.py): the compiler lays
# the code out for it, what runs often together and fast, the rest small.
COUNTS = PORT / "xbox/rac1-pal.profdata"
OUT = ROOT / "build/xbox/rac1-pal"
# The picture for the XBE's icon, if you have put one there (make_title_image.py); not in git.
ICON = ROOT / "build/xbox/icon/title.png"
# The save games' pictures beside it, save0.png to save4.png (make_save_images.py), as the C file the
# storage takes them from; not in git either.
SAVE_IMAGES = OUT / "save_images.c"

LLVM = Path(os.environ.get("RXDK_LLVM", "/opt/rxdk/llvm/xbox-linux-x64"))
SDK = Path(os.environ.get("RXDK_SDK", Path.home() / ".local/share/rxdk/sdk"))
TOOLS = Path(os.environ.get("RXDK_TOOLS", Path.home() / ".local/share/rxdk/tools"))
CLANG = LLVM / "bin/clang"
RESOURCE = next((LLVM / "lib/clang").glob("*/include"))
BUILTINS = next((LLVM / "lib/clang").glob("*/lib/windows/libclang_rt.builtins-i386.a"))

# RXDK's compile recipe (Rxdk.Engine XboxBuild.ComposeCompileArgs) and OpenRAC's game flags.
# _WIN32 is undefined: OpenRAC's code must take neither its desktop-Windows paths nor assume a
# POSIX system without asking for OPENRAC_XBOX.
COMMON = [
    # Floats in SSE, not x87: single precision as on the EE and the port's other hosts, the
    # game thread's SSE rounding toward zero (openrac_ee_float_mode), and faster.
    "-target", "i686-pc-windows-gnu", "-march=pentium3", "-mfpmath=sse", "-mlong-double-64",
    # Globals are read directly: MinGW's default goes through a pointer to each (.refptr), in case
    # it is another DLL's, and the game's code reads the runtime's all the time.
    "-O2", "-g0", "-fno-auto-import",
    # Each in a section of its own, for the linker to leave out what nothing uses.
    "-ffunction-sections", "-fdata-sections",
    # Not -ffreestanding / -fno-builtin (RXDK's recipe has them): with them every small memcpy
    # (the port reads game memory through 4-byte ones), memset and sqrtf is a call into picolibc's
    # byte-at-a-time routines; the compiler's builtins are what the port is written for.
    "-nostdinc", "-isystem", str(RESOURCE),
    "-include", "picolibc.h", "-include", str(PORT / "xbox/include/openrac_xbox_compat.h"),
    "-fms-extensions", "-fno-stack-protector", "-femulated-tls", "-fno-sanitize=undefined",
    "-D_XBOX", "-DXBOX", "-DOPENRAC_XBOX=1", "-U_WIN32", "-U__MINGW32__", "-U_WIN64",
    "-DOPENRAC_HAS_DISC=1", "-DNDEBUG", "-DOPENRAC_MOBY_POSE=1",
    # The picture: the game's GS packets translated (xbox/gfx, drawn by xbox/platform/gs_d3d.c).
    "-DOPENRAC_GS_VIEW=1",
    "-fno-strict-aliasing", "-fwrapv", "-fsigned-char", "-ffp-contract=off", "-w",
]
INCLUDES = [
    PORT / "xbox/include", PORT, PORT / "runtime/include", PORT / "game/common/include",
    PORT / "game/common", PORT / "game/rac1/host", PORT / "game/rac1-pal/host", GENERATED,
    GEN, ROOT / "sdk/include", SDK / "include",
]
CXX = ["-std=c++23", "-nostdinc++", "-fexceptions", "-frtti", "-I", str(SDK / "include/c++/v1"),
       "-fms-compatibility", "-fms-compatibility-version=19.20", "-D_GNU_SOURCE",
       "-D_LIBCPP_ENABLE_CXX17_REMOVED_AUTO_PTR"]
# No C++ exception passes through the C (common/c_boundary.h stops them where C calls C++): its unwind
# tables were a megabyte.
C = ["-std=gnu11", "-fno-asynchronous-unwind-tables", "-fno-unwind-tables"]
# A build that counts (--count), and one that uses the counts. Static functions go by their file's
# name alone, so that a profile fits a tree anywhere.
COUNT_NAMES = ["-mllvm", "-static-func-full-module-prefix=false"]
COUNT = ["-fprofile-generate", "-mllvm", "-disable-vp=true", "-mllvm", "-enable-name-compression=false",
         *COUNT_NAMES, "-DOPENRAC_COUNT_BLOCKS=1"]
# Per-file extras: the port's main() becomes openrac_main, called by the Xbox entry point.
EXTRA = {"game/common/main.cpp": ["-Dmain=openrac_main"],
         # Replaced by xbox/game/picture_blend.c, which calls it for what it leaves.
         "gen/overlays/shared/vu0_entity_transforms.c": ["-Dfunc_L02_00250C78=func_L02_00250C78__game"],
         # Replaced by xbox/game/glints.c, which calls it for the table's keeping.
         "gen/game/render/drawquad.c": ["-Dfunc_001F9478=func_001F9478__game"],
         # Replaced by xbox/game/fastmath.c.
         "gen/game/math/fastfunc.c": [f"-Dfunc_{a}=func_{a}__game" for a in (
             "001F9EC0", "001F9EE8", "001FA1F8", "001FA218", "001FA238", "001FA540", "001FA8A8")],
         # Replaced by xbox/game/particles.c.
         "gen/game/render/partproc.c": ["-Dfunc_00218A80=func_00218A80__game"],
         # Put off until the sheet is drawn (xbox/game/sheets.c).
         "gen/overlays/shared/span_particle_vu.c": ["-Dfunc_L08_00259040=func_L08_00259040__game"],
         "gen/overlays/shared/particle_type_registry.c": ["-Dfunc_L00_00269BE8=func_L00_00269BE8__game"],
         # (And the caller, in the same file: the name is changed there too.)
         "gen/overlays/shared/follow_camera.c": ["-Dfunc_L00_002EAF50=func_L00_002EAF50__game",
                                                 "-Dfunc_L00_002EB060=func_L00_002EB060__game"],
         "gen/overlays/shared/mission_conditions.c": ["-Dfunc_L00_0024F7E0=func_L00_0024F7E0__game"],
         # The Video page and its widescreen row, and the picture's shape (xbox/game/wide.c).
         "gen/game/ui/pause.c": ["-Dfunc_0021B108=func_0021B108__game", "-Dfunc_00221E60=func_00221E60__game",
             # The Controls page (xbox/game/controls.c) and the Sound page's 5.1 (xbox/game/sound_page.c).
             "-Dfunc_0021DB30=func_0021DB30__game",
             "-Dfunc_0021DE08=func_0021DE08__game"],
         "game/common/program/game_host.cpp": [f"-Dopenrac_{n}=openrac_{n}__host" for n in (
             "game_picture_wider", "game_hud_side", "frame_hud_side", "frame_wide", "frame_picture_band")],
         "gen/game/render/mobyproc.c": ["-Dfunc_0020ED48=func_0020ED48__game"],
         "gen/overlays/shared/pause_menu.c": ["-Dfunc_00213D28=openrac_xbox_menu_box"],
         # Its list of pages is added to by the Controls page (xbox/game/controls.c).
         "game/rac1/host/destinations.c": ["-Dfunc_0021BB90=func_0021BB90__host"],
         # The levels' main loop: ticks that are run and not drawn (xbox/game/level_ticks.c).
         "gen/overlays/shared/level_runtime_and_menus.c": [
             "-Dfunc_L00_00299250=openrac_xbox_level_play", "-Dfunc_L00_0029A300=openrac_xbox_level_scene",
             "-Dfunc_L00_001F91B0=openrac_xbox_level_play_draw", "-Dfunc_001F45F0=openrac_xbox_level_scene_draw"],
         # Platform C that includes <xtl.h> sees the SDK's Windows (and links its device libraries).
         "xbox/platform/console.c": ["-D_WIN32=1"],
         "xbox/platform/pad_xbox.c": ["-D_WIN32=1"],
         "xbox/platform/sampler.c": ["-D_WIN32=1"],
         "xbox/platform/storage.c": ["-D_WIN32=1"],
         "xbox/platform/gs_d3d.c": ["-D_WIN32=1"],
         "xbox/platform/d3d_wait.c": ["-D_WIN32=1"],
         "xbox/platform/pace.c": ["-D_WIN32=1"],
         "xbox/platform/world_d3d.c": ["-D_WIN32=1"],
         "xbox/platform/xmv_movie.c": ["-D_WIN32=1"],
         "xbox/platform/audio_xbox.c": ["-D_WIN32=1"],
         "xbox/platform/music_xbox.c": ["-D_WIN32=1"],
         "xbox/platform/sfx_xbox.c": ["-D_WIN32=1"],
         # The library's memory functions, replaced: their loops must stay loops.
         "xbox/platform/fastmem.c": ["-fno-builtin"]}

# RXDK's libxmv decoder (xbox/third_party/libxmv, GPL-3.0; for the XMV movies): its own headers, the SDK's Windows.
for _f in ["src/xmvcore.c", "src/wmv2_tables.c", "src/wmv2_vlc.c", "src/wmv2dec.c", "src/wmv2_mb.c", "src/wmv2_x8.c",
           "decoder/frontend.c", "decoder/backend.c", "decoder/bits.c", "decoder/huffman.c", "decoder/tables.c"]:
    EXTRA["xbox/third_party/libxmv/" + _f] = ["-D_WIN32=1", "-I", str(PORT / "xbox/third_party/libxmv/decoder"),
                                               "-I", str(PORT / "xbox/third_party/libxmv/src"),
                                               "-I", str(PORT / "xbox/third_party/libxmv/inc")]
# A mod built in (xbox/game/builtin_mods.c): not a library, so nothing of it is exported.
EXTRA["xbox/third_party/ryno-ammo-drops/src/ryno_ammo_drops.c"] = [
    "-Dopenrac_mod_load=ryno_ammo_drops_load", "-Dopenrac_mod_query=ryno_ammo_drops_query", "-D__declspec(x)="]
EXTRA["xbox/platform/xmv_movie.c"] += ["-I", str(PORT / "xbox/third_party/libxmv/decoder"),
                                       "-I", str(PORT / "xbox/third_party/libxmv/src")]

# RXDK's link (Rxdk.Engine XdkLink): libcompat whole first, the device libraries, xapi, the C and
# C++ runtimes, the kernel last, then compiler-rt.
LIBS_WHOLE = ["libcompat.lib"]
LIBS = ["libdsound.lib", "libd3d8.lib", "libxgraphics.lib", "libxapi.lib", "libc.lib", "libcpp.lib", "libkernel.lib"]


def sources():
    own = [line.strip() for line in (PORT / "xbox/rac1-pal.sources").read_text().splitlines()
           if line.strip() and not line.startswith("#")]
    result = [(PORT / s, s) for s in own]
    result += [(GENERATED / n, "generated/" + n) for n in ("build_info.cpp", "openrac_fixes_rac1_pal.cpp")]
    gen = sorted(p for p in GEN.rglob("*.c") if "prep" not in p.relative_to(GEN).parts)
    result += [(p, "gen/" + str(p.relative_to(GEN))) for p in gen]
    return result


def level_of(key):
    """The planet whose own code a source is (L00 to L18), or None."""
    m = re.match(r"gen/overlays/l(\d\d)_", key)
    return f"L{m[1]}" if m else None


def level_header(level):
    """What puts a planet's own code in a section of its name, read when it is first run
    (xbox/platform/console.c, level_code)."""
    at = OUT / f"code_{level}.h"
    text = f'#pragma code_seg("{level}")\n'
    if not at.exists() or at.read_text() != text:
        at.write_text(text)
    return at


def leave_level_code_out(xbe):
    """The planets' sections marked not to be read as the program starts (XBE section flag 2)."""
    d = bytearray(xbe.read_bytes())
    base, count, table = struct.unpack_from("<I", d, 0x104)[0], *struct.unpack_from("<II", d, 0x11C)
    left = 0
    for i in range(count):
        at = table - base + 56 * i
        flags, _, size, _, _, name = struct.unpack_from("<6I", d, at)
        end = d.index(b"\0", name - base)
        if re.fullmatch(rb"L\d\d", bytes(d[name - base:end])):
            struct.pack_into("<I", d, at, flags & ~2)
            left += size
    xbe.write_bytes(d)
    print(f"the planets' own code, read when needed: {left // 1024} KB")


def command(src, key, obj):
    lang = CXX if src.suffix == ".cpp" else C
    inc = [a for d in INCLUDES for a in ("-I", str(d))]
    level = level_of(key)
    own = ["-include", str(level_header(level))] if level else []
    return [str(CLANG), *lang, *COMMON, *inc, *EXTRA.get(key, []), *own, "-c", str(src), "-o", str(obj)]


def up_to_date(obj, src, deps):
    """Whether `obj` is newer than its source and every header the compiler said it read (its .d
    file): a header change rebuilds what includes it (boot18 drew from a stale mailbox layout)."""
    if not deps.exists():
        return False
    built = obj.stat().st_mtime
    if built < src.stat().st_mtime:
        return False
    text = deps.read_text().replace("\\\n", " ")
    for name in text.split(":", 1)[-1].split():
        try:
            if Path(name).stat().st_mtime > built:
                return False
        except OSError:
            return False
    return True


def compile_one(src, key):
    obj = OUT / "objs" / (key.replace("/", "__") + ".o")
    deps = obj.with_suffix(".d")
    cmd = command(src, key, obj) + ["-MMD", "-MF", str(deps)]
    stamp = obj.with_suffix(".cmd")
    digest = hashlib.sha1(" ".join(cmd).encode()).hexdigest()
    if obj.exists() and stamp.exists() and stamp.read_text() == digest and up_to_date(obj, src, deps):
        return obj, None
    obj.parent.mkdir(parents=True, exist_ok=True)
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        return None, f"=== {key}\n{r.stderr}"
    stamp.write_text(digest)
    return obj, None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 2)
    ap.add_argument("--compile-only", action="store_true")
    ap.add_argument("--clean", action="store_true")
    ap.add_argument("--count", action="store_true", help="a build that counts how often each block runs")
    ap.add_argument("--no-counts", action="store_true", help="leave the measured counts out")
    args = ap.parse_args()
    global OUT, SAVE_IMAGES
    if args.count:
        OUT = OUT.with_name("rac1-pal-count")
        SAVE_IMAGES = OUT / "save_images.c"
        COMMON.extend(COUNT)
    elif COUNTS.exists() and not args.no_counts:
        # The digest in a name of its own: new counts rebuild everything.
        # What never ran in the measured play is made small.
        COMMON.extend([f"-fprofile-use={COUNTS}", *COUNT_NAMES, "-mllvm", "-pgo-cold-func-opt=optsize",
                       f"-DOPENRAC_COUNTS_{hashlib.sha1(COUNTS.read_bytes()).hexdigest()[:12]}=1"])

    if args.clean and (OUT / "objs").exists():
        for p in (OUT / "objs").iterdir():
            p.unlink()
    for need in (GEN / "units.txt", GENERATED / "build_info.cpp"):
        if not need.exists():
            sys.exit(f"missing {need}: run hostgen / the headless configure first (docs/port/XBOX.md)")

    OUT.mkdir(parents=True, exist_ok=True)
    subprocess.run([sys.executable, str(PORT / "xbox/tools/make_save_images.py"), str(ICON.parent), str(SAVE_IMAGES)],
                   check=True)
    srcs = sources() + [(SAVE_IMAGES, "made/save_images.c")]
    objs, errors = [], []
    with cf.ThreadPoolExecutor(args.jobs) as pool:
        for obj, err in pool.map(lambda s: compile_one(*s), srcs):
            (errors.append(err) if err else objs.append(obj))
    print(f"compiled: {len(objs)} ok, {len(errors)} failed (of {len(srcs)})")
    if errors:
        (OUT / "compile_errors.log").write_text("\n".join(errors))
        print(f"errors in {OUT / 'compile_errors.log'}")
        sys.exit(1)
    if args.compile_only:
        return

    # C++ exceptions: RXDK's .eh_frame markers, one before every other object and one after.
    marks = []
    for name in ("eh_frame_begin", "eh_frame_end"):
        o = OUT / "objs" / f"{name}.o"
        r = subprocess.run([str(CLANG), "-target", "i686-pc-windows-gnu", "-march=pentium3", "-c",
                            str(PORT / f"xbox/runtime/{name}.S"), "-o", str(o)], capture_output=True, text=True)
        if r.returncode != 0:
            sys.exit(r.stderr)
        marks.append(o)
    objs = [marks[0], *objs]

    exe = OUT / "openrac-rac1-pal.exe"
    lib = SDK / "lib"
    rsp = OUT / "link.rsp"
    rsp.write_text("\n".join(f'"{o}"' for o in objs))
    link = [str(CLANG), f"@{rsp}",
            "-Wl,--whole-archive", *[str(lib / l) for l in LIBS_WHOLE], "-Wl,--no-whole-archive",
            *[str(lib / l) for l in LIBS], str(BUILTINS), str(marks[1]),
            "-target", "i686-pc-windows-gnu", "-march=pentium3", "-nostdlib", "-nostartfiles",
            "-Wl,--image-base=0x10000", "-fuse-ld=lld", "-e", "XapiTitleStartup",
            "-Wl,--stack,0x100000", "-Wl,--gc-sections",
            # exit on the Xbox spins forever (RXDK's _exit): OpenRAC's calls go to the platform's
            # __wrap_exit, which keeps the reason on screen (xbox/platform/xbox_main.cpp).
            "-Wl,--wrap=exit", f"-Wl,-Map={exe.with_suffix('.map')}", "-o", str(exe)]
    r = subprocess.run(link, capture_output=True, text=True)
    (OUT / "link.log").write_text(r.stdout + r.stderr)
    if r.returncode != 0:
        undefined = sorted({l.split("undefined symbol: ", 1)[1].strip()
                            for l in r.stderr.splitlines() if "undefined symbol: " in l})
        (OUT / "undefined.txt").write_text("\n".join(undefined) + "\n")
        print(f"link failed: {len(undefined)} undefined symbols (build/xbox/rac1-pal/undefined.txt), "
              f"log in link.log")
        sys.exit(1)
    print(f"linked {exe} ({exe.stat().st_size // 1024} KB)")

    ib = OUT / "imagebuild.json"
    options = {"stackSize": 0x100000, "debug": False, "noLogo": True, "noLibWarn": True}
    if ICON.exists():
        title = OUT / "titleimage.xbx"
        subprocess.run([sys.executable, str(PORT / "xbox/tools/make_title_image.py"), str(ICON), str(title)],
                       check=True)
        options["titleImage"] = str(title)
    ib.write_text(json.dumps(options))
    xbe = OUT / "default.xbe"
    env = dict(os.environ, DOTNET_ROOT=os.environ.get("DOTNET_ROOT", "/opt/dotnet"))
    r = subprocess.run([str(TOOLS / "Rxdk.Cli"), "make-xbe", "--exe", str(exe), "--image-build", str(ib),
                        "--title-name", "Ratchet & Clank", "--title-id", "0x4F524331",
                        ], capture_output=True, text=True, env=env)
    built = exe.with_suffix(".xbe")
    if r.returncode != 0 or not built.exists():
        print(r.stdout + r.stderr)
        sys.exit("make-xbe failed")
    built.replace(xbe)
    leave_level_code_out(xbe)
    print(f"wrote {xbe} ({xbe.stat().st_size // 1024} KB)")


if __name__ == "__main__":
    main()
