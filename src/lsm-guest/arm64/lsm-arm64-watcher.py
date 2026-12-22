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

Re-request suppression: request filenames are deterministic per app,
so an app that is already queued cannot be queued twice. On top of
that the watcher remembers the bundle fingerprint (stat walk, see
lsm_arm64_common) and toolchain commit it last requested for each
app: an unchanged embedded/universal app is re-requested at most
once a day (seal/registry re-check, hao-runtime moves), an unchanged
arm64-only app at most once per retry window (holds such as
quarantine-pending or a missing toolchain still get retried). Any
bundle change re-requests immediately.

Holds (quarantine-pending, entitlement-hold, toolchain-missing) are
surfaced in the log and via `status`; nothing is silently
rename-fallback'ed from here. A quarantine-pending hold must not be
invisible, though: measured 2026-12-22, a downloaded arm64-only app
placed in /Applications only showed Finder's "not supported on this
Mac" error -- WatchPaths never fired for the copy, and once a manual
scan queued the request the preparer held it for approval that nobody
was ever asked for. So the LaunchAgent also polls every minute
(WatchPaths alone is not reliable), and a quarantined arm64-only app
gets an approval dialog in the user's GUI session: approving runs
`approve-quarantine` under macOS administrator authentication (the
user types their own password; it is never seen or stored here),
then re-queues prepare so the embed proceeds. Quarantine is still
never cleared silently -- the root approval record stays bound to
the exact executable bytes and quarantine value. Prompt spam is
bounded per bundle fingerprint + quarantine value: an approval is
not re-asked for the same bytes, a decline cools down for a day, a
dialog that times out (user away) for 30 minutes, and a failed or
cancelled password entry for 5 minutes. At most one dialog is shown
per watcher run. LSM_ARM64_NO_PROMPT=1 disables the dialog.

Approval embeds immediately (2026-12-22): the administrator-
authenticated command is approve-and-prepare, so the approval record
and the embed run back to back under the preparer's lock in one
process -- no re-queue for the preparer daemon's 30 s poll, which
left the app unopenable and invisible for ~70 s. The approval dialog
says to wait until preparation finishes, and a completion dialog is
shown when the embed is done (a failure dialog when prepare holds;
the approval record is kept either way).

