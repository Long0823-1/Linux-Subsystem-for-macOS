#!/bin/sh
# Verify a prepared Zed bundle and exercise its bundled Git in a private temp directory.
set -eu
if [ "$#" -ne 1 ] || [ "$(id -u)" -eq 0 ]; then
  echo "Usage: run as the logged-in user: $0 /path/to/Zed.app" >&2
  exit 2
fi
app=$(CDPATH= cd "$1" && pwd -P)
script_dir=$(CDPATH= cd "$(dirname "$0")" && pwd -P)
checker="$script_dir/lsm-arm64-runtime-check.py"
python=/usr/local/lib/lsm/hao-embed/python/bin/python3
cli="$app/Contents/MacOS/cli"
git="$app/Contents/MacOS/git"
if [ ! -x "$cli" ] || [ ! -x "$git" ] || [ ! -r "$checker" ] || [ ! -x "$python" ]; then
  echo "Zed CLI, Git, runtime checker or guest Python is missing." >&2
  exit 1
fi
/usr/bin/codesign --verify --deep --strict --arch x86_64 "$app"
umask 077
tmp=$(mktemp -d "${TMPDIR:-/tmp}/lsm-zed.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM
mkdir "$tmp/templates"
# Isolate Git from inherited repository paths, configuration and hooks.
run_checked() {
  /usr/bin/env -i PATH=/usr/bin:/bin:/usr/sbin:/sbin HOME="$tmp" \
    XDG_CONFIG_HOME="$tmp" TMPDIR="$tmp" GIT_CONFIG_NOSYSTEM=1 \
    GIT_CONFIG_GLOBAL=/dev/null GIT_TEMPLATE_DIR="$tmp/templates" \
    GIT_AUTHOR_NAME=Test GIT_AUTHOR_EMAIL=test@example.invalid \
    GIT_COMMITTER_NAME=Test GIT_COMMITTER_EMAIL=test@example.invalid \
    "$python" "$checker" --timeout 60 -- "$@"
}
run_checked "$cli" --version
run_checked "$git" init -q "$tmp/repo"
printf 'synthetic test\n' > "$tmp/repo/probe.txt"
run_checked "$git" -C "$tmp/repo" add probe.txt
run_checked "$git" -C "$tmp/repo" -c commit.gpgsign=false -c core.hooksPath=/dev/null commit -qm probe
run_checked "$git" -C "$tmp/repo" show HEAD:probe.txt
/usr/bin/env -i PATH=/usr/bin:/bin HOME="$tmp" GIT_CONFIG_NOSYSTEM=1 \
  GIT_CONFIG_GLOBAL=/dev/null "$git" -C "$tmp/repo" show HEAD:probe.txt > "$tmp/result"
cmp -s "$tmp/result" "$tmp/repo/probe.txt" || { echo "Content mismatch." >&2; exit 1; }
echo "Zed signature, CLI and local Git checks passed."
