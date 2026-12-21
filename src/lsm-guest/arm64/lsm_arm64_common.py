#!/usr/bin/env python3
"""Shared pure logic for the arm64-only app preparer/watcher (GoldenGate).

Phase 1 of the entitlement/identity design
(arm64-entitlement-identity-design-20261217.md): the old rename fixer
(main executable swapped for an x86_64 launcher, arm64 sibling re-signed
ad hoc without entitlements) is replaced by hao-embed in-place: every
arm64 LC_MAIN executable in the bundle gains an x86_64 hao-stub slice
carrying the original identifier/entitlements, and a root-owned identity
registry maps stub cdhash -> original arm slice cdhash/team/identifier
for the Security.framework requirement bridge.

This module is deliberately free of subprocess/root requirements so it
can be unit-tested on Linux: Mach-O slice parsing, bundle member
discovery, entitlement classification, CodeResources resealing,
registry format/validation, path policy and the fallback policy.
"""
import hashlib
import os
import plistlib
import re
import struct

# ---------------------------------------------------------------- Mach-O

CPU_X86_64 = 0x01000007
CPU_ARM64 = 0x0100000C
CPU_ARM64_32 = 0x0200000C
CPU_NAMES = {CPU_X86_64: "x86_64", CPU_ARM64: "arm64", CPU_ARM64_32: "arm64_32"}
# arm64e is CPU_ARM64 with subtype 2 (CPU_SUBTYPE_ARM64E).
ARM64E_SUBTYPE = 2
LC_MAIN = 0x80000028


class Slice:
    __slots__ = ("arch", "cputype", "subtype", "offset", "size")

    def __init__(self, cputype, subtype, offset, size):
        self.cputype = cputype
        self.subtype = subtype & 0x00FFFFFF  # strip capability bits
        self.offset = offset
        self.size = size
        if cputype == CPU_ARM64 and self.subtype == ARM64E_SUBTYPE:
            self.arch = "arm64e"
        else:
            self.arch = CPU_NAMES.get(cputype, "cpu%x" % cputype)

    def __repr__(self):
        return "Slice(%s@%d+%d)" % (self.arch, self.offset, self.size)


