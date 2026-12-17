#!/usr/bin/env bash
# Fetch and build the external tooling this port links against. Nothing game-derived is stored here.
# ULUS10247 needs no PPSSPP dump / PGD helper (plain BOOT.BIN); PPSSPP is only used
# optionally, as a black-box reference for behaviour comparisons during development.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TOOLS="${TOOLS_DIR:-$ROOT/tools}"
JOBS="${JOBS:-$(nproc)}"
mkdir -p "$TOOLS"

need() { command -v "$1" >/dev/null 2>&1 || { echo "missing required command: $1" >&2; exit 1; }; }
for c in git cmake make gcc curl 7z python3; do need "$c"; done
if ! command -v clang-20 >/dev/null 2>&1 && ! command -v clang >/dev/null 2>&1; then
  echo "missing clang (clang-20 recommended)" >&2; exit 1
fi

# 1. hashi-lib (PSP I/O: ISO/CSO disc reader and host file system) - https://github.com/thebabyhippo303/hashi-lib
HASHI="${HASHI_LIB:-$TOOLS/hashi-lib}"
if [ ! -d "$HASHI/.git" ] && [ ! -f "$HASHI/CMakeLists.txt" ]; then
  echo "== cloning hashi-lib"
  git clone --depth 1 https://github.com/thebabyhippo303/hashi-lib.git "$HASHI"
fi
if [ ! -f "$HASHI/build/components/psp-io/libhashi_psp_io.a" ] || [ ! -f "$HASHI/build/components/psp-cso/libhashi_psp_cso.a" ]; then
  echo "== building hashi-lib"
  cmake -S "$HASHI" -B "$HASHI/build" -DHASHI_BUILD_TESTS=OFF -DCMAKE_BUILD_TYPE=Release >/dev/null
  cmake --build "$HASHI/build" -j"$JOBS" >/dev/null
fi

# 2. Nimbus Lifter Kit 07 (official tooling, not bundled) - point NIMBUS_LIFTER at your kit checkout
LIFTER="${NIMBUS_LIFTER:-}"
if [ -z "$LIFTER" ]; then
  for cand in "$TOOLS/nimbus-lifter-07" "$HOME/nimbus-lifter-07"; do
    if [ -x "$cand/nimbus-lift" ]; then LIFTER="$cand"; break; fi
  done
fi
[ -x "$LIFTER/nimbus-lift" ] || {
  echo "Nimbus Lifter Kit 07 not found. Set NIMBUS_LIFTER=/path/to/nimbus-lifter-07" >&2; exit 1; }
echo "$LIFTER" > "$TOOLS/lifter.path"
echo "== lifter: $LIFTER"

# 3. Eye of Providence v0.1 (renderer, official tooling, not bundled)
EOP="${EOP_DIR:-}"
if [ -z "$EOP" ]; then
  for cand in "$TOOLS/eye-of-providence" "$HOME/eye-of-providence-public" "$HOME/eye-of-providence" "$HOME/eye-of-providence-release"; do
    if [ -d "$cand" ]; then EOP="$cand"; break; fi
  done
fi
[ -n "$EOP" ] && [ -d "$EOP" ] || { echo "Eye of Providence not found; set EOP_DIR or run scripts/build_eop.sh" >&2; exit 1; }
if [ -f "$EOP/include/providence/eop.h" ] && [ -f "$EOP/runtime/nimbus-psp-hle/src/ge/ge_decoder.c" ]; then
  echo "== eye of providence: $EOP (public repo checkout)"
  if [ ! -f "$EOP/build/renderer/base/native/sagas/libsagas_live_graphics.so" ] && [ ! -f "$EOP/install/lib/libsagas_live_graphics.so" ]; then
    echo "   library not built yet: run scripts/build_eop.sh (clones/bootstrap/builds into this tree)"
  fi
elif [ -f "$EOP/linux/lib/libsagas_live_graphics.so" ] && [ -f "$EOP/source/runtime/nimbus-psp-hle/src/ge/ge_decoder.c" ]; then
  echo "== eye of providence: $EOP (release tree layout)"
else
  echo "Eye of Providence tree at $EOP has an unknown layout" >&2; exit 1
fi
echo "$EOP" > "$TOOLS/eop.path"

# 4. FFmpeg development headers/libs for the sceMpeg movie decoder
#    (runtime libs are the system libavcodec/libavutil; only headers and
#    linker symlinks are staged locally when the -dev packages are absent).
FFDEV="$TOOLS/ffmpeg-dev"
if [ ! -f "$FFDEV/usr/include/x86_64-linux-gnu/libavcodec/avcodec.h" ]; then
  if [ -f /usr/include/x86_64-linux-gnu/libavcodec/avcodec.h ]; then
    echo "== ffmpeg headers: system"
  else
    echo "== fetching FFmpeg dev packages into $FFDEV"
    mkdir -p "$FFDEV"
    ( cd "$FFDEV" && apt-get download libavcodec-dev libavutil-dev libswscale-dev libswresample-dev >/dev/null 2>&1 \
      && for f in *.deb; do dpkg-deb -x "$f" .; done && rm -f *.deb )
    # dev-package .so symlinks dangle (versioned file lives in the runtime
    # package); repoint them at the system libraries when present.
    if [ -d "$FFDEV/usr/lib/x86_64-linux-gnu" ]; then
      for pair in "libavcodec.so:libavcodec.so.62" "libavutil.so:libavutil.so.60" "libswscale.so:libswscale.so.9" "libswresample.so:libswresample.so.6"; do
        link="${pair%%:*}"; soname="${pair##*:}"
        if [ -e "/usr/lib/x86_64-linux-gnu/$soname" ]; then ln -sf "/usr/lib/x86_64-linux-gnu/$soname" "$FFDEV/usr/lib/x86_64-linux-gnu/$link"; fi
      done
    fi
  fi
fi
echo "setup ok"