No-op without /usr/libexec/hao (Tahoe) unless LSM_ARM64_FORCE=1.
Usage: lsm-arm64-watcher.py [--check] [--status] [dir ...]
"""
import hashlib
import json
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import lsm_arm64_common as C  # noqa: E402

STATE_DIR = os.environ.get(
    "LSM_ARM64_STATE_DIR", "/Library/Application Support/LSM")
LOG = os.environ.get(
    "LSM_ARM64_WATCHER_LOG",
    os.path.expanduser("~/Library/Logs/lsm-arm64-watcher.log"))
WATCHER_STATE = os.environ.get(
    "LSM_ARM64_WATCHER_STATE",
    os.path.expanduser(
        "~/Library/Application Support/LSM/arm64-watcher-state.json"))
TOOLCHAIN = os.environ.get(
    "LSM_ARM64_TOOLCHAIN", "/usr/local/lib/lsm/hao-embed")
# Unchanged-bundle re-request bounds (see module docstring).
EMBEDDED_RECHECK_SECONDS = 24 * 60 * 60
ARM64_RETRY_SECONDS = 5 * 60
# Quarantine approval prompt: installed preparer entry points (the
# approval must run as root, via macOS administrator authentication),
# and per-outcome re-prompt cooldowns for unchanged bytes.
PREPARER_PYTHON = os.environ.get(
    "LSM_ARM64_PREPARER_PYTHON",
    "/usr/local/lib/lsm/hao-embed/python/bin/python3")
PREPARER = os.environ.get(
    "LSM_ARM64_PREPARER", "/usr/local/lib/lsm/lsm-arm64-preparer.py")
OSASCRIPT = os.environ.get("LSM_ARM64_OSASCRIPT", "/usr/bin/osascript")
PROMPT_GIVE_UP_SECONDS = 300
PROMPT_COOLDOWN_SECONDS = {
    "declined": 24 * 60 * 60,
    "gave-up": 30 * 60,
    "auth-failed": 5 * 60,
    "prepare-failed": 30 * 60,
    "error": 5 * 60,
}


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
    """Queue one request; return its filename, or None when an
    identical request is already queued. The filename is
    deterministic per (uid, action, app) and published with link(2),
    which fails rather than replacing an existing queue entry, so
    duplicate scans can never grow the queue."""
    req_dir = os.path.join(STATE_DIR, "requests")
    os.makedirs(req_dir, exist_ok=True)
    name = C.request_name(os.getuid(), action, app)
    final = os.path.join(req_dir, name)
    if os.path.lexists(final):
        return None
    tmp = os.path.join(req_dir, ".tmp-%d-%s" % (os.getpid(), name))
    try:
        with open(tmp, "w") as f:
            json.dump({"action": action, "app": app,
                       "requested_at": int(time.time())}, f)
        try:
            os.link(tmp, final)
        except FileExistsError:
            return None
        return name
    finally:
        try:
            os.unlink(tmp)
        except OSError:
            pass


def toolchain_commit():
    try:
        with open(os.path.join(TOOLCHAIN, "toolchain.json")) as f:
            commit = json.load(f).get("hao_runtime_commit")
        return commit if isinstance(commit, str) else None
    except (OSError, ValueError):
        return None


def load_watcher_state():
    try:
        with open(WATCHER_STATE) as f:
            state = json.load(f)
        if isinstance(state, dict):
            return {k: v for k, v in state.items()
                    if isinstance(v, dict)}
    except (OSError, ValueError):
        pass
    return {}


def save_watcher_state(state):
    try:
        os.makedirs(os.path.dirname(WATCHER_STATE), exist_ok=True)
        tmp = WATCHER_STATE + ".tmp-%d" % os.getpid()
        with open(tmp, "w") as f:
            json.dump(state, f, sort_keys=True)
        os.rename(tmp, WATCHER_STATE)
    except OSError:
        pass


def _suppressed(state, app, app_state, fingerprint, commit, now):
    rec = state.get(app)
    if not rec or rec.get("fingerprint") != fingerprint \
            or rec.get("toolchain_commit") != commit \
            or rec.get("state") != app_state:
        return False
    age = now - rec.get("requested_at", 0)
    if app_state in ("embedded", "universal"):
        return age < EMBEDDED_RECHECK_SECONDS
    if app_state == "arm64-only":
        return age < ARM64_RETRY_SECONDS
    return False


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


def quarantine_value(app):
    """com.apple.quarantine xattr on the bundle or main executable,
    mirroring the preparer's check. Returns bytes or None."""
    for path in (app, C.bundle_executable(app) or app):
        try:
            if hasattr(os, "getxattr"):
                return os.getxattr(path, "com.apple.quarantine")
        except OSError:
            pass
        try:
            r = subprocess.run(
                ["/usr/bin/xattr", "-p", "com.apple.quarantine", path],
                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                timeout=10)
        except (OSError, subprocess.TimeoutExpired):
            continue
        if r.returncode == 0 and r.stdout.strip():
            return r.stdout.strip()
    return None