def macho_slices(data, file_size=None):
    """Read slice headers. file_size permits inspecting a header-only buffer."""
    length = len(data) if file_size is None else file_size
    if len(data) < 28:
        return []
    magic = data[:4]
    if magic in (b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf"):
        fat64 = magic == b"\xca\xfe\xba\xbf"
        n = struct.unpack(">I", data[4:8])[0]
        if n > 64:
            return []
        out = []
        pos = 8
        for _ in range(n):
            if fat64:
                if pos + 32 > len(data):
                    return []
                cputype, subtype, offset, size = struct.unpack(
                    ">IIQQ", data[pos:pos + 32])
                pos += 32
            else:
                if pos + 20 > len(data):
                    return []
                cputype, subtype, offset, size = struct.unpack(
                    ">IIII", data[pos:pos + 16])
                pos += 20
            if offset > length or size > length - offset:
                return []
            out.append(Slice(cputype, subtype, offset, size))
        return out
    if magic in (b"\xcf\xfa\xed\xfe", b"\xce\xfa\xed\xfe"):  # thin LE
        cputype, subtype = struct.unpack("<II", data[4:12])
        return [Slice(cputype, subtype, 0, length)]
    if magic in (b"\xfe\xed\xfa\xcf", b"\xfe\xed\xfa\xce"):  # thin BE
        cputype, subtype = struct.unpack(">II", data[4:12])
        return [Slice(cputype, subtype, 0, length)]
    return []


def slice_bytes(data, sl):
    return data[sl.offset:sl.offset + sl.size]


def archs_of(data):
    return [s.arch for s in macho_slices(data)]


def arm_slice(data):
    """The slice hao runs: arm64e first, else arm64. None if absent."""
    slices = macho_slices(data)
    for want in ("arm64e", "arm64"):
        for s in slices:
            if s.arch == want:
                return s
    return None


def has_x86_64(data):
    return any(s.arch == "x86_64" for s in macho_slices(data))


def has_hao_slice_record(data):
    """True if DATA carries a hao stub slice record
    ("haoslice" + version/hash-type + bound arm cdhash), not merely
    the __hao_slice section name a native binary could contain."""
    return b"haoslice\x01" in data


def is_arm64_only(data):
    return arm_slice(data) is not None and not has_x86_64(data)


def has_lc_main(data, sl=None):
    """True if the (arm) slice carries LC_MAIN, i.e. is an executable,
    not a dylib/framework binary. Libraries are not embed targets."""
    if sl is None:
        sl = arm_slice(data)
    if sl is None:
        return False
    buf = slice_bytes(data, sl)
    if len(buf) < 32:
        return False
    magic = buf[:4]
    if magic == b"\xcf\xfa\xed\xfe":
        ncmds = struct.unpack("<I", buf[16:20])[0]
        pos = 32
        fmt = "<II"
    elif magic == b"\xce\xfa\xed\xfe":
        ncmds = struct.unpack("<I", buf[16:20])[0]
        pos = 28
        fmt = "<II"
    else:
        return False
    for _ in range(min(ncmds, 512)):
        if pos + 8 > len(buf):
            return False
        cmd, cmdsize = struct.unpack(fmt, buf[pos:pos + 8])
        if cmd == LC_MAIN:
            return True
        if cmdsize < 8:
            return False
        pos += cmdsize
    return False


# ------------------------------------------------------- bundle discovery

# Member kinds, in embed order (nested first so the outer bundle's
# CodeResources can be resealed over final nested bytes; main last).
KIND_ORDER = {"helper": 0, "resource-helper": 0, "appex": 1, "xpc": 2, "login-item": 3,
              "system-extension": 4, "main": 5}


class Member:
    __slots__ = ("kind", "bundle", "executable", "rel")

    def __init__(self, kind, bundle, executable, app_root):
        self.kind = kind
        self.bundle = bundle            # containing .app/.appex/.xpc dir
        self.executable = executable    # absolute path
        self.rel = os.path.relpath(executable, app_root)

    def __repr__(self):
        return "Member(%s %s)" % (self.kind, self.rel)


def _plist(path):
    try:
        with open(path, "rb") as f:
            return plistlib.load(f)
    except (OSError, ValueError):
        return None


def bundle_executable(bundle):
    """Contents/MacOS/<CFBundleExecutable> of a bundle dir, or None."""
    info = _plist(os.path.join(bundle, "Contents", "Info.plist"))
    name = None
    if isinstance(info, dict):
        name = info.get("CFBundleExecutable")
    if name and ("/" in str(name) or str(name) in (".", "..")):
        return None
    if not name:
        name = os.path.splitext(os.path.basename(bundle))[0]
    exe = os.path.join(bundle, "Contents", "MacOS", str(name))
    return exe if os.path.isfile(exe) and not os.path.islink(exe) else None


def contained_no_symlink(root, path):
    """True if PATH is lexically under ROOT and no component from
    ROOT's child down to PATH is a symlink. A bundle whose Contents
    (or Contents/MacOS, PlugIns, ...) is a symlink must not redirect
    the root preparer to executables outside the approved bundle."""
    root = os.path.normpath(root)
    path = os.path.normpath(path)
    if path != root and not path.startswith(root + "/"):
        return False
    cur = root
    for comp in os.path.relpath(path, root).split("/"):
        if comp == ".":
            continue
        cur = os.path.join(cur, comp)
        if os.path.islink(cur):
            return False
    return True


def bundle_id(bundle):
    info = _plist(os.path.join(bundle, "Contents", "Info.plist"))
    if isinstance(info, dict):
        bid = info.get("CFBundleIdentifier")
        if isinstance(bid, str) and bid:
            return bid
    return None


def _sub_bundles(parent, suffix):
    if not os.path.isdir(parent) or os.path.islink(parent):
        return []
    out = []
    for name in sorted(os.listdir(parent)):
        p = os.path.join(parent, name)
        if name.endswith(suffix) and os.path.isdir(p) and not os.path.islink(p):
            out.append(p)
    return out


def resource_executables(app):
    """Find executable files sealed directly by the app, outside nested bundles.

    Electron packages often put command-line tools in Resources/app. Only
    direct hash entries in the top-level seal are eligible for resealing.
    """
    seal = os.path.join(app, "Contents", "_CodeSignature", "CodeResources")
    if not contained_no_symlink(app, seal):
        return
    plist = _plist(seal)
    entries = plist.get("files2", {}) if isinstance(plist, dict) else {}
    if not isinstance(entries, dict):
        return
    for rel, entry in sorted(entries.items()):
        if not isinstance(rel, str) or not rel.startswith(
                ("Resources/app/", "Resources/app.asar.unpacked/")):
            continue
        parts = rel.split("/")
        if any(p in ("", ".", "..") or p.endswith(
                (".app", ".framework", ".appex", ".xpc", ".bundle",
                 ".systemextension", ".kext")) for p in parts):
            continue
        if not isinstance(entry, dict) or "requirement" in entry or \
                "cdhash" in entry or not any(
                isinstance(entry.get(k), bytes) and len(entry[k]) == n
                for k, n in (("hash", 20), ("hash2", 32))):
            continue
        path = os.path.join(app, "Contents", rel)
        if not contained_no_symlink(app, path) or not os.access(path, os.X_OK) \
                or not os.path.isfile(path):
            continue
        try:
            fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW)
            with os.fdopen(fd, "rb") as f:
                size = os.fstat(f.fileno()).st_size
                slices = macho_slices(f.read(4096), size)
                arm = next((s for s in slices if s.arch in ("arm64", "arm64e")), None)
                if arm is None:
                    continue
                f.seek(arm.offset)
                if not has_lc_main(f.read(min(arm.size, 1024 * 1024))):
                    continue
        except (OSError, ValueError):
            continue
        yield path


