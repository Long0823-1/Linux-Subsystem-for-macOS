#!/usr/bin/env python3
"""lsm-arm64-preparer: privileged (root LaunchDaemon) half of arm64-only
app support on GoldenGate. See lsm_arm64_common.py and
arm64-entitlement-identity-design-20261217.md.

Replaces the rename fixer: arm64-only bundles are hao-embed'ed in
place (main + helpers/appex/xpc/login items), nested CodeResources
seals are updated, originals are kept content-addressed for revert,
and a root-owned identity registry (stub cdhash -> arm cdhash, team,
identifier, entitlement/profile hashes, generation) is published for
the Security.framework requirement bridge.

Security boundary (this process runs as root on user request):
  * request paths are normalized and must sit under an allowed root
    (/Applications, or the requesting user's ~/Applications) with no
    symlink component below the root;
  * the original signature is verified (codesign --verify --strict)
    and classified by anchor: only anchor-trusted apps (Developer ID /
    Mac App Store / Apple) get identity registry rows; unsigned or
    ad-hoc apps claiming restricted entitlements are held, never
    registered;
  * executables are read once through O_NOFOLLOW descriptors, embedded
    from a private snapshot, and replaced only if the name still holds
    the exact inode/bytes that were verified (TOCTOU); set-ID and
    hard-linked executables are refused;
  * the generated stub must keep the arm slices byte-for-byte, carry
    the original identifier and entitlements (plus hao's JIT pair),
    and contain the __hao_slice record naming the arm slice; anything
    else is refused and the original is left untouched;
  * no re-signing after embed (it would change the arm cdhash and
    break __hao_slice); CodeResources is edited in place between
    nested embed and main embed, helper requirements rewritten to
    the fat DR (stub OR arm cdhash);
  * existing TCC grants are migrated to that fat DR's csreq via the
    lsm-tcc-grant.sh pattern (csreq + TCC.db UPDATE of granted rows
    only; no new grants, no DR extraction from the embedded app);
  * quarantine is never cleared silently: a quarantined bundle is
    held until `approve-quarantine` records a root approval bound to
    the exact executable bytes and quarantine value;
  * if hao-embed is unavailable/fails, entitlement-claiming apps are
    held with a warning (never rename-fallback); entitlement-less
    apps may rename-fallback only with explicit opt-in
    (LSM_ARM64_RENAME_FALLBACK=1).

No-op without /usr/libexec/hao (Tahoe) unless LSM_ARM64_FORCE=1.

Usage:
  lsm-arm64-preparer.py prepare <app> [--dry-run]
  lsm-arm64-preparer.py revert <app>
  lsm-arm64-preparer.py status [--json] [app ...]
  lsm-arm64-preparer.py approve-quarantine <app>
  lsm-arm64-preparer.py approve-and-prepare <app>  # approve + embed now
  lsm-arm64-preparer.py serve          # process the request queue once
  lsm-arm64-preparer.py check-toolchain
"""
import argparse
import contextlib
import fcntl
import hashlib
import json
import os
import plistlib
import pwd
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
from xml.parsers.expat import ExpatError

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import lsm_arm64_common as C  # noqa: E402

STATE_DIR = os.environ.get(
    "LSM_ARM64_STATE_DIR", "/Library/Application Support/LSM")
TOOLCHAIN = os.environ.get(
    "LSM_ARM64_TOOLCHAIN", "/usr/local/lib/lsm/hao-embed")
REGISTRY_NAME = "hao-app-identities"
LAUNCH_ARGS_NAME = "hao-app-launch-args"
STATE_NAME = "arm64-state.json"
X86_CACHE = os.environ.get(
    "LSM_ARM64_X86_CACHE",
    "/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld")

TOOLCHAIN_FILES = (
    "hao-embed", "hao_codesig.py", "hao_fat.py", "hao_root.py",
    "hao_macho.py", "stub_identity_gate.py",
    "build/hao-stub", "build/front/stub.o",
    "build/libhao.dylib", "build/libhao_identity.dylib",
    "bin/ld64.lld", "bin/clang", "python/bin/python3",
    "sdk/libSystem.tbd", "toolchain.json",
)


_LOCK_DEPTH = [0]


@contextlib.contextmanager
def state_lock():
    """Serialize preparer runs (daemon serve vs CLI prepare/revert/
    approve): state JSON and the registry are whole-file rewrites, so
    concurrent runs would lose each other's rows. Reentrant within a
    process (serve_once calls prepare)."""
    if _LOCK_DEPTH[0]:
        _LOCK_DEPTH[0] += 1
        try:
            yield
        finally:
            _LOCK_DEPTH[0] -= 1
        return
    _safe_state_dir()
    fd = os.open(os.path.join(STATE_DIR, ".arm64-preparer.lock"),
                 os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW, 0o600)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        _LOCK_DEPTH[0] = 1
        try:
            yield
        finally:
            _LOCK_DEPTH[0] = 0
            fcntl.flock(fd, fcntl.LOCK_UN)
    finally:
        os.close(fd)


def log(msg):
    print("%s %s" % (time.strftime("%Y-%m-%d %H:%M:%S"), msg), flush=True)


class Hold(Exception):
    """Bundle held without modification; reason is user-visible."""


# ------------------------------------------------------------- runner
# All external tools go through here so tests can inject fakes.

class Runner:
    def run(self, argv, env=None):
        return subprocess.run(argv, capture_output=True, env=env)

    def codesign_info(self, path, arch):
        r = self.run(["codesign", "-dvvv", "--arch", arch, path])
        text = (r.stdout + r.stderr).decode("utf-8", "replace")
        info = {"authorities": []}
        for line in text.splitlines():
            if line.startswith("Identifier="):
                info["identifier"] = line.split("=", 1)[1].strip()
            elif line.startswith("TeamIdentifier="):
                info["team"] = line.split("=", 1)[1].strip()
            elif line.startswith("CDHash="):
                info["cdhash"] = line.split("=", 1)[1].strip().lower()
            elif line.startswith("Authority="):
                info["authorities"].append(line.split("=", 1)[1].strip())
            elif line.startswith("flags="):
                info["flags"] = line.split("=", 1)[1].strip()
        return info

    def codesign_verify(self, path, arch, requirement=None):
        argv = ["codesign", "--verify", "--strict", "--ignore-resources",
                "--arch", arch]
        if requirement:
            argv.append("-R=" + requirement)
        argv.append(path)
        return self.run(argv).returncode == 0

    def codesign_verify_seal(self, path, arch="x86_64"):
        # Full verification including the resource seal: catches a
        # stub whose slot -3 still binds a pre-reseal CodeResources
        # (partial embed, then nested members embedded in a later
        # pass resealed the top bundle; measured fresh-install
        # copy race, OBS generation 2 "invalid resource directory").
        argv = ["codesign", "--verify", "--strict", "--arch", arch, path]
        return self.run(argv).returncode == 0

    def entitlements(self, path, arch):
        try:
            r = self.run(["codesign", "-d", "--entitlements", "-", "--xml",
                          "--arch", arch, path])
        except OSError as exc:
            raise Hold("cannot read %s entitlements: %s" % (arch, exc)) from exc
        # A failed inspection must never be interpreted as an empty
        # entitlement set. In particular it must not enable rename fallback.
        if r.returncode != 0:
            raise Hold("codesign could not read %s entitlements" % arch)
        if not r.stdout.strip():
            return {}
        try:
            ent = plistlib.loads(r.stdout)
        except (ValueError, TypeError, ExpatError, plistlib.InvalidFileException) as exc:
            raise Hold("invalid %s entitlement plist" % arch) from exc
        if not isinstance(ent, dict):
            raise Hold("invalid %s entitlement dictionary" % arch)
        return ent

    def embed(self, snapshot_path, out_path):
        """Run hao-embed on a private snapshot. Returns (ok, detail)."""
        tc = check_toolchain()
        if not tc["ok"]:
            return False, "toolchain incomplete: " + ", ".join(tc["missing"])
        env = dict(os.environ)
        # python/bin first: bin/clang is a python shim and the guest
        # /usr/bin/python3 is a CLT shim with no interpreter behind it.
        env["PATH"] = os.pathsep.join([
            os.path.join(TOOLCHAIN, "python/bin"),
            os.path.join(TOOLCHAIN, "bin"),
            env.get("PATH", "")])
        env["LSM_HAO_TOOLCHAIN"] = TOOLCHAIN
        # Patched hao-embed links stubs with ld64.lld directly when
        # HAO_LD64_LLD is set; unpatched hao-embed ignores it and
        # goes through the bin/clang shim. Either way no CLT needed.
        env["HAO_LD64_LLD"] = os.path.join(TOOLCHAIN, "bin/ld64.lld")
        # hao-embed refuses a group/other-writable TMPDIR for its
        # code-signing work (root's default /private/tmp is 1777,
        # measured Phase 1); give it a private dir under the state
        # dir, which is root-owned and not group/other-writable.
        tmpdir = os.path.join(STATE_DIR, "tmp")
        os.makedirs(tmpdir, mode=0o700, exist_ok=True)
        os.chmod(tmpdir, 0o700)
        env["TMPDIR"] = tmpdir
        argv = [os.path.join(TOOLCHAIN, "python/bin/python3"),
                os.path.join(TOOLCHAIN, "hao-embed"),
                "--stub", os.path.join(TOOLCHAIN, "build/hao-stub"),
                "--x86-cache", X86_CACHE,
                "-o", out_path, snapshot_path]
        r = self.run(argv, env=env)
        if r.returncode != 0:
            detail = (r.stdout + r.stderr).decode("utf-8", "replace").strip()
            return False, "hao-embed failed: " + detail[-400:]
        return True, "embedded"

    def csreq_hex(self, requirement):
        """Compile a designated requirement to the csreq blob TCC
        stores (csreq -r=... -b file), as lsm-tcc-grant.sh does.
        Returns hex or None."""
        fd, path = tempfile.mkstemp(prefix="lsm-csreq-")
        os.close(fd)
        try:
            r = self.run(["csreq", "-r=" + requirement, "-b", path])
            if r.returncode != 0:
                return None
            with open(path, "rb") as f:
                blob = f.read()
            return blob.hex() if blob else None
        finally:
            try:
                os.unlink(path)
            except OSError:
                pass

    def sqlite(self, db, sql):
        r = self.run(["sqlite3", "-batch", "-bail", "-noheader", "-list", db, sql])
        if r.returncode != 0:
            return None
        return r.stdout.decode("utf-8", "replace")


