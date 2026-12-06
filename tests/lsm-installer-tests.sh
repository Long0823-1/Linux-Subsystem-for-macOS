#!/bin/sh
# install.sh: syntax, help, dry-run plan, terminal fallback reason.
set -eu
SCRIPT=${1:?usage: lsm-installer-tests.sh <install.sh>}
fail() { echo "FAIL: $*" >&2; exit 1; }
bash -n "$SCRIPT" || fail "bash -n"
out=$("$SCRIPT" --help)
echo "$out" | grep -q 'curl -fsSL https://raw.githubusercontent.com/Long0823-1/Linux-Subsystem-for-macOS/main/install.sh' \
  || fail "one-liner missing from --help"
out=$("$SCRIPT" --dry-run --no-gui --yes --prefix /tmp/lsm-test-prefix)
echo "$out" | grep -q 'Install dialog unavailable: --no-gui' || fail "fallback reason missing"
echo "$out" | grep -q 'dry-run' || fail "dry-run plan missing"
echo "$out" | grep -q '/tmp/lsm-test-prefix' || fail "prefix not honoured"
if "$SCRIPT" --bogus >/dev/null 2>&1; then fail "unknown option accepted"; fi
echo "lsm-installer-tests: all checks passed"
