#!/bin/sh
# Run only as the logged-in user on a prepared GoldenGate Audacity 4 bundle.
set -eu
if [ "$#" -ne 1 ]; then
  echo "Usage: $0 /path/to/Audacity.app" >&2
  exit 2
fi
if [ "$(id -u)" -eq 0 ]; then
  echo "Run without sudo." >&2
  exit 2
fi
app=$1
exe="$app/Contents/MacOS/audacity"
checker="$(dirname "$0")/lsm-arm64-runtime-check.py"
python=/usr/local/lib/lsm/hao-embed/python/bin/python3
if [ ! -x "$exe" ] || [ ! -r "$checker" ] || [ ! -x "$python" ]; then
  echo "Audacity, runtime checker or guest Python is missing." >&2
  exit 1
fi
/usr/bin/codesign --verify --deep --strict --arch x86_64 "$app"
"$python" "$checker" --timeout 60 -- "$exe" --version
"$python" "$checker" --timeout 90 -- "$exe" --plugin-registration-self-test
echo "Audacity signature, version and plugin initialization checks passed."