RUNNER = Runner()


def anchor_class(info):
    """trusted | adhoc | unsigned, from codesign -dvvv fields."""
    auth = info.get("authorities") or []
    team = info.get("team")
    if auth and team and team != "not set":
        return "trusted"
    if auth and any(a.startswith(("Apple", "Software Signing")) for a in auth):
        return "trusted"
    if info.get("identifier"):
        return "adhoc"
    return "unsigned"


# ------------------------------------------------------------ toolchain

_TOOLCHAIN_CACHE = {}


def _toolchain_stat_key():
    key = []
    for rel in TOOLCHAIN_FILES:
        try:
            st = os.stat(os.path.join(TOOLCHAIN, rel))
            key.append((rel, st.st_size, st.st_mtime_ns))
        except OSError:
            key.append((rel, None, None))
    key.append(("x86-cache", os.path.isdir(X86_CACHE)))
    return tuple(key)


def check_toolchain():
    # Hashing every pinned toolchain file on every prepare made each
    # queued duplicate pay it again (serve polls every 30 s, one
    # process per poll, several apps per poll). The toolchain tree is
    # root-owned; reuse the verified result while every file's size
    # and mtime are unchanged, re-hash as soon as any of them moves.
    key = _toolchain_stat_key()
    cached = _TOOLCHAIN_CACHE.get("result")
    if cached is not None and _TOOLCHAIN_CACHE.get("key") == key:
        return dict(cached)
    result = _check_toolchain_uncached()
    _TOOLCHAIN_CACHE["key"] = key
    _TOOLCHAIN_CACHE["result"] = result
    return dict(result)


def _check_toolchain_uncached():
    missing = [f for f in TOOLCHAIN_FILES
               if not os.path.isfile(os.path.join(TOOLCHAIN, f))]
    commit = None
    manifest = os.path.join(TOOLCHAIN, "toolchain.json")
    # The Python executable is extracted from the pinned python.tar.gz
    # during installation, so current manifests do not list its extracted path.
    pinned = set(TOOLCHAIN_FILES) - {"toolchain.json", "python/bin/python3"}
    if os.path.isfile(manifest):
        try:
            with open(manifest) as f:
                data = json.load(f)
            if not isinstance(data, dict):
                raise ValueError("manifest")
            commit = data.get("hao_runtime_commit")
            if not isinstance(commit, str) or not re.fullmatch(r"[0-9a-f]{40}", commit):
                missing.append("toolchain.json(invalid-commit)")
            files = data.get("files")
            entries = {}
            if isinstance(files, list):
                for entry in files:
                    if not isinstance(entry, dict) or not isinstance(entry.get("path"), str):
                        raise ValueError("file entry")
                    rel = entry["path"]
                    if rel in entries:
                        raise ValueError("duplicate file entry")
                    entries[rel] = entry.get("sha256")
            elif isinstance(files, dict):
                entries = {rel: (value.get("sha256") if isinstance(value, dict) else value)
                           for rel, value in files.items()}
            else:
                raise ValueError("file list")
            for rel in sorted(pinned):
                want = entries.get(rel)
                if not isinstance(want, str) or not re.fullmatch(r"[0-9a-f]{64}", want):
                    missing.append(rel + "(unpinned)")
                    continue
                path = os.path.join(TOOLCHAIN, rel)
                if not os.path.isfile(path):
                    continue
                try:
                    digest = hashlib.sha256()
                    with open(path, "rb") as f:
                        for chunk in iter(lambda: f.read(1024 * 1024), b""):
                            digest.update(chunk)
                    if digest.hexdigest() != want:
                        missing.append(rel + "(hash-mismatch)")
                except OSError:
                    missing.append(rel + "(unreadable)")
        except (OSError, ValueError, TypeError):
            missing.append("toolchain.json(invalid-manifest)")
    if not os.path.isdir(X86_CACHE):
        missing.append("x86-cache:" + X86_CACHE)
    return {"ok": not missing, "missing": missing,
            "hao_runtime_commit": commit, "dir": TOOLCHAIN}


# ---------------------------------------------------------------- state

def _safe_state_dir(create=True):
    """State dir must be root-owned and not group/other-writable (the
    registry is a security boundary). When LSM_ARM64_STATE_DIR is set
    explicitly (tests / staged installs) the owner check is skipped
    but symlink/writability checks still apply."""
    d = STATE_DIR
    if os.path.islink(d):
        raise Hold("state dir is a symlink: " + d)
    if create:
        os.makedirs(d, mode=0o755, exist_ok=True)
    if not os.path.isdir(d):
        raise Hold("state dir missing: " + d)
    st = os.lstat(d)
    if st.st_mode & 0o022:
        raise Hold("state dir group/other-writable: " + d)
    if "LSM_ARM64_STATE_DIR" not in os.environ and st.st_uid != 0:
        raise Hold("state dir not root-owned: " + d)
    return d


def _atomic_write(path, data, mode=0o644, owner=None):
    d = os.path.dirname(path)
    fd, tmp = tempfile.mkstemp(dir=d, prefix=".tmp-")
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        os.chmod(tmp, mode)
        if owner is not None:
            try:
                os.chown(tmp, owner[0], owner[1])
            except OSError:
                pass
        os.rename(tmp, path)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise


def load_state():
    p = os.path.join(STATE_DIR, STATE_NAME)
    if os.path.isfile(p) and not os.path.islink(p):
        try:
            with open(p) as f:
                state = json.load(f)
            if isinstance(state, dict) and isinstance(state.get("bundles"), dict):
                return state
        except (OSError, ValueError):
            pass
    return {"bundles": {}}


def save_state(state):
    _safe_state_dir()
    _atomic_write(os.path.join(STATE_DIR, STATE_NAME),
                  (json.dumps(state, indent=1, sort_keys=True) + "\n").encode(),
                  0o600)
    publish_registry(state)


def publish_registry(state):
    rows = []
    for app, rec in state["bundles"].items():
        if rec.get("status") not in ("embedded", "partial-embedded"):
            continue
        for rel, m in rec.get("members", {}).items():
            if not m.get("registered"):
                continue
            if os.path.isabs(rel) or ".." in rel.split("/"):
                continue
            rows.append({
                "stub_cdhash": m["stub_cdhash"],
                "arm_cdhash": m["arm_cdhash"],
                "arch": m["arch"],
                "executable_path": os.path.join(app, rel),
                "bundle_id": C.registry_field(rec.get("bundle_id")),
                "signing_identifier": C.registry_field(m.get("identifier")),
                "team_id": C.registry_field(m.get("team"), 64),
                "entitlements_sha256": m.get("entitlements_sha256") or "-",
                "profile_sha256": m.get("profile_sha256")
                or rec.get("profile_sha256") or "-",
                "hao_runtime_commit": C.registry_commit(
                    rec.get("hao_runtime_commit")),
                "generation": rec.get("generation", 1),
            })
    # Two copies of the same app embed to identical stub cdhashes;
    # the identity reader drops duplicate observed rows, so publish
    # one row per stub (the reference slice bytes are identical).
    seen = set()
    deduped = []
    for r in sorted(rows, key=lambda r: r["executable_path"]):
        if r["stub_cdhash"] in seen:
            continue
        seen.add(r["stub_cdhash"])
        deduped.append(r)
    rows = deduped
    C.validate_registry(rows)
    _atomic_write(os.path.join(STATE_DIR, REGISTRY_NAME),
                  C.format_registry(rows).encode(), 0o644)
    publish_launch_args(state)
    return rows


def publish_launch_args(state):
    """Write hao-app-launch-args for embedded Electron bundles.

    libhao's stub entry (hao_self_main) reads this root-owned file and
    injects the recorded switches into argv, so Finder/open launches
    get the same flags scripts/lsm-electron-launch.sh passes. Only
    the bundle's main executable row is recorded; helpers inherit the
    switches from the main process like a normal Electron launch.
    """
    rows = []
    for app, rec in state["bundles"].items():
        if rec.get("status") not in ("embedded", "partial-embedded"):
            continue
        is_electron = os.path.isdir(os.path.join(
            app, "Contents", "Frameworks", "Electron Framework.framework"))
        args = C.electron_launch_args(rec.get("bundle_id"), is_electron)
        if not args:
            continue
        main_rel = rec.get("main_rel") or rec.get("main")
        if not main_rel:
            # Fall back to the shallowest registered member.
            members = [rel for rel, m in rec.get("members", {}).items()
                       if m.get("registered") and m.get("kind") == "main"]
            if not members:
                members = [rel for rel, m in rec.get("members", {}).items()
                           if m.get("registered")]
            if not members:
                continue
            main_rel = sorted(members, key=lambda r: (r.count("/"), r))[0]
        if os.path.isabs(main_rel) or ".." in main_rel.split("/"):
            continue
        rows.append((os.path.join(app, main_rel), args))
    rows.sort()
    _atomic_write(os.path.join(STATE_DIR, LAUNCH_ARGS_NAME),
                  C.format_launch_args(rows).encode(), 0o644)
    return rows


