#!/usr/bin/env bash
# Open the graphical launcher.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
exec python3 "$ROOT/launcher/launcher.py" "$@"