def resource_hash_matches(app, executable, data):
    """Check all recorded direct resource hashes before modifying a helper."""
    rel = coderesources_relpath(app, executable)
    seal = os.path.join(app, "Contents", "_CodeSignature", "CodeResources")
    if not rel or not contained_no_symlink(app, seal):
        return False
    plist = _plist(seal)
    entries = plist.get("files2", {}) if isinstance(plist, dict) else {}
    entry = entries.get(rel) if isinstance(entries, dict) else None
    if not isinstance(entry, dict):
        return False
    hashes = [(key, func) for key, func in
              (("hash", hashlib.sha1), ("hash2", hashlib.sha256))
              if isinstance(entry.get(key), bytes)]
    return bool(hashes) and all(entry[key] == func(data).digest()
                                for key, func in hashes)


def discover_members(app):
    """Every embed candidate in an .app: main, Helpers (bare Mach-O and
    nested .app), PlugIns/*.appex, XPCServices/*.xpc,
    Library/LoginItems/*.app, Library/SystemExtensions/*.systemextension.
    Nested bundles are walked recursively (a helper .app may carry its
    own XPC services). Returns Members sorted nested-first, main last.
    Symlinked bundles/executables are skipped: the preparer refuses to
    follow links inside a bundle it rewrites."""
    app = os.path.normpath(app)
    found = []
    seen = set()

    def add(kind, bundle):
        exe = bundle_executable(bundle)
        if exe and contained_no_symlink(app, exe) and exe not in seen:
            seen.add(exe)
            found.append(Member(kind, bundle, exe, app))

    def walk(bundle, main_kind, depth=0):
        if depth > 8 or not contained_no_symlink(app, bundle):
            return
        contents = os.path.join(bundle, "Contents")
        # Some apps ship command-line executables beside the main binary
        # (Zed's cli and git). Treat them like other bare helpers.
        macos = os.path.join(contents, "MacOS")
        main = bundle_executable(bundle)
        if os.path.isdir(macos) and not os.path.islink(macos):
            for name in sorted(os.listdir(macos)):
                p = os.path.join(macos, name)
                if p != main and p not in seen and not os.path.islink(p) \
                        and os.path.isfile(p) and os.access(p, os.X_OK) \
                        and contained_no_symlink(app, p):
                    try:
                        fd = os.open(p, os.O_RDONLY | os.O_NOFOLLOW)
                        with os.fdopen(fd, "rb") as f:
                            if not macho_slices(f.read(4096), os.fstat(f.fileno()).st_size):
                                continue
                    except OSError:
                        continue
                    seen.add(p)
                    found.append(Member("helper", bundle, p, app))
        helpers = os.path.join(contents, "Helpers")
        if os.path.isdir(helpers) and not os.path.islink(helpers):
            for name in sorted(os.listdir(helpers)):
                p = os.path.join(helpers, name)
                if os.path.islink(p):
                    continue
                if name.endswith(".app") and os.path.isdir(p):
                    walk(p, "helper", depth + 1)
                elif os.path.isfile(p) and os.access(p, os.X_OK):
                    if p not in seen and contained_no_symlink(app, p):
                        seen.add(p)
                        found.append(Member("helper", bundle, p, app))
        # Electron/OBS-style helper apps live directly under
        # Contents/Frameworks (OBS Helper*.app, measured Phase 1);
        # without this they stay arm64-only and fail to launch.
        for helper in _sub_bundles(os.path.join(contents, "Frameworks"),
                                   ".app"):
            walk(helper, "helper", depth + 1)
        for appex in _sub_bundles(os.path.join(contents, "PlugIns"), ".appex"):
            walk(appex, "appex", depth + 1)
        for xpc in _sub_bundles(os.path.join(contents, "XPCServices"), ".xpc"):
            walk(xpc, "xpc", depth + 1)
        for item in _sub_bundles(
                os.path.join(contents, "Library", "LoginItems"), ".app"):
            walk(item, "login-item", depth + 1)
        for ext in _sub_bundles(
                os.path.join(contents, "Library", "SystemExtensions"),
                ".systemextension"):
            add("system-extension", ext)
        add(main_kind, bundle)

    walk(app, "main")
    for path in resource_executables(app):
        if path not in seen:
            seen.add(path)
            found.append(Member("resource-helper", app, path, app))
    found.sort(key=lambda m: (KIND_ORDER[m.kind], m.rel))
    return found