def keep_original(data):
    digest = C.sha256_hex(data)
    d = os.path.join(_safe_state_dir(), "arm64-originals")
    os.makedirs(d, mode=0o700, exist_ok=True)
    p = os.path.join(d, digest)
    if os.path.isfile(p) and not os.path.islink(p):
        with open(p, "rb") as f:
            if C.sha256_hex(f.read()) != digest:
                _atomic_write(p, data, 0o600)
    else:
        _atomic_write(p, data, 0o600)
    return digest


def original_bytes(digest):
    if not isinstance(digest, str) or not re.fullmatch(r"[0-9a-f]{64}", digest):
        raise Hold("invalid backup digest")
    p = os.path.join(STATE_DIR, "arm64-originals", digest)
    with open(p, "rb") as f:
        data = f.read()
    if C.sha256_hex(data) != digest:
        raise Hold("backup corrupted: " + digest)
    return data


# ------------------------------------------------------------- file IO

@contextlib.contextmanager
def open_parent(path):
    """Open each parent without following links, keeping the final dir open."""
    if not os.path.isabs(path) or path != os.path.normpath(path):
        raise Hold("non-canonical path: " + path)
    parts = path.split("/")[1:]
    if not parts or any(p in ("", ".", "..") for p in parts):
        raise Hold("invalid path: " + path)
    flags = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW
    fd = os.open("/", flags)
    try:
        for part in parts[:-1]:
            child = os.open(part, flags, dir_fd=fd)
            os.close(fd)
            fd = child
        yield fd, parts[-1]
    finally:
        os.close(fd)


def read_executable_at(parent, name, path):
    fd = os.open(name, os.O_RDONLY | os.O_NOFOLLOW, dir_fd=parent)
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode):
            raise Hold("not a regular file: " + path)
        if st.st_mode & 0o6000:
            raise Hold("set-ID executable refused: " + path)
        if st.st_nlink != 1:
            raise Hold("hard-linked executable refused: " + path)
        chunks = []
        while True:
            chunk = os.read(fd, 1 << 20)
            if not chunk:
                break
            chunks.append(chunk)
        return b"".join(chunks), st
    finally:
        os.close(fd)


def read_executable(path):
    """Read through no-follow descriptors; refuse set-ID and hard links."""
    with open_parent(path) as (parent, name):
        return read_executable_at(parent, name, path)


def replace_executable(path, data, expect_st, expect_sha):
    """Rename DATA over PATH only if PATH still holds the verified
    inode/bytes. Preserves mode and ownership of the original."""
    with open_parent(path) as (parent, name):
        cur_data, cur_st = read_executable_at(parent, name, path)
        if (cur_st.st_ino, cur_st.st_dev) != (expect_st.st_ino, expect_st.st_dev) \
                or C.sha256_hex(cur_data) != expect_sha:
            raise Hold("executable changed during prepare (TOCTOU): " + path)
        tmp = ".lsm-arm64-" + os.urandom(16).hex()
        fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW,
                     0o600, dir_fd=parent)
        try:
            with os.fdopen(fd, "wb") as f:
                f.write(data)
                f.flush()
                os.fsync(f.fileno())
                os.fchmod(f.fileno(), stat.S_IMODE(expect_st.st_mode))
                try:
                    os.fchown(f.fileno(), expect_st.st_uid, expect_st.st_gid)
                except OSError:
                    pass
            st2 = os.stat(name, dir_fd=parent, follow_symlinks=False)
            if (st2.st_ino, st2.st_dev) != (expect_st.st_ino, expect_st.st_dev):
                raise Hold("executable replaced during prepare: " + path)
            os.rename(tmp, name, src_dir_fd=parent, dst_dir_fd=parent)
        except BaseException:
            try:
                os.unlink(tmp, dir_fd=parent)
            except OSError:
                pass
            raise


def quarantine_value(app):
    """com.apple.quarantine xattr on the bundle or main executable."""
    for p in (app, C.bundle_executable(app) or app):
        try:
            if hasattr(os, "getxattr"):
                return os.getxattr(p, "com.apple.quarantine")
        except OSError:
            pass
        r = RUNNER.run(["xattr", "-p", "com.apple.quarantine", p])
        if r.returncode == 0 and r.stdout.strip():
            return r.stdout.strip()
    return None


def clear_quarantine(app):
    RUNNER.run(["xattr", "-dr", "com.apple.quarantine", app])


# --------------------------------------------------------------- prepare

def allowed_roots_for(requester_uid=None):
    roots = ["/Applications"]
    if requester_uid is not None:
        try:
            home = pwd.getpwuid(requester_uid).pw_dir
            roots.append(os.path.join(home, "Applications"))
        except KeyError:
            pass
    extra = os.environ.get("LSM_ARM64_ALLOWED_ROOTS")
    if extra:
        roots = [r for r in extra.split(":") if r]
    return roots


def _profile_sha256(app):
    p = os.path.join(app, "Contents", "embedded.provisionprofile")
    if os.path.isfile(p) and not os.path.islink(p):
        with open(p, "rb") as f:
            return C.sha256_hex(f.read())
    return "-"


def _verify_embedded(orig_data, new_data, orig_info, orig_ent, snapshot_out):
    """Stub must preserve arm slices byte-for-byte, identifier and
    entitlements (+hao pair), and carry __hao_slice. Returns stub info."""
    for sl in C.macho_slices(orig_data):
        match = [s for s in C.macho_slices(new_data)
                 if s.arch == sl.arch and s.offset is not None]
        if not match or C.slice_bytes(new_data, match[0]) != C.slice_bytes(orig_data, sl):
            raise Hold("hao-embed altered the %s slice; refusing" % sl.arch)
    if not C.has_x86_64(new_data):
        raise Hold("hao-embed produced no x86_64 slice; refusing")
    arm_cdhash = (orig_info.get("cdhash") or "").lower()
    record = b"haoslice\x01"
    bound = False
    pos = new_data.find(record)
    while pos >= 0:
        # record: magic(8) version(1) hash-type(1) pad(2) cdhash(20)
        if arm_cdhash and new_data[pos + 12:pos + 32].hex() == arm_cdhash:
            bound = True
            break
        pos = new_data.find(record, pos + 1)
    if not bound:
        raise Hold("stub __hao_slice record does not name the arm "
                   "cdhash; refusing (fake/stale stub?)")
    stub_info = RUNNER.codesign_info(snapshot_out, "x86_64")
    if orig_info.get("identifier") and \
            stub_info.get("identifier") != orig_info["identifier"]:
        raise Hold("stub identifier %r != original %r; refusing"
                   % (stub_info.get("identifier"), orig_info["identifier"]))
    if not RUNNER.codesign_verify(snapshot_out, "x86_64"):
        raise Hold("stub signature does not verify; refusing")
    stub_ent = RUNNER.entitlements(snapshot_out, "x86_64")
    extra = set(stub_ent) - set(orig_ent or {}) - C.HAO_ENTITLEMENTS
    if extra:
        raise Hold("stub claims entitlements the original did not: %s; "
                   "refusing" % ", ".join(sorted(extra)))
    for k, v in (orig_ent or {}).items():
        if stub_ent.get(k) != v:
            raise Hold("stub dropped/changed entitlement %s; refusing" % k)
    if not stub_info.get("cdhash"):
        raise Hold("stub has no cdhash; refusing")
    return stub_info


def _staged_bundle(staging, label, index, member):
    # Preserve the bundle name. Some Electron helpers omit
    # CFBundleExecutable and macOS derives it from the .app directory.
    return os.path.join(staging, "%s-%d" % (label, index),
                        os.path.basename(member.bundle))


def _snapshot_for_embed(staging, index, member, bundle_main, data,
                        orig_cr_bytes):
    """Snapshot path hao-embed can verify bound slots against.

    hao-embed checks the arm slice's special slots -1 (Info.plist)
    and -3 (CodeResources) against the bundle files beside
    Contents/MacOS/<exe>; a bare snapshot file fails with "signature
    binds a Info.plist (slot -1) that is not found" (measured
    Phase 1, OBS helpers). Mirror the bundle layout in staging:
    Contents/MacOS/<exe>, Contents/Info.plist, and the ORIGINAL
    CodeResources bytes the arm slice binds (the resealed file no
    longer matches the arm slot; the stub's slot -3 is re-bound to
    the resealed bytes after embed by _rebind_stub_slots)."""
    if member.executable != bundle_main:
        snap = os.path.join(staging, "snap-%d" % index)
        with open(snap, "wb") as f:
            f.write(data)
        return snap
    contents = os.path.join(_staged_bundle(staging, "snap", index, member),
                            "Contents")
    macos = os.path.join(contents, "MacOS")
    os.makedirs(macos)
    snap = os.path.join(macos, os.path.basename(member.executable))
    with open(snap, "wb") as f:
        f.write(data)
    info = os.path.join(member.bundle, "Contents", "Info.plist")
    if os.path.isfile(info) and not os.path.islink(info):
        shutil.copyfile(info, os.path.join(contents, "Info.plist"))
    if orig_cr_bytes is not None:
        seal = os.path.join(contents, "_CodeSignature")
        os.makedirs(seal)
        with open(os.path.join(seal, "CodeResources"), "wb") as f:
            f.write(orig_cr_bytes)
    return snap


