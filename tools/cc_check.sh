#!/bin/bash
# Host-side cross-compile check with clang+lld (mirrors the Makefile gcc build for fast syntax checking).
CLANG="/c/Program Files/LLVM/bin/clang.exe"
ROOT_W="E:/DISCWB/disc-pocket-tank"
SYSROOT_W="E:/DISCWB/sdk/toolchain"
OUT="${1:-E:/DISCWB/.cc_out}"
mkdir -p "$OUT"
COMMON_FLAGS=(--target=mipsel-linux-gnu -march=mips32r2 -mhard-float -mfp64 -mabi=32 --sysroot="$SYSROOT_W"
  -O2 -std=c11 -DTANK_ROUND -D_GNU_SOURCE -DPT_VERSION='"disc-v1"' \
  -I"$ROOT_W/src/esp_shim" -I"$ROOT_W/upstream/common" -I"$ROOT_W/upstream/common/llm" -I"$ROOT_W/upstream/firmware_main"
  -I"$ROOT_W/third_party/disc_sdk/include" -I"$ROOT_W/third_party/tinyalsa/include" -I"$ROOT_W/src"
  -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-missing-field-initializers)
compile() { # $1 src (relative to root), $2 extra flags..., output to $OUT/<flat>.o
  local src="$1"; shift
  local out="$OUT/$(echo "$src" | tr '/.' '__').o"
  "$CLANG" "${COMMON_FLAGS[@]}" "$@" -c "$ROOT_W/$src" -o "$out" 2>&1
}