# ------------------------------------------------- entitlement classify

# Entitlements that only a provisioning profile / Apple can grant.
# Presence of any of these (or a profile) makes the app "provisioned":
# embed must preserve them exactly and identity registration requires a
# trusted anchor; failure is a hold, never a silent drop.
RESTRICTED_ENTITLEMENTS = {
    "com.apple.application-identifier",
    "com.apple.developer.team-identifier",
    "com.apple.security.application-groups",
    "keychain-access-groups",
    "com.apple.developer.icloud-container-identifiers",
    "com.apple.developer.icloud-services",
    "com.apple.developer.ubiquity-container-identifiers",
    "com.apple.developer.associated-domains",
    "aps-environment",
    "com.apple.developer.networking.networkextension",
    "com.apple.developer.system-extension.install",
    "com.apple.developer.driverkit",
    "com.apple.developer.endpoint-security.client",
    "com.apple.developer.siri",
    "com.apple.developer.healthkit",
    "com.apple.developer.homekit",
    "com.apple.developer.in-app-payments",
    "com.apple.developer.pass-type-identifiers",
    "com.apple.developer.default-data-protection",
}
# Additions permitted in the generated stub. Original claims of these
# entitlements still count when deciding whether fallback is safe.
HAO_ENTITLEMENTS = {
    "com.apple.security.cs.allow-jit",
    "com.apple.security.cs.disable-library-validation",
}


def classify_entitlements(entitlements, has_profile):
    """none | public | restricted | provisioned."""
    keys = set((entitlements or {}).keys())
    if has_profile:
        return "provisioned"
    if keys & RESTRICTED_ENTITLEMENTS:
        return "restricted"
    if any(k.startswith(("com.apple.private.",
                         "com.apple.security.private.",
                         "com.apple.security.temporary-exception."))
           for k in keys):
        return "restricted"
    if keys:
        return "public"
    return "none"


# ------------------------------------------------------------ path policy

def normalize_request_path(path, allowed_roots):
    """Canonical bundle path if it is a real .app directory directly or
    nested under an allowed root, with no symlink component at or below
    the root and no dot components. Else None.

    allowed_roots are already-canonical absolute dirs. The check is on
    the lexical path first (rejects ../ tricks before touching the fs),
    then each component below the root is lstat-checked for symlinks,
    so a symlinked app or parent cannot redirect the privileged
    preparer outside the allowed roots."""
    if not isinstance(path, str) or not path.startswith("/"):
        return None
    if path != os.path.normpath(path):
        return None
    parts = path.split("/")[1:]
    if any(p in ("", ".", "..") for p in parts):
        return None
    if not path.endswith(".app") or len(os.path.basename(path)) <= 4:
        return None
    root = None
    for r in allowed_roots:
        if path == r or path.startswith(r.rstrip("/") + "/"):
            root = r
            break
    if root is None or path == root:
        return None
    # No symlink at/below the root on the way to the bundle.
    cur = root
    rel = os.path.relpath(path, root)
    for comp in rel.split("/"):
        cur = os.path.join(cur, comp)
        try:
            st = os.lstat(cur)
        except OSError:
            return None
        if os.path.islink(cur):
            return None
        import stat as _stat
        if comp != rel.split("/")[-1] and not _stat.S_ISDIR(st.st_mode):
            return None
    if not os.path.isdir(path):
        return None
    return path


def default_allowed_roots(home=None):
    roots = ["/Applications"]
    if home:
        roots.append(os.path.join(home, "Applications"))
    return roots


# ------------------------------------------------------------- registry
#
# One row per embedded executable, tab-separated. The first four
# columns intentionally match hao's idlist row shape
# (observed_cdhash, reference_cdhash, arch, path) so a future
# hao-side reader can consume this file the way it consumes
# stub-identities/installed-identities; the remaining columns carry
# the design's identity fields. NOTE: hao's current installed_path()
# only accepts Xcode/Library-Developer paths, so rows for third-party
# apps are NOT written into installed-identities (hao-prepare-installed
# owns and rewrites that file); widening the reader is the bridge
# half of Phase 1.