def _rebind_stub_slots(new_data, member):
    """Re-bind the x86_64 stub's special slots to the bundle's
    CURRENT Info.plist / CodeResources (post-reseal). hao-embed
    binds the original seal the arm slice names; after nested
    embeds reseal CodeResources, the stub must name the final seal
    or full codesign verification of the running slice fails. Only
    slot hashes in the ad-hoc stub change (hao_codesig.
    bind_special_slots); the arm slice is byte-for-byte untouched.
    Returns possibly-updated fat bytes (same length)."""
    contents = os.path.join(member.bundle, "Contents")
    slots = {}
    info = os.path.join(contents, "Info.plist")
    if os.path.isfile(info) and not os.path.islink(info):
        with open(info, "rb") as f:
            slots[1] = f.read()
    cr = os.path.join(contents, "_CodeSignature", "CodeResources")
    if os.path.isfile(cr) and not os.path.islink(cr):
        with open(cr, "rb") as f:
            slots[3] = f.read()
    if not slots:
        return new_data
    x86 = [s for s in C.macho_slices(new_data) if s.arch == "x86_64"]
    if not x86:
        raise Hold("no x86_64 slice to re-bind: " + member.rel)
    sl = x86[0]
    thin = C.slice_bytes(new_data, sl)
    try:
        patched = C.bind_special_slots(thin, slots)
    except Exception as e:
        raise Hold("stub bound-slot re-bind failed for %s: %s"
                   % (member.rel, e))
    if len(patched) != len(thin):
        raise Hold("stub bound-slot re-bind changed slice size: "
                   + member.rel)
    return new_data[:sl.offset] + patched + new_data[sl.offset + sl.size:]


def _rebind_embedded_main(member, member_recs):
    """Re-bind an already-embedded bundle main's stub slots to the
    bundle's current CodeResources after a reseal changed it.
    Without this the stub keeps naming the pre-reseal seal and full
    codesign verification fails ("invalid resource directory"),
    even though the executable slices verify. Updates the recorded
    stub cdhash; returns True when bytes changed."""
    data, st = read_executable(member.executable)
    if not (C.has_x86_64(data) and C.has_hao_slice_record(data)):
        return False
    new_data = _rebind_stub_slots(data, member)
    if new_data == data:
        return False
    replace_executable(member.executable, new_data, st,
                       C.sha256_hex(data))
    rec = member_recs.get(member.rel)
    if rec is not None:
        info = RUNNER.codesign_info(member.executable, "x86_64")
        if info.get("cdhash"):
            rec["stub_cdhash"] = info["cdhash"]
    log("re-bound stub seal slots: " + member.executable)
    return True


def _verified_fingerprint(app, members, member_data):
    """Fingerprint of the exact bundle state that passed full
    verification: whole-bundle stat walk (any file added, removed,
    resized or retimed changes it) plus content hashes of every
    executable member and every CodeResources seal. The content
    hashes are the security-relevant part: a tampered or fake-stub
    executable changes the fingerprint even if its size and mtime
    are preserved, so it can never take the already-current fast
    path. Non-executable resources are covered by the stat walk and
    by the OS seal check at launch; the seal itself is re-verified
    whenever this fingerprint changes."""
    h = hashlib.sha256()
    h.update(C.bundle_stat_fingerprint(app).encode())
    for m in sorted(members, key=lambda m: m.rel):
        data = member_data.get(m.rel)
        if data is None:
            try:
                data, _st = read_executable(m.executable)
            except (Hold, OSError):
                h.update(("%s\0unreadable\0" % m.rel).encode())
                continue
        h.update(("%s\0%s\0" % (m.rel, C.sha256_hex(data))).encode())
    bundles = {app} | {m.bundle for m in members}
    for bundle in sorted(bundles):
        cr = os.path.join(bundle, "Contents", "_CodeSignature",
                          "CodeResources")
        rel = os.path.relpath(cr, app)
        if os.path.isfile(cr) and not os.path.islink(cr) \
                and C.contained_no_symlink(app, cr):
            with open(cr, "rb") as f:
                h.update(("%s\0%s\0" % (
                    rel, C.sha256_hex(f.read()))).encode())
        else:
            h.update(("%s\0missing\0" % rel).encode())
    return h.hexdigest()


def _current_fingerprint(app):
    return _verified_fingerprint(app, C.discover_members(app), {})


