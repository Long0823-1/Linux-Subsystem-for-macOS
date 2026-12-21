#!/bin/sh
# Launch a prepared (hao-embedded) Electron .app GUI on GoldenGate with
# V8 jitless mode and GPU hardware acceleration left enabled.
#
# HaoExec cannot run arm64 code generated at run time, so Electron apps
# abort in V8 JIT unless launched with --js-flags=--jitless. Earlier
# diagnostics also passed --disable-gpu, but that is not required:
# measured on the run 37 GoldenGate guest (2026-12-21), GitHub Desktop
# with only --js-flags=--jitless started its GPU process and rendered
# the Welcome window through the paravirtual Metal GPU. Keeping the GPU
# enabled preserves hardware compositing/rasterisation; set
# LSM_ELECTRON_DISABLE_GPU=1 only as a fallback for an app whose GPU
# process crashes.
#
# VS Code (com.microsoft.VSCode) additionally needs --no-sandbox: its
# renderer enables the Chromium seatbelt sandbox, and the sandboxed
# renderer dies with an ARM brk (EXC_BREAKPOINT, code 5) under HaoExec
# while the same launch with --no-sandbox renders the Welcome window
# (measured run 37, 2026-12-21; GitHub Desktop already passes
# --no-sandbox to its renderer itself, which is why it rendered).
# --no-sandbox drops Chromium's renderer sandbox, so it is applied
# automatically only to VS Code; set LSM_ELECTRON_NO_SANDBOX=1 to opt
# another Electron app in explicitly.
#
# Usage: lsm-electron-launch.sh /path/to/App.app [extra Electron args...]
# Extra arguments are passed after the jitless flag, so a caller can
# still add e.g. --enable-gpu-rasterization for an experiment.
set -eu
if [ "$#" -lt 1 ] || [ "$(id -u)" -eq 0 ]; then
  echo "Usage: $0 /path/to/App.app [extra Electron arguments]" >&2
  exit 2
fi
app=$(CDPATH= cd "$1" && pwd -P)
shift
plist="$app/Contents/Info.plist"
if [ ! -r "$plist" ]; then
  echo "Not an app bundle (no Contents/Info.plist): $app" >&2
  exit 1
fi
exe=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$plist" 2>/dev/null || true)
if [ -z "$exe" ] || [ ! -x "$app/Contents/MacOS/$exe" ]; then
  echo "Bundle executable missing under $app/Contents/MacOS" >&2
  exit 1
fi
# Refuse to launch a bundle whose prepared signature does not verify;
# the same check the CLI jitless launcher performs.
if [ -x /usr/bin/codesign ]; then
  /usr/bin/codesign --verify --deep --strict --arch x86_64 "$app"
fi
bundle_id=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$plist" 2>/dev/null || true)
sandbox_args=""
if [ "$bundle_id" = "com.microsoft.VSCode" ] || \
   [ "${LSM_ELECTRON_NO_SANDBOX:-0}" = "1" ]; then
  sandbox_args="--no-sandbox"
fi
if [ "${LSM_ELECTRON_DISABLE_GPU:-0}" = "1" ]; then
  # shellcheck disable=SC2086
  exec "$app/Contents/MacOS/$exe" --js-flags=--jitless $sandbox_args --disable-gpu "$@"
fi
# shellcheck disable=SC2086
exec "$app/Contents/MacOS/$exe" --js-flags=--jitless $sandbox_args "$@"