# The app path/name/uid travel via the environment, never string
# interpolation, so a bundle name cannot inject AppleScript or shell.
# "後で" is a plain button (not the cancel button) so that error
# -128 unambiguously means the administrator password dialog was
# cancelled, not the approval dialog itself. No `tell application
# "System Events"`: that raises an Automation TCC prompt for the
# responsible process (measured 2026-12-22); a top-level display
# dialog needs no such grant.
PROMPT_SCRIPT = """
set appPath to system attribute "LSM_PROMPT_APP"
set appName to system attribute "LSM_PROMPT_NAME"
set uid to system attribute "LSM_PROMPT_UID"
set dlg to display dialog "「" & appName & "」はダウンロードされたarm64アプリのため、このままでは開けません。" & return & return & "LSMで開けるように準備するには、隔離（quarantine）の解除承認が必要です。承認すると管理者パスワードの入力を求められ、そのまま準備（embed）が始まります。" & return & return & "準備が完了するまで（数十秒かかる場合があります）このままお待ちください。完了するとお知らせします。" buttons {"後で", "承認して準備"} default button "承認して準備" with title "LSM arm64アプリの承認" giving up after %d
if gave up of dlg then
  return "gave-up"
end if
if button returned of dlg is "後で" then
  return "declined"
end if
try
  do shell script "%s %s approve-and-prepare --uid " & uid & " " & quoted form of appPath with administrator privileges
on error errMsg number errNum
  if errNum is -60007 or errNum is -128 then
    return "auth-failed"
  end if
  display dialog "「" & appName & "」の準備に失敗しました。承認は記録されています。" & return & return & errMsg buttons {"OK"} default button "OK" with title "LSM arm64アプリの準備"
  return "prepare-failed"
end try
display dialog "「" & appName & "」の準備が完了しました。開けます。" buttons {"OK"} default button "OK" with title "LSM arm64アプリの準備"
return "approved"
"""


def run_quarantine_prompt(app):
    """Show the approval dialog; on approval the administrator-
    authenticated approve-and-prepare has already recorded the root
    approval AND finished the embed (the completion dialog is shown
    by the script). -> approved | declined | gave-up | auth-failed |
    prepare-failed | error. The password is entered into the macOS
    dialog only."""
    env = dict(os.environ)
    env["LSM_PROMPT_APP"] = app
    env["LSM_PROMPT_NAME"] = os.path.basename(app)[:-len(".app")] \
        if app.endswith(".app") else os.path.basename(app)
    env["LSM_PROMPT_UID"] = str(os.getuid())
    script = PROMPT_SCRIPT % (PROMPT_GIVE_UP_SECONDS,
                              PREPARER_PYTHON, PREPARER)
    try:
        r = subprocess.run(
            [OSASCRIPT, "-e", script], env=env,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            # Dialog wait + password + the embed itself (VS Code
            # measured tens of seconds; large bundles longer).
            timeout=PROMPT_GIVE_UP_SECONDS + 1800)
    except (OSError, subprocess.TimeoutExpired):
        return "gave-up"
    out = r.stdout.decode("utf-8", "replace").strip()
    if r.returncode == 0 and out in ("approved", "declined", "gave-up",
                                     "auth-failed", "prepare-failed"):
        return out
    err = r.stderr.decode("utf-8", "replace")
    # -60007: wrong administrator name/password. -128: the password
    # dialog was cancelled (see PROMPT_SCRIPT note).
    if "-60007" in err or "-128" in err:
        return "auth-failed"
    log("quarantine prompt failed for %s: %s" % (app, err.strip()))
    return "error"


def maybe_prompt_quarantine(app, fingerprint, watcher_state,
                            prompt_budget=None):
    """Ask for quarantine approval when an arm64-only app is held.
    Returns the prompt outcome, or None when no dialog was shown."""
    if watcher_state is None or os.environ.get("LSM_ARM64_NO_PROMPT") == "1":
        return None
    if prompt_budget is not None and prompt_budget[0] <= 0:
        return None
    if not (os.access(OSASCRIPT, os.X_OK)
            and os.path.isfile(PREPARER)
            and os.access(PREPARER_PYTHON, os.X_OK)):
        return None  # No GUI prompt path / preparer not installed.
    qval = quarantine_value(app)
    if qval is None:
        return None
    qhash = hashlib.sha256(qval).hexdigest()
    rec = watcher_state.setdefault(app, {})
    prev = rec.get("quarantine_prompt") or {}
    now = int(time.time())
    if prev.get("fingerprint") == fingerprint \
            and prev.get("quarantine_sha256") == qhash:
        outcome = prev.get("outcome")
        if outcome == "approved":
            return None  # Same bytes already approved; embed pending.
        cooldown = PROMPT_COOLDOWN_SECONDS.get(outcome)
        if cooldown is not None and now - prev.get("at", 0) < cooldown:
            return None
    if prompt_budget is not None:
        prompt_budget[0] -= 1
    log("quarantine approval prompt: " + app)
    outcome = run_quarantine_prompt(app)
    rec["quarantine_prompt"] = {
        "fingerprint": fingerprint,
        "quarantine_sha256": qhash,
        "outcome": outcome,
        "at": int(time.time()),
    }
    log("quarantine approval prompt outcome %s: %s" % (outcome, app))
    # No re-queue on approval: approve-and-prepare embedded the app
    # synchronously under the administrator authentication, so there
    # is nothing left for the preparer daemon's poll to do.
    return outcome



