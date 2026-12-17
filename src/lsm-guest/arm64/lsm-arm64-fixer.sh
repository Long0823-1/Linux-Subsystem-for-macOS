#!/bin/sh
# lsm-arm64-fixer: compatibility entry point, kept for existing
# LaunchAgent plists (com.lsm.arm64-fixer). The rename方式 (swap the
# main executable for an x86_64 launcher, re-sign the arm64 sibling
# ad hoc without entitlements, clear quarantine) is retired: it dropped
# sandbox/App Group/Keychain/TCC identity. This shim now runs the
# user watcher (lsm-arm64-watcher.py), which requests in-place
# hao-embed from the privileged preparer daemon. Entitlement-claiming
# apps are never rename-fallback'ed; see lsm-arm64-preparer.py.
#
# Usage: lsm-arm64-fixer.sh [--check] [dir ...]
set -u

if [ "${LSM_ARM64_FIXER_FORCE:-}" != "1" ] && [ ! -x /usr/libexec/hao ]; then
  exit 0  # Tahoe: no arm64 translation, complete no-op.
fi
export LSM_ARM64_FORCE=${LSM_ARM64_FIXER_FORCE:-${LSM_ARM64_FORCE:-}}

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
for py in /usr/local/lib/lsm/hao-embed/python/bin/python3 \
          "$SCRIPT_DIR/hao-embed-toolchain/python/bin/python3"; do
  if [ -x "$py" ]; then
    exec "$py" "$SCRIPT_DIR/lsm-arm64-watcher.py" "$@"
  fi
done
# System python3 is a CLT shim on a fresh guest (measured Phase 0);
# only use it if it actually runs.
if /usr/bin/python3 -c 'import sys' >/dev/null 2>&1; then
  exec /usr/bin/python3 "$SCRIPT_DIR/lsm-arm64-watcher.py" "$@"
fi
echo "$(date '+%Y-%m-%d %H:%M:%S') arm64 watcher held: no python runtime (hao-embed toolchain not installed)" \
  >> "$HOME/Library/Logs/lsm-arm64-watcher.log" 2>/dev/null || true
exit 0