REGISTRY_COLUMNS = (
    "stub_cdhash", "arm_cdhash", "arch", "executable_path",
    "bundle_id", "signing_identifier", "team_id",
    "entitlements_sha256", "profile_sha256", "hao_runtime_commit",
    "generation",
)
_HEX40 = re.compile(r"^[0-9a-f]{40}$")
_HEX64 = re.compile(r"^[0-9a-f]{64}$")
_FIELD = re.compile(r"^[A-Za-z0-9._-]+$")


def registry_field(value, max_len=255):
    """Value if the hao reader accepts it as a provenance field,
    else "-": a signing identifier with spaces (or TeamIdentifier
    "not set") must not make the whole row unreadable to the bridge;
    the reference slice's signature remains the authority."""
    v = str(value) if value else "-"
    if v == "-" or (len(v) <= max_len and _FIELD.match(v)):
        return v
    return "-"


def registry_commit(value):
    v = str(value) if value else "-"
    return v if v == "-" or _HEX40.match(v) or _HEX64.match(v) else "-"


class RegistryError(ValueError):
    pass


def format_registry(rows):
    lines = ["# lsm hao app identities v1: " + "\t".join(REGISTRY_COLUMNS)]
    for r in sorted(rows, key=lambda r: (r["executable_path"], r["stub_cdhash"])):
        lines.append("\t".join(str(r[c]) for c in REGISTRY_COLUMNS))
    return "\n".join(lines) + "\n"


def parse_registry(text):
    rows = []
    for line in text.splitlines():
        if not line or line.startswith("#"):
            continue
        fields = line.split("\t")
        if len(fields) != len(REGISTRY_COLUMNS):
            raise RegistryError("bad registry line: %r" % line[:80])
        rows.append(dict(zip(REGISTRY_COLUMNS, fields)))
    validate_registry(rows)
    return rows


def validate_registry(rows):
    """Reject duplicate stub cdhash, identity chains (a reference that
    is another row's stub), stub==arm, malformed hashes/paths. A fake
    stub must never be able to borrow another app's identity."""
    stubs = set()
    for r in rows:
        if not _HEX40.match(r["stub_cdhash"]) or not _HEX40.match(r["arm_cdhash"]):
            raise RegistryError("bad cdhash in row for %s" % r["executable_path"])
        if r["stub_cdhash"] == r["arm_cdhash"]:
            raise RegistryError("stub cdhash equals arm cdhash: %s"
                                % r["executable_path"])
        if r["stub_cdhash"] in stubs:
            raise RegistryError("duplicate stub cdhash %s" % r["stub_cdhash"])
        stubs.add(r["stub_cdhash"])
        p = r["executable_path"]
        if not p.startswith("/") or p != os.path.normpath(p) or "\t" in p:
            raise RegistryError("bad executable path %r" % p)
        if r["entitlements_sha256"] != "-" and not _HEX64.match(r["entitlements_sha256"]):
            raise RegistryError("bad entitlements hash for %s" % p)
        if r["profile_sha256"] != "-" and not _HEX64.match(r["profile_sha256"]):
            raise RegistryError("bad profile hash for %s" % p)
        if not str(r["generation"]).isdigit() or len(str(r["generation"])) > 10:
            raise RegistryError("bad generation for %s" % p)
        if r["arch"] not in ("arm64", "arm64e"):
            raise RegistryError("bad arch for %s" % p)
        for col, max_len in (("bundle_id", 255), ("signing_identifier", 255),
                             ("team_id", 64)):
            if registry_field(r[col], max_len) != str(r[col]):
                raise RegistryError("bad %s for %s" % (col, p))
        if registry_commit(r["hao_runtime_commit"]) != str(r["hao_runtime_commit"]):
            raise RegistryError("bad hao_runtime_commit for %s" % p)
    for r in rows:
        if r["arm_cdhash"] in stubs:
            raise RegistryError(
                "identity chain: arm cdhash of %s is another row's stub"
                % r["executable_path"])
    paths = [r["executable_path"] for r in rows]
    if len(set(paths)) != len(paths):
        raise RegistryError("duplicate executable path in registry")
    return rows


# --------------------------------------------------------- CodeResources
#
# Embedding a nested executable changes its bytes; the containing
# bundle's Contents/_CodeSignature/CodeResources seal then mismatches
# (Phase 0: `codesign --verify` -> "nested code modified"). The seal
# is updated by editing CodeResources itself -- NEVER by re-signing
# afterwards: a post-embed `codesign --force` re-signs BOTH fat
# slices, the arm cdhash changes, and hao then refuses the stub
# because __hao_slice no longer names the arm slice (measured).
# Order is therefore fixed: embed nested members, update
# CodeResources (hashes + helper requirement rewritten to the fat
# designated requirement, stub OR arm cdhash), then embed the main
# executable last so hao-embed binds slot -3 to the updated
# CodeResources. Rules are left untouched; entries we do not
# understand are preserved as-is.

