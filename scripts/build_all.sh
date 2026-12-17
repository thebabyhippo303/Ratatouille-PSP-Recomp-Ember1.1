#!/usr/bin/env bash
# One-command pipeline: dependencies -> core from your ISO -> host binary.
#   usage: scripts/build_all.sh /path/to/game.iso [--force]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
"$ROOT/scripts/setup.sh"
"$ROOT/scripts/make_core.sh" "$@"
"$ROOT/scripts/build_host.sh"
echo "Done. Launch with: scripts/run.sh /path/to/game.iso"
