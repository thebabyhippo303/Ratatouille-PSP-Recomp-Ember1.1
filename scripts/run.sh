#!/usr/bin/env bash
# Launch the port. usage: scripts/run.sh /path/to/game.iso [extra host options]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="${WORK:-$ROOT/work}"
ISO="${ISO:-${1:-}}"
[ -n "$ISO" ] && [ -f "$ISO" ] || { echo "usage: $0 /path/to/game.iso [host options]" >&2; exit 1; }
if [ "${1:-}" = "$ISO" ]; then shift; fi
ISO="$(cd "$(dirname "$ISO")" && pwd)/$(basename "$ISO")"
BIN="$ROOT/build/ratatouille_host"
[ -x "$BIN" ] || { echo "missing $BIN; run scripts/build_host.sh first" >&2; exit 1; }
mkdir -p "$WORK"
exec "$BIN" \
  --elf "$ROOT/lift/media/relocated.elf" \
  --iso "$ISO" \
  --memstick "$WORK/memstick" \
  --log "$WORK/run.log" \
  --timeout 7200 \
  "$@"
