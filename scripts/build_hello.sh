#!/usr/bin/env bash
# Build the hello external module against the freshly built GKI tree.
# All comments are kept in English per project convention.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

# Support two layouts: scripts/ at repo root, or the whole package nested under kernel-ci/.
if [ -d "$HERE/kernel" ]; then
  ROOT="$HERE"
elif [ -d "$HERE/../kernel" ]; then
  ROOT="$(cd "$HERE/.." && pwd)"
else
  echo "ERROR: kernel build directory not found (looked in $HERE/kernel and $HERE/../kernel)"
  exit 1
fi
MOD_DIR="$HERE/modules/hello"
OUT_MOD="$ROOT/out-module"
mkdir -p "$OUT_MOD"

echo "== locating kernel build tree =="
SYMVERS="$(find "$ROOT/kernel" -name Module.symvers -not -path '*/.git/*' | head -n1 || true)"
if [ -z "$SYMVERS" ]; then
  echo "ERROR: Module.symvers not found - did the kernel build succeed?"
  exit 1
fi
OUTDIR="$(dirname "$SYMVERS")"
echo "OUTDIR=$OUTDIR"

KSRC="$(dirname "$(find "$ROOT/kernel" -maxdepth 5 -name build.config.common | head -n1 || true)")"
if [ -z "$KSRC" ] || [ ! -f "$KSRC/Makefile" ]; then
  echo "ERROR: kernel source tree (build.config.common) not found"
  exit 1
fi
echo "KSRC=$KSRC"

echo "== locating clang =="
CLANG_BIN="$(find "$ROOT/kernel" -type f -path '*clang-r416183b/bin/clang' | head -n1 || true)"
if [ -z "$CLANG_BIN" ]; then
  CLANG_BIN="$(find "$ROOT/kernel" -type f -path '*/bin/clang' | head -n1 || true)"
fi
if [ -z "$CLANG_BIN" ]; then
  echo "ERROR: clang not found in synced tree"
  exit 1
fi
CLANG_DIR="$(dirname "$CLANG_BIN")"
export PATH="$CLANG_DIR:$PATH"
echo "CLANG_DIR=$CLANG_DIR"
clang --version | head -n2

echo "== building hello.ko =="
# CROSS_COMPILE + LLVM_IAS are required so clang targets aarch64 instead of the host.
make -C "$KSRC" O="$OUTDIR" ARCH=arm64 LLVM=1 LLVM_IAS=1 \
  CROSS_COMPILE=aarch64-linux-gnu- CROSS_COMPILE_COMPAT=arm-linux-gnueabi- \
  CC=clang LD=ld.lld AR=llvm-ar NM=llvm-nm \
  OBJCOPY=llvm-objcopy OBJDUMP=llvm-objdump STRIP=llvm-strip \
  M="$MOD_DIR" modules

cp -v "$MOD_DIR/hello.ko" "$OUT_MOD/hello.ko"
echo "== hello.ko modinfo =="
"$CLANG_DIR/llvm-objdump" --section=.modinfo -s "$OUT_MOD/hello.ko" 2>/dev/null | head -n20 || true