def process_app(app, check=False, pending=None, watcher_state=None,
                prompt_budget=None):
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
    elif state in ("arm64-only", "universal", "embedded"):
        # Let the preparer prepare, check existing embedded seals and
        # stale rows -- but not again for an unchanged bundle that
        # was already requested inside its recheck/retry window.
        fingerprint = C.bundle_stat_fingerprint(app)
        commit = toolchain_commit()
        now = int(time.time())
        if watcher_state is not None and _suppressed(
                watcher_state, app, state, fingerprint, commit, now):
            # Steady state: do not log every minute per app
            # (measured 2026-12-22: 3 lines/min forever). State
            # changes and requests below still log.
            pass
        else:
            try:
                rid = request("prepare", app)
                if rid is None:
                    log("already queued: %s (%s)" % (app, state))
                elif state == "arm64-only":
                    log("requested prepare: %s (%s, %s)"
                        % (app, detail, rid))
                if watcher_state is not None:
                    # Keep any quarantine_prompt record: replacing the
                    # whole record would forget a decline/approval and
                    # re-prompt on the next scan.
                    rec = watcher_state.setdefault(app, {})
                    rec.update({
                        "fingerprint": fingerprint,
                        "toolchain_commit": commit,
                        "state": state,
                        "requested_at": now,
                    })
            except OSError as e:
                if state == "arm64-only":
                    log("request failed (preparer daemon installed?): "
                        "%s: %s" % (app, e))
        if state == "arm64-only":
            # Even when the prepare request itself was suppressed as
            # unchanged, a quarantine hold still needs its approval
            # dialog -- that is the only user-visible path out.
            maybe_prompt_quarantine(app, fingerprint, watcher_state,
                                    prompt_budget)
    return app, state, detail


def scan(dirs, check=False, pending=None, watcher_state=None,
         prompt_budget=None):
    results = []
    for d in dirs:
        if not os.path.isdir(d):
            continue
        for name in sorted(os.listdir(d)):
            app = os.path.join(d, name)
            if name.endswith(".app") and os.path.isdir(app) \
                    and not os.path.islink(app):
                results.append(process_app(
                    app, check, pending, watcher_state, prompt_budget))
    return results


def retry_pending(pending, delays=(2, 5, 10, 20, 40, 60),
                  watcher_state=None, prompt_budget=None):
    """Retry incomplete copies without rescanning unrelated applications."""
    for delay in delays:
        if not pending:
            return
        time.sleep(delay)
        remaining = []
        for app in pending:
            if os.path.isdir(app) and not os.path.islink(app):
                process_app(app, pending=remaining,
                            watcher_state=watcher_state,
                            prompt_budget=prompt_budget)
        pending = remaining
    for app in pending:
        if os.path.isdir(app) and not os.path.islink(app) and \
                classify_app(app)[0] == "arm64-only":
            # Preserve the existing policy for unsealed apps. The privileged
            # preparer independently verifies any present resource seal.
            process_app(app, watcher_state=watcher_state,
                        prompt_budget=prompt_budget)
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
    watcher_state = None if check else load_watcher_state()
    prompt_budget = [1]  # At most one approval dialog per run.
    scan(dirs, check=check, pending=pending,
         watcher_state=watcher_state, prompt_budget=prompt_budget)
    if pending:
        retry_pending(pending, watcher_state=watcher_state,
                      prompt_budget=prompt_budget)
    if watcher_state is not None:
        for app in list(watcher_state):
            if not os.path.isdir(app):
                del watcher_state[app]
        save_watcher_state(watcher_state)
    return 0


if __name__ == "__main__":
    sys.exit(main())
