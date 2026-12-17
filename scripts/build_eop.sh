#!/usr/bin/env bash
# Clone and build Eye of Providence v0.1 from the public repository.
#   output library: <repo>/build/renderer/base/native/sagas/libsagas_live_graphics.so
#   repo default:   $TOOLS/eye-of-providence (or EOP_DIR if already a checkout)
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TOOLS="${TOOLS_DIR:-$ROOT/tools}"
JOBS="${JOBS:-$(nproc)}"
EOP="${EOP_DIR:-$TOOLS/eye-of-providence}"
if [ ! -d "$EOP/runtime/nimbus-psp-hle/src/ge" ]; then
  if [ ! -d "$EOP/.git" ]; then
    echo "== cloning Eye of Providence (v0.1.0) from GitHub"
    mkdir -p "$(dirname "$EOP")"
    git clone --depth 1 --branch v0.1.0 https://github.com/thebabyhippo303/eye-of-providence.git "$EOP"
  fi
fi
[ -f "$EOP/runtime/nimbus-psp-hle/src/ge/ge_decoder.c" ] || { echo "Eye of Providence checkout incomplete at $EOP" >&2; exit 1; }

DEPS="${EOP_DEPS:-$EOP/.eop-deps}"
CACHE="${EOP_CACHE:-$EOP/.eop-cache}"
WORK="${EOP_WORK:-$EOP/.eop-work}"
LIB="$EOP/build/renderer/base/native/sagas/libsagas_live_graphics.so"

if [ ! -f "$LIB" ]; then
  export CC="${CC:-clang-20}" CXX="${CXX:-clang++-20}"
  if [ ! -f "$DEPS/.eop-bootstrap.json" ] && [ ! -d "$DEPS/renderer" ] && [ ! -d "$DEPS/dav1d" ]; then
    echo "== bootstrapping Eye of Providence dependencies (dawn, dav1d) into $DEPS"
    (cd "$EOP" && python3 -IB tools/bootstrap.py --cache "$CACHE" --prefix "$DEPS" --work-dir "$WORK" --jobs "$JOBS")
    (cd "$EOP" && python3 -IB tools/bootstrap.py --prefix "$DEPS" --verify)
  fi
  echo "== configuring and building libsagas_live_graphics.so"
  cmake -S "$EOP" -B "$EOP/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DEOP_DEPENDENCIES="$DEPS"
  cmake --build "$EOP/build" --target sagas_live_graphics --parallel "$JOBS"
fi
[ -f "$LIB" ] || { echo "build finished but $LIB is missing" >&2; exit 1; }
echo "built: $LIB"
