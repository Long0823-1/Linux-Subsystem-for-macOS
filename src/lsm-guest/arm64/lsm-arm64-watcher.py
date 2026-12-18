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
import subprocess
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


def inspect_executable(path):
    """Inspect slices without truncating large universal executables."""
    try:
        with open(path, "rb") as f:
            slices = C.macho_slices(f.read(4096), os.fstat(f.fileno()).st_size)
            archs = {s.arch for s in slices}
            arm = next((s for s in slices if s.arch in ("arm64e", "arm64")), None)
            x86 = next((s for s in slices if s.arch == "x86_64"), None)
            arm_main = False
            if arm:
                f.seek(arm.offset)
                # Load commands precede executable contents.
                arm_main = C.has_lc_main(f.read(min(arm.size, 1024 * 1024)))
            record = False
            if arm and x86:
                f.seek(x86.offset)
                remaining, overlap = x86.size, b""
                while remaining:
                    chunk = f.read(min(remaining, 1024 * 1024))
                    if not chunk:
                        break
                    if b"haoslice\x01" in overlap + chunk:
                        record = True
                        break
                    overlap = chunk[-8:]
                    remaining -= len(chunk)
            return archs, record, arm_main
    except (OSError, ValueError):
        return set(), False, False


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
    archs, record, _ = inspect_executable(main.executable)
    if archs & {"arm64", "arm64e"} and "x86_64" not in archs:
        return "arm64-only", "main executable arm64-only"
    if "x86_64" in archs:
        # A native or embedded main can coexist with arm64-only helpers.
        for m in members:
            if m.kind in ("main", "system-extension"):
                continue
            nested_archs, _, nested_main = inspect_executable(m.executable)
            if nested_archs & {"arm64", "arm64e"} and \
                    "x86_64" not in nested_archs and nested_main:
                return "arm64-only", "nested member updated: " + m.rel
    if "x86_64" in archs and record:
        return "embedded", "hao stub present"
    if "x86_64" in archs:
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


def bundle_ready(app):
    """Check the original seal before requesting preparation of a new app."""
    seal = os.path.join(app, "Contents", "_CodeSignature", "CodeResources")
    if not os.path.isfile(seal):
        return False
    exe = C.bundle_executable(app)
    if not exe:
        return False
    archs, _record, _main = inspect_executable(exe)
    arch = "arm64e" if "arm64e" in archs else "arm64"
    try:
        result = subprocess.run(
            ["/usr/bin/codesign", "--verify", "--strict", "--arch", arch, app],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=45)
        return result.returncode == 0
    except (OSError, subprocess.TimeoutExpired):
        return False


def process_app(app, check=False, pending=None):
    state, detail = classify_app(app)
    if check:
        if state == "arm64-only":
            log("arm64-only: %s (%s)" % (app, detail))
    elif pending is not None and (
            (state == "arm64-only" and detail == "main executable arm64-only"
             and not bundle_ready(app)) or
            (state == "not-arm64" and detail in
             ("no executable", "no main executable"))):
        # WatchPaths can fire while an app is still being copied.
        pending.append(app)
    elif state == "arm64-only":
        try:
            rid = request("prepare", app)
            log("requested prepare: %s (%s, %s)" % (app, detail, rid))
        except OSError as e:
            log("request failed (preparer daemon installed?): "
                "%s: %s" % (app, e))
    elif state in ("universal", "embedded") and not check:
        # Let the preparer check existing embedded seals and stale rows.
        try:
            request("prepare", app)
        except OSError:
            pass
    return app, state, detail


def scan(dirs, check=False, pending=None):
    results = []
    for d in dirs:
        if not os.path.isdir(d):
            continue
        for name in sorted(os.listdir(d)):
            app = os.path.join(d, name)
            if name.endswith(".app") and os.path.isdir(app) \
                    and not os.path.islink(app):
                results.append(process_app(app, check, pending))
    return results


def retry_pending(pending, delays=(2, 5, 10, 20, 40, 60)):
    """Retry incomplete copies without rescanning unrelated applications."""
    for delay in delays:
        if not pending:
            return
        time.sleep(delay)
        remaining = []
        for app in pending:
            if os.path.isdir(app) and not os.path.islink(app):
                process_app(app, pending=remaining)
        pending = remaining
    for app in pending:
        if os.path.isdir(app) and not os.path.islink(app) and \
                classify_app(app)[0] == "arm64-only":
            # Preserve the existing policy for unsealed apps. The privileged
            # preparer independently verifies any present resource seal.
            process_app(app)
        else:
            log("deferred incomplete app until next scan: " + app)


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    if os.environ.get("LSM_ARM64_FORCE") != "1" \
            and not os.access("/usr/libexec/hao", os.X_OK):
        return 0  # Tahoe no-op.
    check = "--check" in argv
    argv = [a for a in argv if a != "--check"]
    dirs = argv or ["/Applications", os.path.expanduser("~/Applications")]
    pending = None if check else []
    scan(dirs, check=check, pending=pending)
    if pending:
        retry_pending(pending)
    return 0


if __name__ == "__main__":
    sys.exit(main())
