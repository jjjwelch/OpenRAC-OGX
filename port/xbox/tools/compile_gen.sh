#!/usr/bin/env bash
# Compile hostgen's C for the original Xbox (RXDK clang, i686), one object per unit.
#   RXDK_LLVM=/path/to/xbox-linux-x64 RXDK_SDK=/path/to/sdk \
#     port/xbox/tools/compile_gen.sh build/hostgen/rac1-pal build/xbox/rac1-pal/gen [JOBS]
# Prints ok/failed counts; errors go to OUT/errors.log.
set -u
GEN=$(realpath "$1"); OUT=$(mkdir -p "$2" && realpath "$2"); JOBS=${3:-2}
PORT=$(realpath "$(dirname "$0")/../..")
LLVM=${RXDK_LLVM:?set RXDK_LLVM}; SDK=${RXDK_SDK:?set RXDK_SDK}
RES=$(ls -d "$LLVM"/lib/clang/*/include | head -1)

# RXDK's C compile recipe (Rxdk.Engine XboxBuild.ComposeCompileArgs) + OpenRAC's game flags.
FLAGS=(-target i686-pc-windows-gnu -march=pentium3 -mlong-double-64 -O2 -std=gnu11
       -ffreestanding -fno-builtin -nostdinc -isystem "$RES" -include picolibc.h -include "$PORT/xbox/include/openrac_xbox_compat.h"
       -fms-extensions -fno-stack-protector -femulated-tls -fno-sanitize=undefined
       -D_XBOX -DXBOX -DOPENRAC_XBOX=1 -U_WIN32 -U__MINGW32__ -U_WIN64 -DOPENRAC_HAS_DISC=1
       -fno-strict-aliasing -fwrapv -fsigned-char -ffp-contract=off -w
       -I "$GEN" -I "$PORT/game/rac1-pal/host" -I "$PORT/game/rac1/host"
       -I "$PORT/game/common/include" -I "$PORT/xbox/include" -I "$PORT/runtime/include" -I "$PORT/../sdk/include"
       -I "$SDK/include")

export LLVM OUT
compile_one() {
  local src=$1 obj
  obj="$OUT/objs/$(echo "${src#$GEN/}" | tr '/' '_').o"
  mkdir -p "$OUT/objs"
  if "$LLVM/bin/clang" "${FLAGS[@]}" -c "$src" -o "$obj" 2>"$obj.err"; then
    rm -f "$obj.err"; echo ok
  else
    echo "failed $src"
  fi
}
export -f compile_one
export FLAGS_STR="${FLAGS[*]}"

: > "$OUT/results.txt"
find "$GEN" -name '*.c' -not -path '*/prep/*' | sort > "$OUT/sources.txt"
while read -r src; do
  printf '%s\0' "$src"
done < "$OUT/sources.txt" | xargs -0 -P "$JOBS" -I{} bash -c "$(declare -f compile_one); $(declare -p FLAGS); GEN='$GEN'; compile_one {}" >> "$OUT/results.txt"

cat "$OUT"/objs/*.err > "$OUT/errors.log" 2>/dev/null || : > "$OUT/errors.log"
echo "ok=$(grep -c '^ok' "$OUT/results.txt") failed=$(grep -c '^failed' "$OUT/results.txt") errors=$(grep -c 'error:' "$OUT/errors.log")"
