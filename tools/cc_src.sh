#!/bin/bash
# Compile the DISC port's own sources + the touch port with clang (MIPS32 rel2 LE) for syntax/link checking.
CLANG="/c/Program Files/LLVM/bin/clang.exe"
ROOT_W="E:/DISCWB/disc-pocket-tank"
SYSROOT_W="E:/DISCWB/sdk/toolchain"
OUT="${OUT:-E:/DISCWB/.cc_out}"
mkdir -p "$OUT"
FLAGS=(--target=mipsel-linux-gnu -march=mips32r2 -mhard-float -mfp64 -mabi=32 --sysroot="$SYSROOT_W"
  -O2 -std=c11 -DTANK_ROUND -D_GNU_SOURCE -DPT_VERSION='"disc-v1"' -DTOUCH_PORT_HOST=1
  -I"$ROOT_W/src/esp_shim" -I"$ROOT_W/src" -I"$ROOT_W/upstream/common" -I"$ROOT_W/upstream/common/llm" -I"$ROOT_W/upstream/firmware_main"
  -I"$ROOT_W/third_party/disc_sdk/include" -I"$ROOT_W/third_party/tinyalsa/include"
  -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-missing-field-initializers)
rc=0
for src in "$@"; do
  out="$OUT/$(echo "$src" | tr '/.' '__').o"
  "$CLANG" "${FLAGS[@]}" -c "$ROOT_W/$src" -o "$out" 2>&1
  r=$?; [ $r -ne 0 ] && rc=1
done
exit $rc
