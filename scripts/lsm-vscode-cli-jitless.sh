#!/bin/sh
# Run the VS Code CLI in process-local jitless Node mode on GoldenGate.
set -eu
if [ "$#" -lt 2 ] || [ "$(id -u)" -eq 0 ]; then
  echo "Usage: $0 /path/to/Visual Studio Code.app <CLI arguments>" >&2
  exit 2
fi
app=$(CDPATH= cd "$1" && pwd -P)
shift
main="$app/Contents/MacOS/Code"
cli="$app/Contents/Resources/app/out/cli.js"
if [ ! -x "$main" ] || [ ! -r "$cli" ]; then
  echo "VS Code executable or CLI is missing." >&2
  exit 1
fi
/usr/bin/codesign --verify --deep --strict --arch x86_64 "$app"
exec /usr/bin/env ELECTRON_RUN_AS_NODE=1 NODE_OPTIONS=--jitless "$main" "$cli" "$@"
