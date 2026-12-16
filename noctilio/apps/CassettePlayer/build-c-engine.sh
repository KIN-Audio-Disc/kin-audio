#!/usr/bin/env bash
#
# build-c-engine.sh — build the real Noctilio C tile engine for CassettePlayer.
#
# The app links libnoctilio.a (Release-optimised) through the CNoctilio
# SwiftPM system-library target. This script is the ONE step that produces
# that archive; it shells out to the engine's existing, UNMODIFIED CMake
# build (noctilio/CMakeLists.txt — read-only) with a self-contained build
# directory inside this package's .build/ so nothing outside the app package
# is touched.
#
#   cd apps/CassettePlayer
#   ./build-c-engine.sh      # must be run before `swift build`
#
# Failure mode is LOUD on purpose: if you `swift build` without this script
# (e.g. after `rm -rf .build`), the link step fails with
#
#     ld: library 'noctilio' not found for -lnoctilio
#
# and the fix is exactly one command: run this script and rebuild. The script
# prints the exact optimisation flags it applied so you can verify the
# archive is Release-optimised (a Debug archive would resurrect the ~2 s/tile
# stand-in behaviour this integration exists to remove).
#
# Optimisation is NOT optional: the measured ~2%-of-realtime engine figure
# is a Release (-O3) number. We build CMAKE_BUILD_TYPE=Release (-O3 -DNDEBUG,
# ≥ -O2) and print the compiler flags below so the optimisation is confirmed,
# not assumed.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
APP_DIR="$SCRIPT_DIR"
# noctilio/apps/CassettePlayer -> up 2 = the noctilio repo root
ENGINE_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

CMAKE_BUILD_DIR="$APP_DIR/.build/noctilio-cmake"
OUT_DIR="$APP_DIR/.build/noctilio"
ARCHIVE="$OUT_DIR/libnoctilio.a"

if [ ! -d "$ENGINE_ROOT/include/noctilio" ] || [ ! -f "$ENGINE_ROOT/src/spectro/spectro.c" ]; then
    echo "ERROR: Noctilio engine sources not found at $ENGINE_ROOT" >&2
    echo "       Expected include/noctilio/noctilio.h and src/spectro/spectro.c." >&2
    exit 1
fi

echo "==> Configuring Noctilio engine (Release, scalar SIMD, arm64)"
cmake -S "$ENGINE_ROOT" -B "$CMAKE_BUILD_DIR" \
    -DCMAKE_BUILD_TYPE=Release \
    -DNOCTILIO_SIMD=scalar \
    -DNOCTILIO_BUILD_TESTS=OFF \
    -DNOCTILIO_BUILD_TOOLS=OFF \
    -DCMAKE_OSX_ARCHITECTURES=arm64 \
    -DCMAKE_C_FLAGS="-mmacosx-version-min=13.0" \
    >/dev/null

echo "==> Building static archive"
cmake --build "$CMAKE_BUILD_DIR" --target noctilio -j >/dev/null

mkdir -p "$OUT_DIR"
cp "$CMAKE_BUILD_DIR/libnoctilio.a" "$ARCHIVE"

echo "==> Archive: $ARCHIVE ($(du -h "$ARCHIVE" | cut -f1))"
echo "==> Compile flags actually applied to the engine objects:"
grep -E "^(C_FLAGS|C_DEFINES)" "$CMAKE_BUILD_DIR/CMakeFiles/noctilio.dir/flags.make" || true
echo "==> Optimisation level in the CMake cache:"
grep -E "^CMAKE_BUILD_TYPE:STRING|^CMAKE_C_FLAGS_RELEASE" "$CMAKE_BUILD_DIR/CMakeCache.txt" || true

# Sanity: the archive must contain the spectro tile symbols the app links.
if ! nm "$ARCHIVE" 2>/dev/null | grep -q "noctilio_spectro_push"; then
    echo "ERROR: $ARCHIVE has no noctilio_spectro_push symbol — something is wrong." >&2
    exit 1
fi
echo "==> Verified noctilio_spectro_* symbols present in the archive."
echo "==> Done. Now run: swift build"