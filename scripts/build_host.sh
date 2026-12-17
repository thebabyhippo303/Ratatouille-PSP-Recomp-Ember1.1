#!/usr/bin/env bash
# Build the host runtime and link it against the lifted core, hashi-lib and Eye of Providence.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TOOLS="${TOOLS_DIR:-$ROOT/tools}"
WORK="${WORK:-$ROOT/work}"
CC="${CC:-clang-20}"
command -v "$CC" >/dev/null 2>&1 || CC=clang

HASHI="${HASHI_LIB:-$TOOLS/hashi-lib}"
LIFT="$ROOT/lift"

# Locate Eye of Providence: public repo checkout (v0.1.0, API v3) or the release tree layout.
EOP="${EOP_DIR:-}"
if [ -z "$EOP" ]; then
  for cand in "$TOOLS/eye-of-providence" "$HOME/eye-of-providence-public" "$HOME/eye-of-providence" "$HOME/eye-of-providence-release" "$(cat "$TOOLS/eop.path" 2>/dev/null || true)"; do
    [ -n "$cand" ] && [ -d "$cand" ] && { EOP="$cand"; break; }
  done
fi
[ -n "$EOP" ] && [ -d "$EOP" ] || { echo "Eye of Providence not found; set EOP_DIR or run scripts/build_eop.sh" >&2; exit 1; }

if [ -f "$EOP/include/providence/eop.h" ] && [ -f "$EOP/runtime/nimbus-psp-hle/src/ge/ge_decoder.c" ]; then
  # public repo checkout
  EOP_INC="$EOP/include"
  GE="$EOP/runtime/nimbus-psp-hle/src/ge"
  NIMBUS_HLE_INC="$EOP/runtime/nimbus-psp-hle/include"
  EOP_LIB=""
  for cand in "${EOP_LIBRARY:-}" "$EOP/build/renderer/base/native/sagas/libsagas_live_graphics.so" \
              "$EOP/install/lib/libsagas_live_graphics.so" "$EOP/linux/lib/libsagas_live_graphics.so"; do
    [ -n "$cand" ] && [ -f "$cand" ] && { EOP_LIB="$cand"; break; }
  done
elif [ -f "$EOP/linux/include/providence/eop.h" ] && [ -f "$EOP/source/runtime/nimbus-psp-hle/src/ge/ge_decoder.c" ]; then
  # release tree layout (source/ + linux/)
  EOP_INC="$EOP/linux/include"
  GE="$EOP/source/runtime/nimbus-psp-hle/src/ge"
  NIMBUS_HLE_INC="$EOP/source/runtime/nimbus-psp-hle/include"
  EOP_LIB="${EOP_LIBRARY:-$EOP/linux/lib/libsagas_live_graphics.so}"
else
  echo "Eye of Providence tree at $EOP has an unknown layout" >&2; exit 1
fi
[ -n "$EOP_LIB" ] && [ -f "$EOP_LIB" ] || { echo "missing Eye of Providence library under $EOP (run scripts/build_eop.sh)" >&2; exit 1; }
EOP_LIBDIR="$(cd "$(dirname "$EOP_LIB")" && pwd)"
EOP_LIBNAME="$(basename "$EOP_LIB")"
EOP_LIBNAME="${EOP_LIBNAME#lib}"
EOP_LIBNAME="${EOP_LIBNAME%.so}"
echo "== Eye of Providence: $EOP (lib $EOP_LIB)"

[ -f "$LIFT/source/lifted.o" ] || { echo "missing $LIFT/source/lifted.o; run scripts/make_core.sh first" >&2; exit 1; }
[ -f "$HASHI/build/components/psp-io/libhashi_psp_io.a" ] || { echo "missing hashi-lib build; run scripts/setup.sh" >&2; exit 1; }

mkdir -p "$ROOT/build" "$ROOT/work/build-tmp"
export TMPDIR="${TMPDIR:-$ROOT/work/build-tmp}"
echo "== building host"
INPUT_DIR="$EOP/renderer/base/native/sagas"
[ -f "$INPUT_DIR/psp_input.hpp" ] || INPUT_DIR="$EOP/source/renderer/base/native/sagas"
"${CXX:-$(command -v clang++ || command -v g++ || echo clang++)}" -std=c++17 -O2 -g -I"$INPUT_DIR" -c "$ROOT/host/gamepad.cpp" -o "$ROOT/build/gamepad.o"
"$CC" -O2 -g \
  -I"$ROOT/host" \
  -I"$LIFT/source/cpu/include" -I"$LIFT/source/cpu/src" -I"$LIFT/source/split" \
  -I"$NIMBUS_HLE_INC" \
  -I"$EOP_INC" -I"$EOP_INC/providence" -I"$GE" \
  -I"$HASHI/components/psp-io/include" -I"$ROOT/tools/ffmpeg-dev/usr/include/x86_64-linux-gnu" \
  "$ROOT/host/main.c" "$ROOT/host/machine.c" "$ROOT/host/hle.c" "$ROOT/host/ge.c" "$ROOT/host/sas.c" "$ROOT/host/audio.c" "$ROOT/host/atrac.c" "$ROOT/host/mpeg.c" "$ROOT/host/input.c" \
  "$LIFT/source/lifted.o" "$ROOT/build/gamepad.o" \
  "$GE/ge_decoder.c" "$GE/ge_ops.c" "$GE/ge_validate.c" "$GE/ge_vtx.c" ""$ROOT/host/eop/tex_decode.c"" "$GE/tex_key.c" \
  "$HASHI/build/components/psp-io/libhashi_psp_io.a" "$HASHI/build/components/psp-cso/libhashi_psp_cso.a" \
  -L"$EOP_LIBDIR" -L"$ROOT/tools/ffmpeg-dev/usr/lib/x86_64-linux-gnu" -l"$EOP_LIBNAME" -Wl,-rpath,"$EOP_LIBDIR" \
  -lX11 -lpng16 -lasound -lstdc++ -lavcodec -lavutil -lz -lm -lpthread -ldl \
  -o "$ROOT/build/ratatouille_host"
echo "built: $ROOT/build/ratatouille_host"