def prepare(app, requester_uid=None, dry_run=False):
    roots = allowed_roots_for(requester_uid)
    requested = app
    app = C.normalize_request_path(app, roots)
    if app is None:
        raise Hold("path outside allowed roots or symlinked: %s" % requested)
    _safe_state_dir()
    state = load_state()
    rec = state["bundles"].get(app, {})
    members = C.discover_members(app)
    if not members:
        raise Hold("no executable found in bundle: " + app)
    mains = [m for m in members if m.kind == "main"]
    if not mains:
        raise Hold("no main executable found in bundle: " + app)
    main = mains[0]
    main_data, _ = read_executable(main.executable)
    profile_sha = _profile_sha256(app)
    has_profile = profile_sha != "-"

    # Already embedded and current? (arm cdhash + toolchain commit match)
    tc = check_toolchain()
    if C.has_x86_64(main_data) and C.has_hao_slice_record(main_data) \
            and rec.get("status") in ("embedded", "partial-embedded"):
        # A nested member updated back to arm64-only (partial updater)
        # still needs embedding even though main is current.
        pending = []
        member_data = {}
        for m in members:
            d, _st = read_executable(m.executable)
            member_data[m.rel] = d
            if m.kind == "system-extension":
                continue
            if C.is_arm64_only(d) and C.has_lc_main(d):
                pending.append(m.rel)
        fingerprint = _verified_fingerprint(app, members, member_data)
        commit_current = rec.get("hao_runtime_commit") == \
            tc["hao_runtime_commit"]
        if not pending and commit_current and tc["ok"] and \
                rec.get("verified_fingerprint") == fingerprint:
            # Fast path: these exact member/seal bytes already passed
            # the full codesign verification below and nothing in the
            # bundle changed since. Re-verifying every member of
            # every duplicate request is what made the queue drain
            # slower than the watcher could refill it (run37).
            return {"app": app, "status": "embedded",
                    "detail": "already current",
                    "generation": rec.get("generation", 1)}
        # Tamper check: a fat file carrying a hao record is only
        # "already current" if its stub/arm cdhashes still match
        # the registry record. A flipped arm-slice byte otherwise
        # passes as current while hao refuses it at launch
        # (measured Phase 1 fake-stub probe).
        for rel, mrec in rec.get("members", {}).items():
            exe = os.path.join(app, rel)
            if not os.path.isfile(exe) or os.path.islink(exe):
                continue
            with open(exe, "rb") as f:
                d = f.read()
            if not (C.has_x86_64(d) and C.has_hao_slice_record(d)):
                continue
            arm = C.arm_slice(d)
            if arm is None:
                continue
            stub_now = RUNNER.codesign_info(exe, "x86_64").get("cdhash")
            arm_now = RUNNER.codesign_info(exe, arm.arch).get("cdhash")
            if (mrec.get("stub_cdhash") and stub_now
                    and stub_now != mrec["stub_cdhash"]) or \
                    (mrec.get("arm_cdhash") and arm_now
                     and arm_now != mrec["arm_cdhash"]):
                raise Hold("embedded executable changed since prepare "
                           "(stub/arm cdhash mismatch): " + rel)
            # cdhash alone misses code-page edits (it hashes the
            # CodeDirectory, not the pages): verify both slices.
            if not RUNNER.codesign_verify(exe, "x86_64") or \
                    not RUNNER.codesign_verify(exe, arm.arch):
                raise Hold("embedded executable signature does not "
                           "verify (tampered since prepare): " + rel)
        if not commit_current and tc["ok"]:
            pass  # fall through to the hold below
        elif not pending and commit_current and tc["ok"] and \
                not RUNNER.codesign_verify_seal(app):
            # Seal broken by an earlier partial-then-full embed
            # (top CodeResources resealed after main was embedded):
            # re-bind the main stub to the current seal in place.
            if dry_run:
                return {"app": app, "status": "dry-run",
                        "action": "repair-seal"}
            member_recs = dict(rec.get("members", {}))
            if not _rebind_embedded_main(main, member_recs) or \
                    not RUNNER.codesign_verify_seal(app):
                raise Hold("embedded bundle seal does not verify and "
                           "stub re-bind did not repair it: " + app)
            generation = int(rec.get("generation", 0)) + 1
            main_rec = member_recs.get(main.rel, {})
            tcc = migrate_tcc_grants(
                app, C.bundle_id(app), main.rel,
                main_rec.get("stub_cdhash"), main_rec.get("arm_cdhash"),
                requester_uid=requester_uid)
            rec.update({"status": "embedded", "generation": generation,
                        "members": member_recs, "tcc_migration": tcc,
                        "verified_fingerprint":
                            _current_fingerprint(app),
                        "updated": int(time.time())})
            state["bundles"][app] = rec
            if not dry_run:
                save_state(state)
            log("repaired bundle seal %s (generation %d)"
                % (app, generation))
            return {"app": app, "status": "embedded",
                    "detail": "seal repaired (stub re-bound)",
                    "generation": generation,
                    "members": sorted(member_recs)}
        elif not pending:
            if commit_current and tc["ok"] and not dry_run:
                # Full verification (member cdhashes, both slices and
                # the bundle seal) just passed for this fingerprint;
                # remember it so the next duplicate request is cheap.
                # States recorded before this field existed take this
                # path once and are fast afterwards.
                rec["verified_fingerprint"] = fingerprint
                state["bundles"][app] = rec
                save_state(state)
            return {"app": app, "status": "embedded",
                    "detail": "already current" if commit_current else
                    "already embedded (toolchain unavailable; not "
                    "re-embedding)",
                    "generation": rec.get("generation", 1)}
        if not commit_current and tc["ok"]:
            # hao-runtime moved: stubs must be rebuilt. The embedded
            # files are fat, so re-embed from the recorded originals
            # is required; without them, hold rather than embed a fat
            # file again.
            raise Hold("hao-runtime commit changed (%s -> %s); revert "
                       "and re-prepare %s"
                       % (rec.get("hao_runtime_commit"),
                          tc["hao_runtime_commit"], app))
    if C.has_x86_64(main_data) and not C.has_hao_slice_record(main_data):
        # A native main cannot have its resource seal rebound by hao.
        # Do not modify a bundle containing arm64-only nested executables:
        # resealing it would invalidate the native main's signature.
        pending = []
        for m in members:
            if m.kind in ("main", "system-extension"):
                continue
            data, _st = read_executable(m.executable)
            if C.is_arm64_only(data) and C.has_lc_main(data):
                pending.append(m.rel)
        # Native/universal update: drop stale identity rows.
        resolved_hold = rec.get("status") == "held" and \
            rec.get("hold_reason", "").startswith(
                "native main with arm64-only nested executables")
        superseded = rec.get("status") in ("embedded", "partial-embedded") \
            or resolved_hold
        if superseded:
            rec["status"] = "superseded-universal"
            rec.pop("hold_reason", None)
            state["bundles"][app] = rec
        if pending:
            reason = ("native main with arm64-only nested executables "
                      "(resource seal cannot be rebound): " + ", ".join(pending))
            _record_hold(state, app, rec, "held", reason, dry_run)
            raise Hold(reason)
        if superseded:
            if not dry_run:
                save_state(state)
            return {"app": app, "status": "superseded-universal",
                    "detail": "app updated to universal; registry rows dropped"}
        return {"app": app, "status": "universal", "detail": "native x86_64 slice present"}

    # Quarantine gate: never clear silently.
    qval = quarantine_value(app)
    approval = rec.get("quarantine_approval")
    if qval is not None:
        bound = approval and approval.get("exe_sha256") == C.sha256_hex(main_data) \
            and approval.get("quarantine_sha256") == C.sha256_hex(qval)
        if not bound:
            _record_hold(state, app, rec, "quarantine-pending",
                         "quarantined bundle held; run approve-quarantine "
                         "after reviewing the app (quarantine is never "
                         "cleared silently)", dry_run)
            raise Hold("quarantine-pending: %s (approval required)" % app)

    # Classify every arm64-only member before touching anything.
    plan = []
    warnings = []
    resource_seal_verified = False
    seal_dir = os.path.join(app, "Contents", "_CodeSignature")
    if C.is_arm64_only(main_data) and os.path.lexists(seal_dir):
        seal = os.path.join(seal_dir, "CodeResources")
        arch = C.arm_slice(main_data).arch
        if not C.contained_no_symlink(app, seal) or not os.path.isfile(seal) or \
                not RUNNER.codesign_verify_seal(app, arch):
            reason = "original app resource seal is incomplete or invalid"
            _record_hold(state, app, rec, "held", reason, dry_run)
            raise Hold(reason + ": " + app)
        resource_seal_verified = True
    for m in members:
        data, st = read_executable(m.executable)
        if not C.is_arm64_only(data):
            continue
        if not C.has_lc_main(data):
            continue
        if m.kind == "resource-helper":
            if not C.resource_hash_matches(app, m.executable, data):
                raise Hold("resource helper does not match the app seal: " + m.rel)
            if not resource_seal_verified:
                arch = "x86_64" if C.has_x86_64(main_data) else \
                    C.arm_slice(main_data).arch
                if not RUNNER.codesign_verify_seal(app, arch):
                    raise Hold("app resource seal does not verify: " + app)
                resource_seal_verified = True
        arm = C.arm_slice(data)
        # Identifier/team/cdhash/entitlements come from a private
        # snapshot of the exact bytes that will be embedded, never
        # from the (swappable) path; the anchor check runs on the
        # path and the path bytes are re-verified afterwards.
        snap_dir = tempfile.mkdtemp(prefix="lsm-arm64-snap-",
                                    dir=_safe_state_dir())
        os.chmod(snap_dir, 0o700)
        try:
            snap = os.path.join(snap_dir, "exe")
            with open(snap, "wb") as f:
                f.write(data)
            info = RUNNER.codesign_info(snap, arm.arch)
            ent = RUNNER.entitlements(snap, arm.arch)
        finally:
            shutil.rmtree(snap_dir, ignore_errors=True)
        member_profile = _profile_sha256(m.bundle)
        eclass = C.classify_entitlements(
            ent, member_profile != "-" or (has_profile and m.kind == "main"))
        anchor = anchor_class(info)
        if m.kind == "system-extension":
            warnings.append("system-extension %s left unembedded "
                            "(activation unsupported in Phase 1)" % m.rel)
            continue
        if anchor != "trusted":
            if eclass in ("restricted", "provisioned"):
                raise Hold("%s: %s signature claiming %s entitlements; "
                           "identity registration refused"
                           % (m.rel, anchor, eclass))
            warnings.append("%s: %s signature; embedded without identity "
                            "registry row" % (m.rel, anchor))
        elif not RUNNER.codesign_verify(m.executable, arm.arch,
                                         "anchor trusted"):
            raise Hold("%s: original signature does not verify against "
                       "anchor trusted; refusing" % m.rel)
        again, _st2 = read_executable(m.executable)
        if C.sha256_hex(again) != C.sha256_hex(data):
            raise Hold("%s: executable changed during classification "
                       "(TOCTOU)" % m.rel)
        plan.append({"member": m, "data": data, "st": st, "arch": arm.arch,
                     "info": info, "ent": ent, "eclass": eclass,
                     "anchor": anchor, "profile_sha256": member_profile})
    if not plan:
        return {"app": app, "status": "nothing-to-do",
                "detail": "no arm64-only LC_MAIN members", "warnings": warnings}

    severity = {"none": 0, "public": 1, "restricted": 2, "provisioned": 3}
    main_class = max((p["eclass"] for p in plan),
                     key=lambda c: severity[c], default="none")
    if not any(p["member"].kind == "main" for p in plan):
        # Rename fallback swaps the MAIN executable; with main not in
        # the plan (e.g. universal main, arm64-only helper) it would
        # break a working main and drop the helper's entitlements.
        main_class = "public" if main_class == "none" else main_class
    action, reason = C.fallback_decision(
        main_class, tc["ok"],
        os.environ.get("LSM_ARM64_RENAME_FALLBACK") == "1")
    if action == "hold":
        _record_hold(state, app, rec, "held", reason, dry_run)
        raise Hold(reason + ": " + app)
    if dry_run:
        return {"app": app, "status": "dry-run", "action": action,
                "members": [p["member"].rel for p in plan],
                "entitlement_class": main_class, "warnings": warnings}
    if action == "rename-fallback":
        return _rename_fallback(app, main, state, rec, reason)

    # Fixed order (measured requirement): embed nested members,
    # update CodeResources (helper requirement -> fat DR), then embed
    # the main executable last so hao-embed binds slot -3 to the
    # UPDATED CodeResources. No re-signing after embed, ever: it
    # re-signs both fat slices, changes the arm cdhash, and hao
    # refuses the stub on __hao_slice mismatch.
    generation = int(rec.get("generation", 0)) + 1
    if generation > 9999999999:
        generation = 1
    changed = {}       # executable path -> (new_bytes, stub_cdhash, arm_cdhash)
    # Carry over members from a previous generation that are still
    # embedded (partial update replaced only some executables); their
    # registry rows must survive the generation bump.
    member_recs = {}
    for rel, m in rec.get("members", {}).items():
        if os.path.isabs(rel) or ".." in rel.split("/"):
            raise Hold("bad recorded member path: " + rel)
        exe = os.path.join(app, rel)
        if not C.contained_no_symlink(app, exe):
            raise Hold("member path escapes bundle: " + rel)
        if os.path.isfile(exe) and not os.path.islink(exe):
            with open(exe, "rb") as f:
                data = f.read()
            if C.has_x86_64(data) and C.has_hao_slice_record(data):
                member_recs[rel] = m
    cr_backups = dict(rec.get("coderesources", {}))
    bundles = []
    for p in plan:
        if p["member"].bundle not in bundles:
            bundles.append(p["member"].bundle)
    bundles.sort(key=lambda b: -b.count("/"))
    staging = tempfile.mkdtemp(prefix="lsm-arm64-", dir=_safe_state_dir())
    os.chmod(staging, 0o700)

    def persist_progress(status):
        rec.update({
            "status": status, "generation": generation,
            "bundle_id": C.bundle_id(app), "profile_sha256": profile_sha,
            "hao_runtime_commit": tc["hao_runtime_commit"],
            "members": member_recs, "coderesources": cr_backups,
            "warnings": warnings, "updated": int(time.time()),
        })
        state["bundles"][app] = rec
        save_state(state)

    try:
        for bundle in bundles:
            todo = [p for p in plan if p["member"].bundle == bundle]
            bundle_main = C.bundle_executable(bundle)
            todo.sort(key=lambda p: p["member"].executable == bundle_main)
            for p in todo:
                m = p["member"]
                if m.executable == bundle_main:
                    # This bundle's seal must be final before its main
                    # executable is embedded (slot -3 binds it) --
                    # for nested appex/xpc/helper bundles too, not
                    # only the top app.
                    _reseal(app, bundle, changed, cr_backups)
                orig_cr = None
                if m.executable == bundle_main:
                    cr_path = os.path.join(
                        bundle, "Contents", "_CodeSignature",
                        "CodeResources")
                    key = os.path.relpath(cr_path, app)
                    if key in cr_backups:
                        orig_cr = original_bytes(cr_backups[key])
                    elif os.path.isfile(cr_path) \
                            and not os.path.islink(cr_path):
                        with open(cr_path, "rb") as f:
                            orig_cr = f.read()
                snap = _snapshot_for_embed(
                    staging, len(changed), m, bundle_main, p["data"],
                    orig_cr)
                if m.executable == bundle_main:
                    # The output must sit in a mirrored bundle under
                    # the executable's own name: codesign verifies
                    # the Info.plist slot against the bundle beside
                    # Contents/MacOS/<name>, and a "<name>.out" file
                    # fails with "invalid Info.plist" (measured
                    # Phase 1, OBS helpers).
                    out_bundle = _staged_bundle(staging, "out", len(changed), m)
                    snap_bundle = _staged_bundle(staging, "snap", len(changed), m)
                    out_dir = os.path.join(out_bundle, "Contents", "MacOS")
                    os.makedirs(out_dir)
                    out = os.path.join(
                        out_dir, os.path.basename(m.executable))
                    for rel in ("Info.plist",
                                "_CodeSignature/CodeResources"):
                        src = os.path.join(snap_bundle, "Contents", rel)
                        if os.path.isfile(src):
                            dst = os.path.join(out_bundle, "Contents", rel)
                            os.makedirs(os.path.dirname(dst),
                                        exist_ok=True)
                            shutil.copyfile(src, dst)
                else:
                    out = snap + ".out"
                ok, detail = RUNNER.embed(snap, out)
                if not ok:
                    act, rsn = C.fallback_decision(
                        p["eclass"], False,
                        os.environ.get("LSM_ARM64_RENAME_FALLBACK") == "1")
                    rec["hold_reason"] = "%s: %s (%s)" % (m.rel, detail, rsn)
                    persist_progress(
                        "partial-embedded" if member_recs else "held")
                    raise Hold("%s: %s" % (m.rel, detail))
                with open(out, "rb") as f:
                    new_data = f.read()
                if m.executable == bundle_main:
                    new_data = _rebind_stub_slots(new_data, m)
                    with open(out, "wb") as f:
                        f.write(new_data)
                stub_info = _verify_embedded(p["data"], new_data, p["info"],
                                             p["ent"], out)
                keep_original(p["data"])
                replace_executable(m.executable, new_data, p["st"],
                                  C.sha256_hex(p["data"]))
                # Invariant: arm cdhash must be unchanged after
                # install (a re-sign would change it and break
                # __hao_slice). Roll back if it moved.
                arm_now = RUNNER.codesign_info(m.executable, p["arch"])
                if p["info"].get("cdhash") and \
                        arm_now.get("cdhash") != p["info"]["cdhash"]:
                    cur, st = read_executable(m.executable)
                    replace_executable(m.executable, p["data"], st,
                                       C.sha256_hex(cur))
                    raise Hold("%s: arm cdhash changed during embed "
                               "(re-sign?); rolled back" % m.rel)
                changed[m.executable] = (new_data, stub_info["cdhash"],
                                         p["info"].get("cdhash"))
                member_recs[m.rel] = {
                    "kind": m.kind, "arch": p["arch"],
                    "orig_sha256": C.sha256_hex(p["data"]),
                    "stub_cdhash": stub_info["cdhash"],
                    "arm_cdhash": p["info"].get("cdhash"),
                    "identifier": p["info"].get("identifier"),
                    "team": p["info"].get("team"),
                    "entitlements_sha256": C.entitlements_sha256(p["ent"]),
                    "entitlement_class": p["eclass"],
                    "profile_sha256": p.get("profile_sha256"),
                    "registered": p["anchor"] == "trusted"
                    and bool(p["info"].get("cdhash")),
                }
        # Seals over nested members when a bundle's main was not
        # embedded in this pass (e.g. main already universal or
        # already embedded, helper updated): reseal every bundle,
        # deepest first, so intermediate seals match final bytes.
        if main.executable not in changed:
            for bundle in bundles:
                _reseal(app, bundle, changed, cr_backups)
            _reseal(app, app, changed, cr_backups)
            # The reseals above changed CodeResources that
            # already-embedded bundle mains bind in stub slot -3;
            # re-bind them or full verification of the running
            # slice fails (partial-then-full embed, measured OBS
            # fresh-install copy race). Deepest bundles first so a
            # nested rebind does not stale an outer seal entry:
            # outer CR entries name nested executables by hash, so
            # rebind nested mains, reseal outer bundles again, then
            # rebind the top main last.
            nested = [m for m in members
                      if m.kind != "main"
                      and m.executable == C.bundle_executable(m.bundle)
                      and m.executable not in changed]
            nested.sort(key=lambda m: -m.bundle.count("/"))
            rebound = False
            for m in nested:
                if _rebind_embedded_main(m, member_recs):
                    rebound = True
                    data, _st = read_executable(m.executable)
                    mrec = member_recs.get(m.rel, {})
                    changed[m.executable] = (
                        data, mrec.get("stub_cdhash"),
                        mrec.get("arm_cdhash"))
            if rebound:
                for bundle in bundles:
                    _reseal(app, bundle, changed, cr_backups)
                _reseal(app, app, changed, cr_backups)
            _rebind_embedded_main(main, member_recs)
    except BaseException:
        # Members already replaced keep their registry rows and
        # revert records; a mid-loop failure must not strand an
        # embedded executable with no state.
        if changed:
            try:
                rec["hold_reason"] = "partial embed; re-run prepare"
                persist_progress("partial-embedded")
            except Exception:
                pass
        raise
    finally:
        shutil.rmtree(staging, ignore_errors=True)

    if qval is not None:
        clear_quarantine(app)
        rec["quarantine_cleared"] = {
            "at": int(time.time()), "approval": approval}
        rec.pop("quarantine_approval", None)
        log("quarantine cleared under approval record: " + app)

    main_rec = member_recs.get(main.rel, {})
    tcc = migrate_tcc_grants(app, C.bundle_id(app), main.rel,
                             main_rec.get("stub_cdhash"),
                             main_rec.get("arm_cdhash"),
                             requester_uid=requester_uid)
    # Record the verified fingerprint only when the finished bundle
    # seal verifies; a broken seal must keep taking the full path
    # (which repairs it) instead of being blessed as current.
    verified = _current_fingerprint(app) \
        if RUNNER.codesign_verify_seal(app) else None
    rec.update({
        "status": "embedded", "generation": generation,
        "tcc_migration": tcc,
        "bundle_id": C.bundle_id(app), "profile_sha256": profile_sha,
        "hao_runtime_commit": tc["hao_runtime_commit"],
        "members": member_recs, "coderesources": cr_backups,
        "verified_fingerprint": verified,
        "warnings": warnings, "updated": int(time.time()),
    })
    rec.pop("hold_reason", None)
    state["bundles"][app] = rec
    save_state(state)
    log("embedded %s (%d members, generation %d)"
        % (app, len(member_recs), generation))
    return {"app": app, "status": "embedded", "generation": generation,
            "members": sorted(member_recs), "warnings": warnings}


