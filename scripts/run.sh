#!/usr/bin/env bash
# Launch the port. usage: scripts/run.sh /path/to/game.iso [.zip container] [extra host options]
# A .zip that is really a 7z archive (common download form) is detected by
# magic bytes; its single ISO member is extracted to work/disc.iso once.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="${WORK:-$ROOT/work}"
ISO="${ISO:-${1:-}}"
[ -n "$ISO" ] && [ -f "$ISO" ] || { echo "usage: $0 /path/to/game.iso [host options]" >&2; exit 1; }
if [ "${1:-}" = "$ISO" ]; then shift; fi
ISO="$(cd "$(dirname "$ISO")" && pwd)/$(basename "$ISO")"
mkdir -p "$WORK"
MAGIC="$(head -c 6 "$ISO" | od -An -tx1 | tr -d ' \n')"
if [ "$MAGIC" = "377abcaf271c" ]; then
  DISCO="$WORK/disc.iso"
  if [ ! -f "$DISCO" ]; then
    echo "== extracting ISO from 7z container $ISO"
    TMPD="$WORK/.extract-tmp"
    rm -rf "$TMPD"; mkdir -p "$TMPD"
    7z x -y -o"$TMPD" "$ISO" >/dev/null
    FOUND="$(find "$TMPD" -iname '*.iso' | head -1)"
    [ -n "$FOUND" ] || { echo "no ISO member found in $ISO" >&2; exit 1; }
    mv "$FOUND" "$DISCO"
    rm -rf "$TMPD"
  fi
  ISO="$DISCO"
fi
BIN="$ROOT/build/ratatouille_host"
[ -x "$BIN" ] || { echo "missing $BIN; run scripts/build_host.sh first" >&2; exit 1; }
exec "$BIN" \
  --elf "$ROOT/lift/media/relocated.elf" \
  --iso "$ISO" \
  --memstick "$WORK/memstick" \
  --log "$WORK/run.log" \
  --timeout 7200 \
  "$@"
