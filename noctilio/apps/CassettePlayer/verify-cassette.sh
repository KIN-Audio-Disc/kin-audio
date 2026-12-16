#!/usr/bin/env bash
#
# verify-cassette.sh — the host gate for the CassettePlayer app.
#
# Runs, in order:
#   1. `swift build` (the app must compile against the real engine archive)
#   2. `--selftest` — the headless engine/adapter checks (must exit 0)
#   3. a launch probe — the app must reach its window without crashing
#   4. a screenshot of the live window, for the visual check
#
# Usage:  ./verify-cassette.sh [scratch-path]
#
# The scratch path lets this run alongside other builds without fighting
# over .build/.lock. The engine archive lives in .build/noctilio/ and is
# NEVER rebuilt or deleted here — it is the Release (-O3) build the app
# links against.

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SCRATCH="${1:-$SCRIPT_DIR/.build}"
OUT="${TMPDIR:-/tmp}/cassette-verify"
mkdir -p "$OUT"

echo "==> 1/4 build (scratch: $SCRATCH)"
cd "$SCRIPT_DIR"
if ! swift build --scratch-path "$SCRATCH" 2>&1 | tail -40; then
    echo "BUILD FAILED" >&2
    exit 1
fi

BIN="$SCRATCH/debug/CassettePlayer"
if [ ! -x "$BIN" ]; then
    echo "no binary at $BIN" >&2
    exit 1
fi

echo "==> 2/4 selftest (headless, no audio device)"
if ! "$BIN" --selftest 2>&1 | tee "$OUT/selftest.log"; then
    echo "SELFTEST FAILED" >&2
    exit 1
fi
if ! grep -q "0 failed" "$OUT/selftest.log"; then
    echo "SELFTEST reported failures" >&2
    exit 1
fi

echo "==> 3/4 launch probe (the app must reach its window)"
"$BIN" >"$OUT/launch.log" 2>&1 &
APP_PID=$!
sleep 6
if ! grep -q "__APP_READY__" "$OUT/launch.log"; then
    echo "LAUNCH FAILED — no __APP_READY__" >&2
    cat "$OUT/launch.log" >&2
    kill $APP_PID 2>/dev/null
    exit 1
fi
echo "    app is up (pid $APP_PID); log: $OUT/launch.log"

echo "==> 4/4 screenshot"
cd "$OUT"
cat > winid.swift <<'EOF'
import CoreGraphics
import Foundation
let list = CGWindowListCopyWindowInfo([.optionOnScreenOnly, .excludeDesktopElements], kCGNullWindowID) as! [[String:Any]]
for w in list {
  let owner = w[kCGWindowOwnerName as String] as? String ?? ""
  if owner.contains("CassettePlayer") {
    let num = w[kCGWindowNumber as String] as? Int ?? 0
    print(num)
  }
}
EOF
swiftc -O winid.swift -o winid 2>/dev/null
WID=$(./winid | head -1)
if [ -n "$WID" ]; then
    screencapture -x -o -l "$WID" "$OUT/window.png" && echo "    window.png (window id $WID)"
else
    screencapture -x -o "$OUT/screen.png" && echo "    screen.png (no window id)"
fi

echo
echo "PASS: build + selftest + launch"
echo "     screenshot: $OUT/window.png"
echo "     (the app is still running — quit it when you are done)"
