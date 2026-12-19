#!/bin/sh
# Verify the prepared VS Code bundle, jitless Node-mode editing, the
# direct CLI entry point and bundled ripgrep. The bin/code wrapper
# unsets NODE_OPTIONS, so the CLI check invokes cli.js directly with
# the process-local jitless setting. This does not verify the editor
# window or rendering.
set -eu
if [ "$#" -ne 1 ] || [ "$(id -u)" -eq 0 ]; then
  echo "Usage: run as the logged-in user: $0 /path/to/Visual Studio Code.app" >&2
  exit 2
fi
app=$(CDPATH= cd "$1" && pwd -P)
script_dir=$(CDPATH= cd "$(dirname "$0")" && pwd -P)
checker="$script_dir/lsm-arm64-runtime-check.py"
python=/usr/local/lib/lsm/hao-embed/python/bin/python3
main="$app/Contents/MacOS/Code"
cli="$app/Contents/Resources/app/out/cli.js"
rg="$app/Contents/Resources/app/node_modules.asar.unpacked/@vscode/ripgrep-universal/bin/darwin-arm64/rg"
if [ ! -x "$main" ] || [ ! -r "$cli" ] || [ ! -x "$rg" ] || \
   [ ! -r "$checker" ] || [ ! -x "$python" ]; then
  echo "VS Code, CLI, ripgrep, runtime checker or guest Python is missing." >&2
  exit 1
fi
/usr/bin/codesign --verify --deep --strict --arch x86_64 "$app"
umask 077
tmp=$(mktemp -d "${TMPDIR:-/tmp}/lsm-vscode.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM
run_jitless() {
  /usr/bin/env -i PATH=/usr/bin:/bin HOME="$tmp" TMPDIR="$tmp" \
    ELECTRON_RUN_AS_NODE=1 NODE_OPTIONS=--jitless \
    "$python" "$checker" --timeout 60 -- "$@"
}
# The default V8 JIT path aborts with a Hao binding refusal because Hao
# does not run arm64 code generated at run time; jitless mode edits.
js='const fs=require("fs");const p=process.env.HOME+"/edit.txt";fs.writeFileSync(p,"line1\n");fs.appendFileSync(p,"edited "+(40+2)+"\n");'
run_jitless "$main" -e "$js"
printf 'line1\nedited 42\n' > "$tmp/expected.txt"
cmp -s "$tmp/edit.txt" "$tmp/expected.txt" || { echo "Node-mode edit mismatch." >&2; exit 1; }
run_jitless "$main" "$cli" --version
/usr/bin/env -i PATH=/usr/bin:/bin HOME="$tmp" \
  "$python" "$checker" --timeout 60 -- "$rg" --version
echo "VS Code signature, jitless Node-mode, CLI and ripgrep checks passed."
