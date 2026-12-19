#!/bin/sh
# Verify the prepared GitHub Desktop bundle and its bundled Git.
set -eu
if [ "$#" -ne 1 ] || [ "$(id -u)" -eq 0 ]; then
  echo "Usage: run as the logged-in user: $0 /path/to/GitHub Desktop.app" >&2
  exit 2
fi
app=$(CDPATH= cd "$1" && pwd -P)
script_dir=$(CDPATH= cd "$(dirname "$0")" && pwd -P)
checker="$script_dir/lsm-arm64-runtime-check.py"
python=/usr/local/lib/lsm/hao-embed/python/bin/python3
git="$app/Contents/Resources/app/git/bin/git"
main="$app/Contents/MacOS/GitHub Desktop"
if [ ! -x "$git" ] || [ ! -x "$main" ] || [ ! -r "$checker" ] || [ ! -x "$python" ]; then
  echo "Bundled Git, main executable, runtime checker or guest Python is missing." >&2
  exit 1
fi
/usr/bin/codesign --verify --deep --strict --arch x86_64 "$app"
umask 077
tmp=$(mktemp -d "${TMPDIR:-/tmp}/lsm-github-desktop.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM
mkdir "$tmp/templates"
run_checked() {
  /usr/bin/env -i PATH=/usr/bin:/bin:/usr/sbin:/sbin HOME="$tmp" \
    XDG_CONFIG_HOME="$tmp" TMPDIR="$tmp" GIT_CONFIG_NOSYSTEM=1 \
    GIT_CONFIG_GLOBAL=/dev/null GIT_TEMPLATE_DIR="$tmp/templates" \
    GIT_AUTHOR_NAME=Test GIT_AUTHOR_EMAIL=test@example.invalid \
    GIT_COMMITTER_NAME=Test GIT_COMMITTER_EMAIL=test@example.invalid \
    "$python" "$checker" --timeout 60 -- "$@"
}
run_checked "$git" --version
run_checked "$git" init -q "$tmp/repo"
printf 'synthetic test\n' > "$tmp/repo/probe.txt"
run_checked "$git" -C "$tmp/repo" add probe.txt
run_checked "$git" -C "$tmp/repo" -c commit.gpgsign=false -c core.hooksPath=/dev/null commit -qm probe
run_checked "$git" -C "$tmp/repo" show HEAD:probe.txt
/usr/bin/env -i PATH=/usr/bin:/bin HOME="$tmp" GIT_CONFIG_NOSYSTEM=1 \
  GIT_CONFIG_GLOBAL=/dev/null "$git" -C "$tmp/repo" show HEAD:probe.txt > "$tmp/result"
cmp -s "$tmp/result" "$tmp/repo/probe.txt" || { echo "Content mismatch." >&2; exit 1; }
# The default V8 JIT path aborts with a Hao binding refusal because Hao
# does not run arm64 code generated at run time. Electron's Node mode
# with the process-local jitless setting executes JavaScript and edits
# files without Hao diagnostics. This does not verify GUI rendering.
js='const fs=require("fs");const p=process.env.HOME+"/node-edit.txt";fs.writeFileSync(p,"edited "+(40+2)+"\n");'
/usr/bin/env -i PATH=/usr/bin:/bin HOME="$tmp" TMPDIR="$tmp" \
  ELECTRON_RUN_AS_NODE=1 NODE_OPTIONS=--jitless \
  "$python" "$checker" --timeout 60 -- "$main" -e "$js"
printf 'edited 42\n' > "$tmp/node-expected.txt"
cmp -s "$tmp/node-edit.txt" "$tmp/node-expected.txt" || { echo "Node-mode edit mismatch." >&2; exit 1; }
echo "GitHub Desktop signature, bundled Git and jitless Node-mode checks passed."