def _reseal(app, bundle, changed, cr_backups):
    cr_path = os.path.join(bundle, "Contents", "_CodeSignature",
                           "CodeResources")
    if not os.path.isfile(cr_path) or os.path.islink(cr_path):
        return
    if not C.contained_no_symlink(app, cr_path):
        return
    entries = {}
    for exe, (data, cdhash, arm_cdhash) in changed.items():
        rel = C.coderesources_relpath(bundle, exe)
        if rel and rel != os.path.relpath(
                C.bundle_executable(bundle) or "", os.path.join(bundle, "Contents")):
            entries[rel] = (data, cdhash, arm_cdhash)
            # Nested bundles are sealed by their bundle-directory
            # entry (PlugIns/X.appex), not by the executable path:
            # rewrite that entry's requirement to the fat DR too.
            parts = rel.split("/")
            for i, comp in enumerate(parts[:-1]):
                if comp.endswith((".appex", ".xpc", ".app",
                                  ".systemextension")):
                    entries["/".join(parts[:i + 1])] = (None, cdhash,
                                                        arm_cdhash)
                    break
    if not entries:
        return
    orig, st = read_executable(cr_path)
    key = os.path.relpath(cr_path, app)
    if key not in cr_backups:
        cr_backups[key] = keep_original(orig)
    new = C.reseal_coderesources(orig, entries)
    if new != orig:
        replace_executable(cr_path, new, st, C.sha256_hex(orig))
        log("resealed CodeResources: " + cr_path)