_CDHASH_REQ = re.compile(r'cdhash H"[0-9a-fA-F]+"')


def fat_designated_requirement(stub_cdhash, arm_cdhash):
    """DR matching either slice of an embedded fat executable. The
    stub runs on this guest; the arm alternative keeps the original
    identity valid (and is what TCC csreq migration uses, since DR
    extraction from an embedded app can fail outright -- measured
    with OBS: `codesign -d -r-` errors, spctl rejects; neither is a
    gate here)."""
    if arm_cdhash and arm_cdhash != stub_cdhash:
        return '(cdhash H"%s" or cdhash H"%s")' % (stub_cdhash, arm_cdhash)
    return 'cdhash H"%s"' % stub_cdhash


def reseal_coderesources(cr_bytes, changed):
    """changed: {relpath_from_Contents: (new_bytes, stub_cdhash,
    arm_cdhash_or_None)}. Returns new CodeResources bytes (XML plist)."""
    cr = plistlib.loads(cr_bytes)
    if not isinstance(cr, dict):
        raise ValueError("CodeResources is not a dict")
    for rel, (data, stub_cdhash, arm_cdhash) in changed.items():
        sha1 = hashlib.sha1(data).digest() if data is not None else None
        sha256 = hashlib.sha256(data).digest() if data is not None else None
        files = cr.get("files")
        if isinstance(files, dict) and rel in files:
            entry = files[rel]
            if isinstance(entry, bytes):
                if sha1 is not None:
                    files[rel] = sha1
            elif isinstance(entry, dict):
                if "hash" in entry and sha1 is not None:
                    entry["hash"] = sha1
                _fix_requirement(entry, stub_cdhash, arm_cdhash)
        files2 = cr.get("files2")
        if isinstance(files2, dict) and rel in files2:
            entry = files2[rel]
            if isinstance(entry, dict):
                if "hash" in entry and sha1 is not None:
                    entry["hash"] = sha1
                if "hash2" in entry and sha256 is not None:
                    entry["hash2"] = sha256
                _fix_requirement(entry, stub_cdhash, arm_cdhash)
    return plistlib.dumps(cr, fmt=plistlib.FMT_XML, sort_keys=True)


def _fix_requirement(entry, stub_cdhash, arm_cdhash=None):
    if not stub_cdhash:
        return
    # Nested-bundle entries seal by cdhash + designated requirement
    # (measured OBS: Frameworks/OBS Helper.app -> cdhash=<arm>,
    # requirement=anchor apple generic ... OU). The stub cannot
    # meet the anchor requirement and its cdhash differs, so both
    # fields move to the fat identity; the arm alternative in the
    # requirement keeps the original slice valid.
    if isinstance(entry.get("cdhash"), bytes):
        try:
            entry["cdhash"] = bytes.fromhex(stub_cdhash)
        except ValueError:
            pass
    req = entry.get("requirement")
    if isinstance(req, str):
        if _CDHASH_REQ.search(req):
            entry["requirement"] = _CDHASH_REQ.sub(
                fat_designated_requirement(stub_cdhash, arm_cdhash), req)
        else:
            entry["requirement"] = fat_designated_requirement(
                stub_cdhash, arm_cdhash)


def coderesources_relpath(bundle, executable):
    """Key under which EXECUTABLE appears in BUNDLE's CodeResources
    (relative to Contents/), or None if outside."""
    contents = os.path.join(bundle, "Contents")
    rel = os.path.relpath(executable, contents)
    if rel.startswith(".."):
        return None
    return rel


# -------------------------------------------------------- fallback policy
#
# Design rule: never silently drop entitlements. If hao-embed cannot
# run or fails:
#   - app claims entitlements (public/restricted/provisioned):
#     HOLD + warn. The old rename fallback is forbidden.
#   - app claims no entitlements: rename fallback is allowed ONLY
#     when explicitly opted in (config/env), because it still breaks
#     the bundle seal / designated requirement; default is HOLD too.
# Quarantine is a separate gate (see preparer): never cleared without
# a user approval record bound to the exact bytes.

