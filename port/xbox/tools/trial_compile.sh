#!/usr/bin/env bash
# Trial-compile port sources for the original Xbox (RXDK clang, i686) and report what breaks.
#   RXDK_LLVM=... RXDK_SDK=... port/xbox/tools/trial_compile.sh OUTDIR file.c file.cpp ...
set -u
OUT=$(mkdir -p "$1" && realpath "$1"); shift
PORT=$(realpath "$(dirname "$0")/../..")
LLVM=${RXDK_LLVM:?set RXDK_LLVM}; SDK=${RXDK_SDK:?set RXDK_SDK}
RES=$(ls -d "$LLVM"/lib/clang/*/include | head -1)
GEN=${HOSTGEN_OUT:-$PORT/../build/hostgen/rac1-pal}

COMMON=(-target i686-pc-windows-gnu -march=pentium3 -mlong-double-64 -O2
        -ffreestanding -fno-builtin -nostdinc -isystem "$RES" -include picolibc.h
        -include "$PORT/xbox/include/openrac_xbox_compat.h"
        -fms-extensions -fno-stack-protector -femulated-tls -fno-sanitize=undefined
        -D_XBOX -DXBOX -DOPENRAC_XBOX=1 -U_WIN32 -U__MINGW32__ -U_WIN64 -DOPENRAC_HAS_DISC=1
        -fno-strict-aliasing -fwrapv -fsigned-char -ffp-contract=off
        -Wno-everything
        -I "$PORT" -I "$PORT/xbox/include" -I "$PORT/runtime/include" -I "$PORT/game/common/include" -I "$PORT/game/common" -I "$PORT/build/headless/generated"
        -I "$PORT/game/rac1/host" -I "$PORT/game/rac1-pal/host" -I "$GEN" -I "$PORT/../sdk/include"
        -I "$SDK/include")
CXX=(-std=c++23 -nostdinc++ -fexceptions -frtti -I "$SDK/include/c++/v1"
     -fms-compatibility -fms-compatibility-version=19.20 -U_WIN32 -U__MINGW32__ -D_GNU_SOURCE
     -D_LIBCPP_ENABLE_CXX17_REMOVED_AUTO_PTR)
C=(-std=gnu11)

ok=0; bad=0; : > "$OUT/errors.log"
for f in "$@"; do
  case "$f" in *.cpp) lang=("${CXX[@]}");; *) lang=("${C[@]}");; esac
  if "$LLVM/bin/clang" "${lang[@]}" "${COMMON[@]}" -fsyntax-only -ferror-limit=0 "$f" >"$OUT/one.log" 2>&1; then
    ok=$((ok+1))
  else
    bad=$((bad+1)); echo "=== $f" >> "$OUT/errors.log"; cat "$OUT/one.log" >> "$OUT/errors.log"
  fi
done
echo "ok=$ok failed=$bad errors=$(grep -c 'error:' "$OUT/errors.log")"
