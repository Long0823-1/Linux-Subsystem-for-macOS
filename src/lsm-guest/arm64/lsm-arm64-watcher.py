#!/usr/bin/env python3
"""lsm-arm64-watcher: user LaunchAgent half of arm64-only app support.

Scans /Applications and ~/Applications for arm64-only bundles (main
executable, or any nested helper/appex/xpc/login-item member), reports
the entitlement class, and asks the privileged preparer
(com.lsm.arm64-preparer LaunchDaemon) to hao-embed them in place by
dropping a JSON request into the sticky request directory. The
watcher never writes the identity registry and never modifies a
bundle itself; the preparer re-validates path, signature and bytes.

Update handling: an app whose main executable is arm64-only again
(updater replaced the embedded file), or whose nested member changed,
is re-requested; the preparer bumps the registry generation. An app
that became universal is also reported so stale registry rows drop.

Holds (quarantine-pending, entitlement-hold, toolchain-missing) are
surfaced in the log and via `status`; nothing is silently
rename-fallback'ed from here.

No-op without /usr/libexec/hao (Tahoe) unless LSM_ARM64_FORCE=1.
Usage: lsm-arm64-watcher.py [--check] [--status] [dir ...]
"""
import json
import os
import sys
import time
import uuid

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import lsm_arm64_common as C  # noqa: E402

STATE_DIR = os.environ.get(
    "LSM_ARM64_STATE_DIR", "/Library/Application Support/LSM")
LOG = os.environ.get(
    "LSM_ARM64_WATCHER_LOG",
    os.path.expanduser("~/Library/Logs/lsm-arm64-watcher.log"))


def log(msg):
    line = "%s %s" % (time.strftime("%Y-%m-%d %H:%M:%S"), msg)
    print(line)
    try:
        os.makedirs(os.path.dirname(LOG), exist_ok=True)
        with open(LOG, "a") as f:
            f.write(line + "\n")
    except OSError:
        pass


def read_head(path, limit=1 << 20):
    try:
        with open(path, "rb") as f:
            return f.read(limit)
    except OSError:
        return b""


def classify_app(app):
    """-> (state, detail). state: arm64-only | embedded | universal |
    not-arm64. Entitlement class is reported by the preparer (it runs
    codesign); the watcher only decides whether to request."""
    members = C.discover_members(app)
    if not members:
        return "not-arm64", "no executable"
    mains = [m for m in members if m.kind == "main"]
    if not mains:
        return "not-arm64", "no main executable"
    main = mains[0]
    data = read_head(main.executable, 64 << 20)
    if C.is_arm64_only(data):
        return "arm64-only", "main executable arm64-only"
    if C.has_x86_64(data) and C.has_hao_slice_record(data):
        # Embedded main; a nested member may still have been updated
        # back to arm64-only (partial updater).
        for m in members:
            if m.kind in ("main", "system-extension"):
                continue
            d = read_head(m.executable, 64 << 20)
            if C.is_arm64_only(d) and C.has_lc_main(d):
                return "arm64-only", "nested member updated: " + m.rel
        return "embedded", "hao stub present"
    if C.has_x86_64(data):
        return "universal", "native x86_64 slice"
    return "not-arm64", "no arm64 slice"


def request(action, app):
    req_dir = os.path.join(STATE_DIR, "requests")
    os.makedirs(req_dir, exist_ok=True)
    name = "%d-%s.json" % (os.getuid(), uuid.uuid4().hex[:16])
    tmp = os.path.join(req_dir, ".tmp-" + name)
    with open(tmp, "w") as f:
        json.dump({"action": action, "app": app,
                   "requested_at": int(time.time())}, f)
    os.rename(tmp, os.path.join(req_dir, name))
    return name


def scan(dirs, check=False):
    results = []
    for d in dirs:
        if not os.path.isdir(d):
            continue
        for name in sorted(os.listdir(d)):
            app = os.path.join(d, name)
            if not name.endswith(".app") or not os.path.isdir(app) \
                    or os.path.islink(app):
                continue
            state, detail = classify_app(app)
            results.append((app, state, detail))
            if state == "arm64-only":
                if check:
                    log("arm64-only: %s (%s)" % (app, detail))
                else:
                    try:
                        rid = request("prepare", app)
                        log("requested prepare: %s (%s, %s)"
                            % (app, detail, rid))
                    except OSError as e:
                        log("request failed (preparer daemon installed?): "
                            "%s: %s" % (app, e))
            elif state in ("universal", "embedded") and not check:
                # Universal: let the preparer drop stale rows if this
                # app was previously embedded. Embedded: let it
                # verify the seal/tamper state and repair a stub
                # whose slot -3 went stale after a partial-then-full
                # embed (fresh-install copy race); it returns
                # "already current" without touching the bundle
                # otherwise, so this cannot loop.
                try:
                    request("prepare", app)
                except OSError:
                    pass
    return results


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    if os.environ.get("LSM_ARM64_FORCE") != "1" \
            and not os.access("/usr/libexec/hao", os.X_OK):
        return 0  # Tahoe no-op.
    check = "--check" in argv
    argv = [a for a in argv if a != "--check"]
    dirs = argv or ["/Applications", os.path.expanduser("~/Applications")]
    scan(dirs, check=check)
    return 0


if __name__ == "__main__":
    sys.exit(main())