def _record_hold(state, app, rec, status, reason, dry_run):
    if dry_run:
        return
    rec = dict(rec)
    if rec.get("status") in ("embedded", "partial-embedded") and \
            rec.get("members"):
        # Keep publishing the existing rows; only note the hold.
        rec["hold_reason"] = reason
        rec["updated"] = int(time.time())
        state["bundles"][app] = rec
        save_state(state)
        log("%s (rows kept): %s (%s)" % (status, app, reason))
        return
    rec["status"] = status
    rec["hold_reason"] = reason
    rec["updated"] = int(time.time())
    state["bundles"][app] = rec
    save_state(state)
    log("%s: %s (%s)" % (status, app, reason))


def _rename_fallback(app, main, state, rec, reason):
    """Old rename方式, only for entitlement-less apps with explicit
    opt-in when hao-embed is unavailable. Loudly recorded."""
    launcher = os.environ.get("LSM_ARM64_LAUNCHER") or \
        "/usr/local/lib/lsm/lsm-arm64-launcher"
    if not os.path.isfile(launcher):
        raise Hold("rename fallback opted in but launcher missing: " + launcher)
    data, st = read_executable(main.executable)
    sibling = main.executable + ".lsm-arm64"
    if os.path.lexists(sibling):
        raise Hold("rename fallback refused: sibling already exists: "
                   + sibling)
    keep_original(data)
    os.rename(main.executable, sibling)
    try:
        shutil.copyfile(launcher, main.executable)
        os.chmod(main.executable, stat.S_IMODE(st.st_mode))
        try:
            os.chown(main.executable, st.st_uid, st.st_gid)
        except OSError:
            pass
        for target in (sibling, app):
            r = RUNNER.run(["codesign", "--force", "--sign", "-", target])
            if r.returncode != 0:
                raise Hold("rename fallback codesign failed: " + target)
    except BaseException:
        try:
            os.unlink(main.executable)
        except OSError:
            pass
        os.rename(sibling, main.executable)
        raise
    rec.update({"status": "rename-fallback", "hold_reason": reason,
                "members": {main.rel: {"kind": "main",
                                       "orig_sha256": C.sha256_hex(data)}},
                "updated": int(time.time())})
    state["bundles"][app] = rec
    save_state(state)
    log("RENAME FALLBACK (entitlement-less, opted in): " + app)
    return {"app": app, "status": "rename-fallback", "detail": reason}


# --------------------------------------------------------- TCC migration
#
# The stub's designated requirement is cdhash-only, so existing TCC
# grants (keyed on the original Developer ID DR) do not match it and
# the user would be re-prompted. DR extraction from the embedded app
# is not reliable (measured OBS: `codesign -d -r-` fails, spctl
# rejects), so the csreq is compiled from the fat DR we construct
# ourselves: stub cdhash OR arm cdhash. Following the existing
# lsm-tcc-grant.sh pattern (csreq generation + TCC.db INSERT; on
# GoldenGate filesystem protections are disabled, so the system DB is
# writable by root without a csr cycle), we MIGRATE existing granted
# rows for this bundle to the fat-DR csreq. No new service grant is
# ever created: only rows that already exist with a granted auth
# value are rewritten, service/client/client_type unchanged.

TCC_SYSTEM_DB = os.environ.get(
    "LSM_ARM64_TCC_DB", "/Library/Application Support/com.apple.TCC/TCC.db")


def _sql_str(v):
    return "'" + str(v).replace("'", "''") + "'"


def migrate_tcc_grants(app, bundle_id, main_rel, stub_cdhash, arm_cdhash,
                       requester_uid=None):
    """Returns {db: migrated_row_count} or {db: "denied"/"absent"}.
    Never raises: a denied write is reported, embed still stands."""
    if not stub_cdhash:
        return {}
    req = C.fat_designated_requirement(stub_cdhash, arm_cdhash)
    csreq = RUNNER.csreq_hex(req)
    if not csreq:
        return {"csreq": "compile-failed"}
    clients = []
    if bundle_id and re.match(r"^[A-Za-z0-9._-]+$", bundle_id):
        clients.append((bundle_id, 0))
    clients.append((os.path.join(app, main_rel), 1))
    dbs = [TCC_SYSTEM_DB]
    if requester_uid is not None:
        try:
            home = pwd.getpwuid(requester_uid).pw_dir
            dbs.append(os.path.join(
                home, "Library/Application Support/com.apple.TCC/TCC.db"))
        except KeyError:
            pass
    out = {}
    for db in dbs:
        if os.path.islink(db) or not os.path.isfile(db):
            out[db] = "absent" if not os.path.lexists(db) else "denied"
            continue
        if db != TCC_SYSTEM_DB and requester_uid is not None and \
                os.lstat(db).st_uid != requester_uid:
            out[db] = "denied"
            continue
        cols = RUNNER.sqlite(db, "PRAGMA table_info(access);")
        if cols is None:
            out[db] = "denied"
            continue
        names = {ln.split("|")[1] for ln in cols.splitlines() if "|" in ln}
        if not {"service", "client", "client_type", "csreq"} <= names:
            out[db] = "schema-unsupported"
            continue
        granted = "auth_value=2" if "auth_value" in names else \
            "allowed=1" if "allowed" in names else None
        if granted is None:
            out[db] = "schema-unsupported"
            continue
        where_clients = " OR ".join(
            "(client=%s AND client_type=%d)" % (_sql_str(c), t)
            for c, t in clients)
        rows = RUNNER.sqlite(
            db, "SELECT service,client,client_type FROM access WHERE %s "
                "AND (%s);" % (granted, where_clients))
        if rows is None:
            out[db] = "denied"
            continue
        existing = [ln.split("|") for ln in rows.splitlines() if ln]
        if not existing:
            out[db] = 0
            continue
        now = int(time.time())
        stmts = ["BEGIN IMMEDIATE;"]
        updated = 0
        for service, client, ctype in existing:
            if not re.match(r"^[A-Za-z0-9_]+$", service):
                continue
            set_clause = "csreq=X'%s'" % csreq
            if "last_modified" in names:
                set_clause += ",last_modified=%d" % now
            # No indirect_object_identifier filter: Automation grants
            # carry the target there and are existing grants too.
            stmts.append(
                "UPDATE access SET %s WHERE service=%s AND client=%s "
                "AND client_type=%d AND %s;"
                % (set_clause, _sql_str(service), _sql_str(client),
                   int(ctype), granted))
            updated += 1
        stmts.append("COMMIT;")
        if RUNNER.sqlite(db, " ".join(stmts)) is None:
            out[db] = "denied"
        else:
            out[db] = updated
            log("TCC grants migrated to fat DR: %s (%d rows, %s)"
                % (app, updated, db))
    return out


# ---------------------------------------------------------------- revert

def revert(app, requester_uid=None):
    roots = allowed_roots_for(requester_uid)
    app = C.normalize_request_path(app, roots)
    if app is None:
        raise Hold("path outside allowed roots or symlinked")
    state = load_state()
    rec = state["bundles"].get(app)
    if not rec or rec.get("status") not in ("embedded",
                                            "partial-embedded",
                                            "rename-fallback"):
        raise Hold("no embedded record for " + app)
    def recorded_path(rel):
        if not isinstance(rel, str) or os.path.isabs(rel) or \
                any(p in ("", ".", "..") for p in rel.split("/")):
            raise Hold("invalid recorded bundle path")
        path = os.path.join(app, rel)
        if not C.contained_no_symlink(app, path):
            raise Hold("recorded path contains a symlink: " + rel)
        return path

    # Validate every backup and current file before changing any of them.
    restore = []
    for rel, m in rec.get("members", {}).items():
        exe = recorded_path(rel)
        orig = original_bytes(m["orig_sha256"])
        cur, st = read_executable(exe)
        sibling = None
        if rec["status"] == "rename-fallback":
            sibling = recorded_path(rel + ".lsm-arm64")
            saved, _ = read_executable(sibling)
            if C.sha256_hex(saved) != m["orig_sha256"] or not C.has_x86_64(cur):
                raise Hold("rename fallback changed since preparation: " + rel)
        else:
            if not (C.has_x86_64(cur) and C.has_hao_slice_record(cur)):
                raise Hold("executable was updated since preparation: " + rel)
            for arch, key in (("x86_64", "stub_cdhash"), (m["arch"], "arm_cdhash")):
                expected = m.get(key)
                actual = RUNNER.codesign_info(exe, arch).get("cdhash")
                if not expected or actual != expected or not RUNNER.codesign_verify(exe, arch):
                    raise Hold("executable signature changed since preparation: " + rel)
        restore.append((exe, orig, st, C.sha256_hex(cur), sibling))
    for rel, digest in rec.get("coderesources", {}).items():
        target = recorded_path(rel)
        cur, st = read_executable(target)
        restore.append((target, original_bytes(digest), st, C.sha256_hex(cur), None))
    for target, orig, st, digest, sibling in restore:
        replace_executable(target, orig, st, digest)
        if sibling:
            with open_parent(sibling) as (parent, name):
                saved, _ = read_executable_at(parent, name, sibling)
                if C.sha256_hex(saved) != C.sha256_hex(orig):
                    raise Hold("rename fallback backup changed: " + sibling)
                os.unlink(name, dir_fd=parent)
    rec["status"] = "reverted"
    rec["updated"] = int(time.time())
    state["bundles"][app] = rec
    save_state(state)
    log("reverted " + app)
    return {"app": app, "status": "reverted"}


