#!/usr/bin/env bash
# Turn the user's own ISO into the lifted core for ULUS10247 (Disney-Pixar Ratatouille, PSP).
# This title ships a plain (unencrypted) PSP_GAME/SYSDIR/BOOT.BIN ELF, so no PPSSPP
# EBOOT dump and no PGD decryption step are needed (unlike UNI/Ben10):
#   usage: scripts/make_core.sh /path/to/Ratatouille.iso [--force]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TOOLS="${TOOLS_DIR:-$ROOT/tools}"
WORK="${WORK:-$ROOT/work}"
JOBS="${JOBS:-$(nproc)}"
CC="${CC:-clang-20}"

ISO="${ISO:-${1:-}}"
FORCE="${2:-}"
[ -n "$ISO" ] && [ -f "$ISO" ] || { echo "usage: $0 /path/to/Ratatouille.iso [--force]" >&2; exit 1; }
ISO="$(cd "$(dirname "$ISO")" && pwd)/$(basename "$ISO")"
mkdir -p "$WORK"
LIFTER="${NIMBUS_LIFTER:-$(cat "$TOOLS/lifter.path" 2>/dev/null || true)}"
[ -x "$LIFTER/nimbus-lift" ] || { echo "Nimbus Lifter not configured; run scripts/setup.sh" >&2; exit 1; }

# 1. Plain BOOT.BIN executable straight from the ISO
if [ ! -f "$WORK/ULUS10247_BOOT.BIN" ] || [ "$FORCE" = "--force" ]; then
  echo "== extracting PSP_GAME/SYSDIR/BOOT.BIN from $ISO"
  mkdir -p "$WORK/bootbin"
  7z x -y -o"$WORK/bootbin" "$ISO" "PSP_GAME/SYSDIR/BOOT.BIN" >/dev/null
  cp "$WORK/bootbin/PSP_GAME/SYSDIR/BOOT.BIN" "$WORK/ULUS10247_BOOT.BIN"
  rm -rf "$WORK/bootbin"
  head -c 4 "$WORK/ULUS10247_BOOT.BIN" | od -An -tx1 | grep -q '7f 45 4c 46' || { echo "BOOT.BIN is not an ELF" >&2; exit 1; }
  echo "   ELF: $WORK/ULUS10247_BOOT.BIN ($(stat -c%s "$WORK/ULUS10247_BOOT.BIN") bytes)"
fi

# 2. Lift it with Nimbus Lifter Kit 07 and compile lifted.o
if [ ! -f "$ROOT/lift/source/lifted.o" ] || [ "$FORCE" = "--force" ]; then
  echo "== lifting with $LIFTER/nimbus-lift"
  rm -rf "$ROOT/lift"
  "$LIFTER/nimbus-lift" --target psp --input "$WORK/ULUS10247_BOOT.BIN" --out "$ROOT/lift"
  echo "== compiling lifted source"
  ( cd "$ROOT/lift/source" && sha256sum --check --strict --quiet SOURCE-SHA256SUMS && make -j"$JOBS" CC="$CC" )
fi
[ -f "$ROOT/lift/source/lifted.o" ] || { echo "lift failed: $ROOT/lift/source/lifted.o missing" >&2; exit 1; }
[ -f "$ROOT/lift/media/relocated.elf" ] || { echo "lift failed: $ROOT/lift/media/relocated.elf missing" >&2; exit 1; }
echo "core inputs ready:"
ls -la "$WORK/ULUS10247_BOOT.BIN" "$ROOT/lift/source/lifted.o" "$ROOT/lift/media/relocated.elf"