def fallback_decision(entitlement_class, embed_ok, rename_opt_in):
    """-> (action, reason); action: embed|hold|rename-fallback"""
    if embed_ok:
        return ("embed", "hao-embed available")
    if entitlement_class != "none":
        return ("hold",
                "entitlements=%s and hao-embed unavailable/failed; "
                "refusing to drop entitlements via rename fallback"
                % entitlement_class)
    if rename_opt_in:
        return ("rename-fallback",
                "no entitlements and rename fallback explicitly opted in")
    return ("hold",
            "no entitlements but rename fallback not opted in "
            "(set LSM_ARM64_RENAME_FALLBACK=1 to allow)")


def sha256_hex(data):
    return hashlib.sha256(data).hexdigest()


# ------------------------------------------- queue dedupe / fingerprints
#
# Measured on run37: the watcher re-requested the same five embedded
# apps on every scan (login, WatchPaths, 30-minute interval), the
# random request filenames kept every duplicate, and each duplicate
# prepare re-ran codesign verification over every member (176 for
# GitHub Desktop) even when the result was "already current". The
# queue grew faster than the preparer could drain it.
#
# Two bounds, neither of which weakens the preparer's checks:
#   * request filenames are deterministic per (uid, action, app), so
#     a second request for an app that is already queued cannot
#     create another queue entry (and results overwrite instead of
#     accumulating);
#   * a bundle fingerprint lets the watcher suppress re-requests for
#     an unchanged bundle, and lets the preparer skip codesign
#     re-verification only when the exact bytes it verified before
#     are still in place (see preparer: member/CodeResources content
#     hashes are part of its fingerprint, so a tampered executable
#     never takes the fast path).

def request_name(uid, action, app):
    """Deterministic queue filename for one (uid, action, app)."""
    digest = sha256_hex(("%s\0%s" % (action, app)).encode())[:16]
    return "%d-%s-%s.json" % (uid, action, digest)


def bundle_stat_fingerprint(app):
    """Cheap change detector over the whole bundle tree: relative
    path, type, size and mtime_ns of every entry (symlinks by target,
    never followed). Stat-only, so it costs a directory walk instead
    of hashing bundle contents. It is a change detector, not a
    security proof: the preparer additionally content-hashes every
    executable member and CodeResources seal before trusting it."""
    h = hashlib.sha256()
    for root, dirs, files in os.walk(app):
        dirs.sort()
        for name in sorted(dirs + files):
            path = os.path.join(root, name)
            rel = os.path.relpath(path, app)
            try:
                st = os.lstat(path)
            except OSError:
                h.update(("%s\0missing\0" % rel).encode())
                continue
            if os.path.islink(path):
                try:
                    target = os.readlink(path)
                except OSError:
                    target = "?"
                h.update(("%s\0link\0%s\0" % (rel, target)).encode())
            else:
                h.update(("%s\0%d\0%d\0%d\0" % (
                    rel, st.st_mode, st.st_size, st.st_mtime_ns)).encode())
    return h.hexdigest()


def entitlements_sha256(entitlements):
    if not entitlements:
        return "-"
    return sha256_hex(plistlib.dumps(entitlements, sort_keys=True))


# ------------------------------------------------- stub bound slots
#
# After nested embeds reseal CodeResources, the stub's special slot
# -3 must name the final seal (hao-embed binds the original seal
# the arm slice names; the resealed file no longer matches the arm
# slot, so it cannot be fed to hao-embed directly). The stub is
# ad-hoc signed with no CMS over its CodeDirectory, so patching the
# special-slot hashes in place is self-consistent -- the same
# operation hao_codesig.bind_special_slots performs, kept pure here
# so it is unit-testable without the toolchain. Slot -1 (Info.plist)
# is re-bound the same way for uniformity.

_LC_CODE_SIGNATURE = 0x1D
_CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
_CSMAGIC_CODEDIRECTORY = 0xFADE0C02
_HASH_SIZES = {1: 20, 2: 32, 3: 20, 4: 48}


def _cd_digest(hash_type, data):
    if hash_type == 1:
        return hashlib.sha1(data).digest()
    if hash_type in (2, 3):
        return hashlib.sha256(data).digest()[:_HASH_SIZES[hash_type]]
    if hash_type == 4:
        return hashlib.sha384(data).digest()
    raise ValueError("unknown CodeDirectory hash type %d" % hash_type)


