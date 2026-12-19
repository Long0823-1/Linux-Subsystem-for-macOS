#!/bin/sh
# Run as the logged-in user on GoldenGate against a prepared KeePassXC.app.
# Uses a disposable database and key. Does not change the app or system settings.
set -eu
if [ "$#" -ne 1 ]; then
  echo "Usage: $0 /path/to/KeePassXC.app" >&2
  exit 2
fi
if [ "$(id -u)" -eq 0 ]; then
  echo "Run as the logged-in user without sudo." >&2
  exit 2
fi
app=$1
cli="$app/Contents/MacOS/keepassxc-cli"
if [ ! -x "$cli" ]; then
  echo "KeePassXC CLI not found." >&2
  exit 1
fi
if ! /usr/bin/codesign --verify --deep --strict --arch x86_64 "$app"; then
  echo "Prepared x86_64 signature verification failed." >&2
  exit 1
fi
umask 077
tmp=$(mktemp -d "${TMPDIR:-/tmp}/lsm-keepassxc.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM
/usr/bin/openssl rand 32 > "$tmp/key"
if ! QT_ENABLE_REGEXP_JIT=0 "$cli" db-create --set-key-file "$tmp/key" -t 100 "$tmp/test.kdbx" >/dev/null 2>&1; then
  echo "Disposable database creation failed." >&2
  exit 1
fi
if ! QT_ENABLE_REGEXP_JIT=0 "$cli" ls --no-password --key-file "$tmp/key" "$tmp/test.kdbx" >/dev/null 2>&1; then
  echo "Disposable database read failed." >&2
  exit 1
fi
echo "KeePassXC x86_64 signature and CLI database test passed."