# ---------------------------------------------------------------- status

def status(apps=None):
    state = load_state()
    tc = check_toolchain()
    out = {"toolchain": tc, "bundles": {}}
    for app, rec in sorted(state["bundles"].items()):
        if apps and app not in apps:
            continue
        out["bundles"][app] = {
            "status": rec.get("status"), "generation": rec.get("generation"),
            "bundle_id": rec.get("bundle_id"),
            "hold_reason": rec.get("hold_reason"),
            "tcc_migration": rec.get("tcc_migration"),
            "warnings": rec.get("warnings", []),
            "members": {rel: {"kind": m.get("kind"),
                              "registered": m.get("registered"),
                              "stub_cdhash": m.get("stub_cdhash"),
                              "arm_cdhash": m.get("arm_cdhash"),
                              "team": m.get("team")}
                        for rel, m in rec.get("members", {}).items()},
        }
    return out


def approve_and_prepare(app, requester_uid=None):
    """Record the quarantine approval and embed immediately, in this
    same process. main() holds state_lock() across the whole dispatch,
    so approval + prepare run under one lock with no daemon poll in
    between: measured 2026-12-22, approving first and re-queueing for
    the preparer daemon (30 s StartInterval) left VS Code unopenable
    and invisible for ~70 s. The approval record is exactly the one
    approve-quarantine writes (bound to executable bytes + quarantine
    value); quarantine is still never cleared silently. If prepare
    holds, the approval record stays and the Hold propagates."""
    approval = approve_quarantine(app, requester_uid=requester_uid)
    result = prepare(app, requester_uid=requester_uid)
    result["quarantine_approval"] = approval.get("status")
    return result


def approve_quarantine(app, requester_uid=None):
    roots = allowed_roots_for(requester_uid)
    app = C.normalize_request_path(app, roots)
    if app is None:
        raise Hold("path outside allowed roots or symlinked")
    if os.geteuid() != 0 and "LSM_ARM64_STATE_DIR" not in os.environ:
        raise Hold("approve-quarantine must run as root")
    main = C.bundle_executable(app)
    data, _ = read_executable(main)
    qval = quarantine_value(app)
    if qval is None:
        return {"app": app, "status": "not-quarantined"}
    state = load_state()
    rec = state["bundles"].get(app, {})
    rec["quarantine_approval"] = {
        "exe_sha256": C.sha256_hex(data),
        "quarantine_sha256": C.sha256_hex(qval),
        "approved_by_uid": os.geteuid(), "at": int(time.time()),
    }
    if rec.get("status") == "quarantine-pending":
        rec["status"] = "approved-pending-prepare"
    state["bundles"][app] = rec
    save_state(state)
    log("quarantine approval recorded: " + app)
    return {"app": app, "status": "quarantine-approved"}


# ---------------------------------------------------------- request queue
# Watcher (user) drops JSON requests into STATE/requests (sticky dir);
# this daemon validates owner + path and writes STATE/results/<id>.json.

def serve_once():
    with state_lock():
        return _serve_once_locked()


def _read_request(req_dir, name):
    """-> (uid, request dict). Raises Hold/OSError/ValueError."""
    path = os.path.join(req_dir, name)
    st = os.lstat(path)
    if not stat.S_ISREG(st.st_mode) or st.st_size > 65536:
        raise Hold("bad request file")
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW)
    try:
        fst = os.fstat(fd)
        if (fst.st_ino, fst.st_dev, fst.st_uid) != \
                (st.st_ino, st.st_dev, st.st_uid) or \
                fst.st_size > 65536:
            raise Hold("request file changed")
        with os.fdopen(fd, "r") as f:
            fd = None
            req = json.load(f)
    finally:
        if fd is not None:
            os.close(fd)
    if not isinstance(req, dict):
        raise Hold("bad request file")
    return st.st_uid, req


def _serve_once_locked():
    _safe_state_dir()
    req_dir = os.path.join(STATE_DIR, "requests")
    res_dir = os.path.join(STATE_DIR, "results")
    os.makedirs(req_dir, mode=0o1777, exist_ok=True)
    os.makedirs(res_dir, mode=0o755, exist_ok=True)
    try:
        os.chmod(req_dir, 0o1777)
    except OSError:
        pass
    # Read the whole queue first and collapse duplicates: identical
    # (uid, action, app) requests -- including the random-named ones
    # older watchers already queued -- are served once, and every
    # duplicate gets a copy of that result instead of another full
    # prepare. The preparer acts on the bundle's current state, so
    # serving the first copy is equivalent to serving any of them.
    # Unreadable/invalid requests are never grouped; each keeps its
    # own error result.
    groups = []          # [(key, [(name, uid, req), ...]), ...]
    by_key = {}
    for name in sorted(os.listdir(req_dir)):
        if not re.match(r"^[A-Za-z0-9._-]{1,80}\.json$", name):
            continue
        try:
            uid, req = _read_request(req_dir, name)
            action, app = req.get("action"), req.get("app")
            if action not in ("prepare", "revert") \
                    or not isinstance(app, str):
                raise Hold("unknown action %r" % (action,))
            key = (uid, action, app)
        except (Hold, OSError, ValueError) as e:
            key = ("invalid", name)
            uid, req = None, {"error": str(e)}
        if key in by_key:
            by_key[key].append((name, uid, req))
        else:
            entry = [(name, uid, req)]
            by_key[key] = entry
            groups.append((key, entry))
    results = []
    for key, entries in groups:
        name, uid, req = entries[0]
        try:
            if key[0] == "invalid":
                raise Hold(req["error"])
            action, app = req["action"], req["app"]
            if action == "prepare":
                result = prepare(app, requester_uid=uid)
            else:
                # Revert downgrades a prepared app; only its owner
                # (or root/admin) may request it through the queue.
                if uid != 0 and os.path.isdir(app) and \
                        os.lstat(app).st_uid != uid:
                    try:
                        admin = 80 in os.getgrouplist(
                            pwd.getpwuid(uid).pw_name,
                            pwd.getpwuid(uid).pw_gid)
                    except (KeyError, OSError):
                        admin = False
                    if not admin:
                        raise Hold("revert refused: not the app owner")
                result = revert(app, requester_uid=uid)
            result["ok"] = True
        except (Hold, OSError, ValueError) as e:
            result = {"ok": False, "error": str(e)}
        for i, (dup_name, _uid, _req) in enumerate(entries):
            dup_result = result if i == 0 else dict(
                result, duplicate=True, duplicate_of=name)
            _atomic_write(
                os.path.join(res_dir, dup_name),
                (json.dumps(dup_result, indent=1) + "\n").encode(),
                0o644)
            try:
                os.unlink(os.path.join(req_dir, dup_name))
            except OSError:
                pass
            results.append(dup_result)
    return results


def main(argv=None):
    if os.environ.get("LSM_ARM64_FORCE") != "1" and not os.access("/usr/libexec/hao", os.X_OK):
        return 0  # Tahoe: no arm64 translation, complete no-op.
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)
    # --uid names the owning user for ~/Applications apps when the
    # preparer runs as root (daemon requests carry it in the file;
    # direct CLI use needs it spelled out, measured Phase 1).
    p = sub.add_parser("prepare"); p.add_argument("app")
    p.add_argument("--dry-run", action="store_true")
    p.add_argument("--uid", type=int)
    p = sub.add_parser("revert"); p.add_argument("app")
    p.add_argument("--uid", type=int)
    p = sub.add_parser("status"); p.add_argument("apps", nargs="*")
    p.add_argument("--json", action="store_true")
    p = sub.add_parser("approve-quarantine"); p.add_argument("app")
    p.add_argument("--uid", type=int)
    p = sub.add_parser("approve-and-prepare"); p.add_argument("app")
    p.add_argument("--uid", type=int)
    sub.add_parser("serve")
    sub.add_parser("check-toolchain")
    a = ap.parse_args(argv)
    try:
        with state_lock():
            return _dispatch(a)
    except Hold as e:
        print("held: %s" % e, file=sys.stderr)
        return 2


def _dispatch(a):
    try:
        uid = getattr(a, "uid", None)
        if uid is not None and os.geteuid() != 0 and uid != os.geteuid():
            raise Hold("--uid must match the invoking user unless root")
        if a.cmd == "prepare":
            print(json.dumps(prepare(a.app, requester_uid=uid,
                                     dry_run=a.dry_run), indent=1))
        elif a.cmd == "revert":
            print(json.dumps(revert(a.app, requester_uid=uid), indent=1))
        elif a.cmd == "approve-quarantine":
            print(json.dumps(approve_quarantine(a.app,
                                                requester_uid=uid),
                             indent=1))
        elif a.cmd == "approve-and-prepare":
            print(json.dumps(approve_and_prepare(a.app,
                                                 requester_uid=uid),
                             indent=1))
        elif a.cmd == "status":
            print(json.dumps(status(a.apps or None), indent=1))
        elif a.cmd == "serve":
            for r in serve_once():
                print(json.dumps(r))
        elif a.cmd == "check-toolchain":
            tc = check_toolchain()
            print(json.dumps(tc, indent=1))
            return 0 if tc["ok"] else 3
    except Hold as e:
        print("held: %s" % e, file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