def bind_special_slots(thin, data_by_slot):
    """Thin Mach-O bytes with special slot -N of every CodeDirectory
    set to the hash of data_by_slot[N]. Returns the input unchanged
    when there is no LC_CODE_SIGNATURE (the caller's codesign
    verification then refuses the unsigned stub). ValueError on a
    malformed signature or a slot the CodeDirectory has no room
    for."""
    if len(thin) < 32 or thin[:4] != b"\xcf\xfa\xed\xfe":
        return thin
    ncmds = struct.unpack_from("<I", thin, 16)[0]
    pos = 32
    sig = None
    for _ in range(min(ncmds, 512)):
        if pos + 8 > len(thin):
            raise ValueError("truncated load commands")
        cmd, cmdsize = struct.unpack_from("<II", thin, pos)
        if cmdsize < 8:
            raise ValueError("bad load command size")
        if cmd == _LC_CODE_SIGNATURE:
            if cmdsize < 16:
                raise ValueError("short LC_CODE_SIGNATURE")
            if sig is not None:
                raise ValueError("more than one LC_CODE_SIGNATURE")
            sig = struct.unpack_from("<II", thin, pos + 8)
        pos += cmdsize
    if sig is None:
        return thin
    off, size = sig
    if off + size > len(thin) or size < 12:
        raise ValueError("code signature outside file")
    magic, _length, count = struct.unpack_from(">III", thin, off)
    if magic != _CSMAGIC_EMBEDDED_SIGNATURE:
        raise ValueError("bad embedded signature magic")
    out = bytearray(thin)
    found = False
    for i in range(count):
        entry = off + 12 + i * 8
        if entry + 8 > off + size:
            raise ValueError("signature index outside superblob")
        blob_type, blob_off = struct.unpack_from(">II", thin, entry)
        if blob_type != 0 and not (0x1000 <= blob_type < 0x1005):
            continue
        cd = off + blob_off
        if cd + 44 > off + size:
            raise ValueError("CodeDirectory outside superblob")
        (cd_magic, _cd_len, _version, _flags, hash_off, _ident_off,
         nspecial, _ncode, _limit) = struct.unpack_from(">9I", thin, cd)
        if cd_magic != _CSMAGIC_CODEDIRECTORY:
            raise ValueError("bad CodeDirectory magic")
        hash_size, hash_type = thin[cd + 36], thin[cd + 37]
        if _HASH_SIZES.get(hash_type) != hash_size:
            raise ValueError("CodeDirectory hash type %d size %d"
                             % (hash_type, hash_size))
        for slot, data in data_by_slot.items():
            if slot > nspecial:
                raise ValueError(
                    "CodeDirectory has %d special slots, slot -%d needed"
                    % (nspecial, slot))
            at = cd + hash_off - slot * hash_size
            if at < cd or at + hash_size > off + size:
                raise ValueError("special slot outside CodeDirectory")
            out[at:at + hash_size] = _cd_digest(hash_type, data)
        found = True
    if not found:
        raise ValueError("no CodeDirectory in signature")
    return bytes(out)


# Electron launch arguments for the hao stub argv injection
# (hao-app-launch-args, read by libhao's hao_self_main). HaoExec cannot
# run V8-generated arm64 code, so Electron apps need --js-flags=--jitless
# on every launch, including Finder/open launches where no launcher
# script runs. VS Code's sandboxed renderer additionally dies with an
# ARM brk under HaoExec; --no-sandbox is the measured fix and is
# therefore recorded only for com.microsoft.VSCode (it drops Chromium's
# renderer sandbox, so other apps do not get it implicitly).
ELECTRON_LAUNCH_ARGS = ("--js-flags=--jitless",)
VSCODE_LAUNCH_ARGS = ELECTRON_LAUNCH_ARGS + ("--no-sandbox",)
_LAUNCH_ARG_RE = re.compile(r"^--[a-z0-9][a-z0-9-]*(=--?[a-z0-9][a-z0-9-]*)?$")


def electron_launch_args(bundle_id, is_electron):
    """Launch args to inject for an embedded bundle, or ()."""
    if not is_electron:
        return ()
    if bundle_id == "com.microsoft.VSCode":
        return VSCODE_LAUNCH_ARGS
    return ELECTRON_LAUNCH_ARGS


def format_launch_args(rows):
    """Serialize hao-app-launch-args rows: path TAB arg [TAB arg...].

    Rows are (executable_path, args) pairs. Paths and args are
    validated so a crafted bundle cannot smuggle extra rows or
    arbitrary switches into the root-owned file libhao reads.
    """
    lines = []
    for path, args in rows:
        if (not isinstance(path, str) or not path.startswith("/")
                or any(c in path for c in "\t\n\r\0")):
            raise RegistryError("invalid launch-args path: %r" % (path,))
        if not args:
            continue
        for arg in args:
            if not _LAUNCH_ARG_RE.match(arg):
                raise RegistryError("invalid launch arg: %r" % (arg,))
        lines.append("\t".join([path, *args]))
    return "".join(line + "\n" for line in lines)
