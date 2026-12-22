#!/usr/bin/env python3
"""Unit tests for the arm64 preparer/watcher/common logic.

Synthetic Mach-O bundles + a fake codesign/hao-embed runner; no macOS
required. Covers: nested member discovery, embed order (nested ->
CodeResources fat-DR update -> main), no post-embed re-sign, arm
cdhash invariant, registry validation, fallback policy, quarantine
approval binding, TCC grant migration (existing rows only), revert,
path policy, and the clang->ld64.lld shim translation.
"""
import hashlib
import importlib.util
import json
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ARM64_DIR = os.path.join(ROOT, "src/lsm-guest/arm64")
sys.path.insert(0, ARM64_DIR)
import lsm_arm64_common as C  # noqa: E402

TMP = tempfile.mkdtemp(prefix="lsm-arm64-test-")
APPS = os.path.join(TMP, "Applications")
STATE = os.path.join(TMP, "state")
TOOLCHAIN = os.path.join(TMP, "toolchain")
CACHE = os.path.join(TMP, "cache")
os.makedirs(APPS); os.makedirs(STATE); os.makedirs(CACHE)
os.environ.update({
    "LSM_ARM64_STATE_DIR": STATE,
    "LSM_ARM64_ALLOWED_ROOTS": APPS,
    "LSM_ARM64_TOOLCHAIN": TOOLCHAIN,
    "LSM_ARM64_X86_CACHE": CACHE,
    "LSM_ARM64_TCC_DB": os.path.join(TMP, "TCC.db"),
    "LSM_ARM64_FORCE": "1",
})


def load_module(name, path):
    from importlib.machinery import SourceFileLoader
    spec = importlib.util.spec_from_loader(
        name, SourceFileLoader(name, path))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


P = load_module("lsm_arm64_preparer",
                os.path.join(ARM64_DIR, "lsm-arm64-preparer.py"))
W = load_module("lsm_arm64_watcher",
                os.path.join(ARM64_DIR, "lsm-arm64-watcher.py"))


class LaunchDaemonTests(unittest.TestCase):
    def test_preparer_retries_missed_watch_events(self):
        with open(os.path.join(ARM64_DIR, "install-arm64-preparer.sh")) as f:
            script = f.read()
        xml = script.split("<<'EOF'\n", 1)[1].split("\nEOF", 1)[0]
        config = plistlib.loads(xml.encode())
        self.assertEqual(config["Label"], "com.lsm.arm64-preparer")
        self.assertNotIn("WatchPaths", config)
        self.assertGreaterEqual(config["StartInterval"], 30)
        self.assertLessEqual(config["StartInterval"], 60)
        self.assertTrue(config["RunAtLoad"])
        for name in ("lsm-offline-setup.sh", "lsm-offline-repair.sh"):
            path = os.path.join(ARM64_DIR, "..", "provision", name)
            with open(path) as f:
                provision = f.read()
            marker = 'cat > "$D/Library/LaunchDaemons/com.lsm.arm64-preparer.plist"'
            section = provision.split(marker, 1)[1]
            xml = section.split("<<'PLIST'\n", 1)[1].split("\nPLIST", 1)[0]
            self.assertEqual(plistlib.loads(xml.encode()), config, name)

    def test_watcher_polls_because_watchpaths_can_miss_copies(self):
        # Measured 2026-12-22: a Finder copy into /Applications never
        # fired WatchPaths, and the old 1800s interval left the app
        # unprepared. All three install paths must poll every minute.
        cases = (
            (os.path.join(ROOT, "src/lsm-guest-agent",
                          "install-in-guest-linux.sh"),
             'cat > "$STAGE/com.lsm.arm64-fixer.plist"', "\nEOF"),
            (os.path.join(ARM64_DIR, "..", "provision",
                          "lsm-offline-setup.sh"),
             'cat > "$H/Library/LaunchAgents/com.lsm.arm64-fixer.plist"',
             "\nEOF"),
            (os.path.join(ARM64_DIR, "..", "provision",
                          "lsm-offline-repair.sh"),
             'cat > "$H/Library/LaunchAgents/com.lsm.arm64-fixer.plist"',
             "\nEOF"),
        )
        for path, marker, end in cases:
            with open(path) as f:
                section = f.read().split(marker, 1)[1]
            xml = section.split("<<EOF\n", 1)[1].split(end, 1)[0]
            config = plistlib.loads(xml.encode())
            self.assertEqual(config["Label"], "com.lsm.arm64-fixer", path)
            self.assertIn("/Applications", config["WatchPaths"], path)
            self.assertGreaterEqual(config["StartInterval"], 30, path)
            self.assertLessEqual(config["StartInterval"], 60, path)



def thin_macho(cputype, tag):
    hdr = struct.pack("<IIIIIIII", 0xFEEDFACF, cputype, 0, 2, 1, 24, 0, 0)
    # magic bytes must be cf fa ed fe (little-endian thin 64)
    hdr = b"\xcf\xfa\xed\xfe" + hdr[4:]
    lc_main = struct.pack("<IIQQ", 0x80000028, 24, 0, 0)
    return hdr + lc_main + tag.encode() + b"\x00" * 64


def arm_exe(tag):
    return thin_macho(0x0100000C, tag)


def make_fat(orig_arm):
    record = b"haoslice\x01\x01\x00\x00" + hashlib.sha1(orig_arm).digest()
    stub = thin_macho(0x01000007, "stub") + record
    header_size = 8 + 2 * 20
    off1 = header_size
    off2 = off1 + len(stub)
    fat = struct.pack(">II", 0xCAFEBABE, 2)
    fat += struct.pack(">IIIII", 0x01000007, 0, off1, len(stub), 0)
    fat += struct.pack(">IIIII", 0x0100000C, 0, off2, len(orig_arm), 0)
    return fat + stub + orig_arm


def write(path, data, mode=0o755):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)
    os.chmod(path, mode)


def make_app(name="Test.app", ent_tag="main"):
    app = os.path.join(APPS, name)
    if os.path.isdir(app):
        shutil.rmtree(app)
    contents = os.path.join(app, "Contents")
    write(os.path.join(contents, "Info.plist"), plistlib.dumps({
        "CFBundleExecutable": "Test",
        "CFBundleIdentifier": "com.example.test"}), 0o644)
    members = {
        "Contents/MacOS/Test": arm_exe("main-" + ent_tag),
        "Contents/Helpers/helper": arm_exe("helper"),
        "Contents/PlugIns/X.appex/Contents/MacOS/X": arm_exe("appex"),
        "Contents/XPCServices/Y.xpc/Contents/MacOS/Y": arm_exe("xpc"),
        "Contents/Library/LoginItems/Login.app/Contents/MacOS/Login":
            arm_exe("login"),
    }
    for rel, data in members.items():
        write(os.path.join(app, rel), data)
    for sub, exe in (("PlugIns/X.appex", "X"), ("XPCServices/Y.xpc", "Y"),
                     ("Library/LoginItems/Login.app", "Login")):
        write(os.path.join(contents, sub, "Contents/Info.plist"),
              plistlib.dumps({"CFBundleExecutable": exe,
                              "CFBundleIdentifier": "com.example." + exe}),
              0o644)
    files2 = {}
    for rel in members:
        if rel == "Contents/MacOS/Test":
            continue
        key = rel[len("Contents/"):]
        files2[key] = {
            "hash": hashlib.sha1(b"old").digest(),
            "hash2": hashlib.sha256(b"old").digest(),
            "requirement": 'cdhash H"' + "0" * 40 + '"',
        }
    write(os.path.join(contents, "_CodeSignature/CodeResources"),
          plistlib.dumps({"files2": files2, "rules2": {}}), 0o644)
    return app, members


def install_fake_toolchain():
    for rel in P.TOOLCHAIN_FILES:
        if rel == "toolchain.json":
            continue
        write(os.path.join(TOOLCHAIN, rel), b"fake\n")
    write(os.path.join(TOOLCHAIN, "toolchain.json"),
          json.dumps({"hao_runtime_commit": "a" * 40, "files": [
              {"path": rel, "sha256": hashlib.sha256(b"fake\n").hexdigest()}
              for rel in P.TOOLCHAIN_FILES if rel not in ("toolchain.json", "python/bin/python3")
          ]}).encode(), 0o644)


def add_resource_helper(app):
    rel = "Resources/app/bin/command"
    path = os.path.join(app, "Contents", rel)
    data = arm_exe("resource")
    write(path, data)
    seal = os.path.join(app, "Contents/_CodeSignature/CodeResources")
    with open(seal, "rb") as f:
        cr = plistlib.load(f)
    cr["files2"][rel] = {"hash2": hashlib.sha256(data).digest()}
    write(seal, plistlib.dumps(cr), 0o644)
    return path, seal, rel


class FakeRunner(P.Runner):
    def __init__(self):
        self.ent = {"com.apple.security.app-sandbox": True,
                    "com.apple.security.application-groups":
                        ["TEAM123.com.example.test"]}
        self.anchor = "trusted"
        self.embed_order = []
        self.force_sign_calls = []
        self.quarantine = None
        self.tcc_updates = []
        self.tcc_rows = [("kTCCServiceCamera", "com.example.test", "0")]

    def run(self, argv, env=None):
        if argv[:2] == ["codesign", "--force"]:
            self.force_sign_calls.append(argv)
            return subprocess.CompletedProcess(argv, 0, b"", b"")
        if argv[:2] == ["xattr", "-p"] and self.quarantine:
            return subprocess.CompletedProcess(argv, 0, self.quarantine, b"")
        if argv[:2] == ["xattr", "-dr"]:
            self.quarantine = None
            return subprocess.CompletedProcess(argv, 0, b"", b"")
        return subprocess.CompletedProcess(argv, 1, b"", b"fake")

    def _slice_cdhash(self, path, arch):
        with open(path, "rb") as f:
            data = f.read()
        for sl in C.macho_slices(data):
            if sl.arch == arch:
                return hashlib.sha1(C.slice_bytes(data, sl)).hexdigest()
        return hashlib.sha1(data).hexdigest()

    def codesign_info(self, path, arch):
        info = {"identifier": "com.example.test",
                "cdhash": self._slice_cdhash(path, arch),
                "authorities": []}
        if self.anchor == "trusted":
            info["team"] = "TEAM123"
            info["authorities"] = ["Developer ID Application: Example"]
        else:
            info["team"] = "not set"
        return info

    def codesign_verify(self, path, arch, requirement=None):
        if requirement is None:
            return True  # stub signature itself is well-formed
        return self.anchor == "trusted"

    def codesign_verify_seal(self, path, arch="x86_64"):
        return getattr(self, "seal_ok", True)

    def entitlements(self, path, arch):
        ent = dict(self.ent)
        if arch == "x86_64":
            ent["com.apple.security.cs.allow-jit"] = True
            ent["com.apple.security.cs.disable-library-validation"] = True
        return ent

    def embed(self, snapshot_path, out_path):
        with open(snapshot_path, "rb") as f:
            data = f.read()
        tag = data[56:80].split(b"\x00")[0].decode()
        self.embed_order.append(tag)
        with open(out_path, "wb") as f:
            f.write(make_fat(data))
        return True, "embedded"

    def csreq_hex(self, requirement):
        self.last_requirement = requirement
        return "deadbeef"

    def sqlite(self, db, sql):
        if "PRAGMA" in sql:
            return "0|service|TEXT\n1|client|TEXT\n2|client_type|INT\n" \
                   "3|csreq|BLOB\n4|auth_value|INT\n" \
                   "5|indirect_object_identifier|TEXT\n6|last_modified|INT\n"
        if sql.startswith("SELECT"):
            return "".join("|".join(r) + "\n" for r in self.tcc_rows)
        self.tcc_updates.append(sql)
        return ""


class PreparerTest(unittest.TestCase):
    def setUp(self):
        shutil.rmtree(STATE, ignore_errors=True)
        os.makedirs(STATE)
        os.chmod(STATE, 0o755)
        install_fake_toolchain()
        self.fake = FakeRunner()
        P.RUNNER = self.fake
        os.environ.pop("LSM_ARM64_RENAME_FALLBACK", None)
        # TCC.db presence toggles migration; default present.
        write(os.path.join(TMP, "TCC.db"), b"fake", 0o644)

    def test_discover_and_prepare_order_and_registry(self):
        app, members = make_app()
        kinds = {m.kind for m in C.discover_members(app)}
        self.assertEqual(kinds, {"main", "helper", "appex", "xpc",
                                 "login-item"})
        result = P.prepare(app)
        self.assertEqual(result["status"], "embedded")
        # Nested embedded before main; no post-embed re-sign anywhere.
        self.assertEqual(self.fake.embed_order[-1], "main-main")
        self.assertEqual(set(self.fake.embed_order[:-1]),
                         {"helper", "appex", "xpc", "login"})
        self.assertEqual(self.fake.force_sign_calls, [])
        # CodeResources: fat DR requirement + updated hashes.
        with open(os.path.join(
                app, "Contents/_CodeSignature/CodeResources"), "rb") as f:
            cr = plistlib.load(f)
        entry = cr["files2"]["Helpers/helper"]
        self.assertRegex(
            entry["requirement"],
            r'^\(cdhash H"[0-9a-f]{40}" or cdhash H"[0-9a-f]{40}"\)$')
        with open(os.path.join(app, "Contents/Helpers/helper"), "rb") as f:
            helper_bytes = f.read()
        self.assertEqual(entry["hash2"],
                         hashlib.sha256(helper_bytes).digest())
        # Registry rows for every member, stub != arm, team recorded.
        with open(os.path.join(STATE, P.REGISTRY_NAME)) as f:
            rows = C.parse_registry(f.read())
        self.assertEqual(len(rows), 5)
        self.assertTrue(all(r["team_id"] == "TEAM123" for r in rows))
        # TCC: only the pre-existing granted row updated, no INSERT.
        self.assertEqual(len(self.fake.tcc_updates), 1)
        self.assertIn("UPDATE access SET csreq=X'deadbeef'",
                      self.fake.tcc_updates[0])
        self.assertNotIn("INSERT", self.fake.tcc_updates[0])
        self.assertRegex(self.fake.last_requirement,
                         r'^\(cdhash H".+" or cdhash H".+"\)$')
        # Idempotent second prepare.
        self.assertEqual(P.prepare(app)["detail"], "already current")
        # Watcher sees embedded.
        self.assertEqual(W.classify_app(app)[0], "embedded")

    def test_revert_restores_originals(self):
        app, members = make_app()
        P.prepare(app)
        P.revert(app)
        for rel, data in members.items():
            with open(os.path.join(app, rel), "rb") as f:
                self.assertEqual(f.read(), data, rel)
        with open(os.path.join(STATE, P.REGISTRY_NAME)) as f:
            self.assertEqual(C.parse_registry(f.read()), [])

    def test_revert_refuses_symlinked_parent_before_any_write(self):
        app, _ = make_app()
        P.prepare(app)
        main = C.bundle_executable(app)
        with open(main, "rb") as f:
            main_before = f.read()
        helpers = os.path.join(app, "Contents", "Helpers")
        outside = os.path.join(TMP, "outside-helpers")
        os.rename(helpers, outside)
        os.symlink(outside, helpers)
        with open(os.path.join(outside, "helper"), "rb") as f:
            outside_before = f.read()
        try:
            with self.assertRaisesRegex(P.Hold, "symlink"):
                P.revert(app)
            with open(main, "rb") as f:
                self.assertEqual(f.read(), main_before)
            with open(os.path.join(outside, "helper"), "rb") as f:
                self.assertEqual(f.read(), outside_before)
        finally:
            os.unlink(helpers)
            os.rename(outside, helpers)

    def test_revert_refuses_updated_executable_before_any_write(self):
        app, _ = make_app()
        P.prepare(app)
        main = C.bundle_executable(app)
        with open(main, "rb") as f:
            main_before = f.read()
        write(os.path.join(app, "Contents/Helpers/helper"), arm_exe("updated"))
        with self.assertRaisesRegex(P.Hold, "updated since preparation"):
            P.revert(app)
        with open(main, "rb") as f:
            self.assertEqual(f.read(), main_before)

    def test_backup_digest_rejects_paths(self):
        with self.assertRaisesRegex(P.Hold, "invalid backup digest"):
            P.original_bytes("../outside")

    def test_opt_in_rename_fallback_reverts_verified_backup(self):
        app, members = make_app()
        self.fake.ent = {}
        os.unlink(os.path.join(TOOLCHAIN, "build/hao-stub"))
        launcher = os.path.join(TMP, "launcher")
        write(launcher, thin_macho(0x01000007, "launcher"))
        with mock.patch.dict(os.environ, {
                "LSM_ARM64_RENAME_FALLBACK": "1",
                "LSM_ARM64_LAUNCHER": launcher}):
            self.assertEqual(P.prepare(app)["status"], "rename-fallback")
        self.assertEqual(P.revert(app)["status"], "reverted")
        main = C.bundle_executable(app)
        with open(main, "rb") as f:
            self.assertEqual(f.read(), members["Contents/MacOS/Test"])
        self.assertFalse(os.path.lexists(main + ".lsm-arm64"))

    def test_watcher_inspects_large_fat_executable(self):
        app, _ = make_app()
        P.prepare(app)
        main = os.path.join(app, "Contents/MacOS/Test")
        arm = arm_exe("large")
        # The marker straddles a read boundary. The ARM slice is beyond
        # the old 64 MiB watcher limit.
        stub = b"\x00" * ((1 << 20) - 4) + b"haoslice\x01"
        stub_offset, arm_offset = 4096, (64 << 20) + 4096
        header = struct.pack(">II", 0xCAFEBABE, 2)
        header += struct.pack(">IIIII", 0x01000007, 0, stub_offset, len(stub), 0)
        header += struct.pack(">IIIII", 0x0100000C, 0, arm_offset, len(arm), 0)
        with open(main, "wb") as f:
            f.write(header)
            f.seek(stub_offset); f.write(stub)
            f.seek(arm_offset); f.write(arm)
        archs, record, _ = W.inspect_executable(main)
        self.assertEqual(archs, {"x86_64", "arm64"})
        self.assertTrue(record)
        self.assertEqual(W.classify_app(app)[0], "embedded")

    def test_toolchain_manifest_rejects_unpinned_and_tampered_files(self):
        manifest = os.path.join(TOOLCHAIN, "toolchain.json")
        with open(manifest) as f:
            data = json.load(f)
        self.assertTrue(P.check_toolchain()["ok"])
        data["files"] = [e for e in data["files"] if e["path"] != "hao-embed"]
        write(manifest, json.dumps(data).encode())
        self.assertIn("hao-embed(unpinned)", P.check_toolchain()["missing"])
        install_fake_toolchain()
        write(os.path.join(TOOLCHAIN, "hao-embed"), b"changed")
        self.assertIn("hao-embed(hash-mismatch)", P.check_toolchain()["missing"])

    def test_toolchain_manifest_rejects_invalid_and_duplicate_entries(self):
        manifest = os.path.join(TOOLCHAIN, "toolchain.json")
        with open(manifest) as f:
            data = json.load(f)
        data["files"].append(data["files"][0])
        write(manifest, json.dumps(data).encode())
        self.assertIn("toolchain.json(invalid-manifest)", P.check_toolchain()["missing"])
        data["files"].pop()
        data["hao_runtime_commit"] = "unknown"
        write(manifest, json.dumps(data).encode())
        self.assertIn("toolchain.json(invalid-commit)", P.check_toolchain()["missing"])
        write(manifest, b"{")
        self.assertIn("toolchain.json(invalid-manifest)", P.check_toolchain()["missing"])

    def test_toolchain_missing_holds_entitlement_app(self):
        app, members = make_app()
        os.unlink(os.path.join(TOOLCHAIN, "build/hao-stub"))
        with self.assertRaises(P.Hold):
            P.prepare(app)
        with open(os.path.join(app, "Contents/MacOS/Test"), "rb") as f:
            self.assertEqual(f.read(), members["Contents/MacOS/Test"])
        st = P.status([app])["bundles"][app]
        self.assertEqual(st["status"], "held")
        self.assertIn("refusing to drop entitlements", st["hold_reason"])

    def test_rename_fallback_only_opt_in_entitlement_less(self):
        app, _ = make_app()
        self.fake.ent = {}
        os.unlink(os.path.join(TOOLCHAIN, "build/hao-stub"))
        with self.assertRaises(P.Hold):  # not opted in
            P.prepare(app)
        launcher = os.path.join(TMP, "launcher")
        write(launcher, thin_macho(0x01000007, "launcher"))
        os.environ["LSM_ARM64_RENAME_FALLBACK"] = "1"
        os.environ["LSM_ARM64_LAUNCHER"] = launcher
        try:
            self.assertEqual(P.prepare(app)["status"], "rename-fallback")
        finally:
            os.environ.pop("LSM_ARM64_RENAME_FALLBACK", None)
        # Entitlement-claiming app never rename-fallbacks, even opted in.
        app2, _ = make_app("Other.app")
        self.fake.ent = {"com.apple.security.app-sandbox": True}
        os.environ["LSM_ARM64_RENAME_FALLBACK"] = "1"
        try:
            with self.assertRaises(P.Hold):
                P.prepare(app2)
        finally:
            os.environ.pop("LSM_ARM64_RENAME_FALLBACK", None)

    def test_quarantine_approval_binding(self):
        app, _ = make_app()
        self.fake.quarantine = b"0083;00000000;Safari;"
        with self.assertRaises(P.Hold):
            P.prepare(app)
        self.assertEqual(P.status([app])["bundles"][app]["status"],
                         "quarantine-pending")
        P.approve_quarantine(app)
        self.assertEqual(P.prepare(app)["status"], "embedded")
        self.assertIsNone(self.fake.quarantine)  # cleared under record

    def test_approve_and_prepare_embeds_immediately(self):
        # One call: approval record + embed, no daemon poll between
        # (the ~70 s invisible-unopenable window, 2026-12-22).
        app, _ = make_app()
        self.fake.quarantine = b"0083;00000000;Safari;"
        result = P.approve_and_prepare(app)
        self.assertEqual(result["status"], "embedded")
        self.assertEqual(result["quarantine_approval"],
                         "quarantine-approved")
        self.assertIsNone(self.fake.quarantine)
        # Not quarantined: still prepares (approval is a no-op record).
        app2, _ = make_app()
        result = P.approve_and_prepare(app2)
        self.assertEqual(result["status"], "embedded")
        self.assertEqual(result["quarantine_approval"], "not-quarantined")

    def test_adhoc_restricted_refused(self):
        app, _ = make_app()
        self.fake.anchor = "adhoc"
        with self.assertRaises(P.Hold):
            P.prepare(app)

    def test_path_policy(self):
        app, _ = make_app()
        link = os.path.join(APPS, "Link.app")
        if os.path.lexists(link):
            os.unlink(link)
        os.symlink(app, link)
        with self.assertRaises(P.Hold):
            P.prepare(link)
        with self.assertRaises(P.Hold):
            P.prepare("/etc/passwd.app")
        with self.assertRaises(P.Hold):
            P.prepare(APPS + "/../Applications/Test.app")

    def test_update_reembed_bumps_generation(self):
        app, _ = make_app()
        P.prepare(app)
        # Updater replaces main with a fresh arm64-only build.
        write(os.path.join(app, "Contents/MacOS/Test"), arm_exe("main-v2"))
        result = P.prepare(app)
        self.assertEqual(result["generation"], 2)
        with open(os.path.join(STATE, P.REGISTRY_NAME)) as f:
            rows = C.parse_registry(f.read())
        self.assertTrue(all(r["generation"] == "2" for r in rows))

    def test_symlinked_contents_not_followed(self):
        app, members = make_app()
        outside = os.path.join(TMP, "Outside.app")
        if os.path.isdir(outside):
            shutil.rmtree(outside)
        shutil.copytree(app, outside)
        shutil.rmtree(os.path.join(app, "Contents"))
        os.symlink(os.path.join(outside, "Contents"),
                   os.path.join(app, "Contents"))
        self.assertEqual(C.discover_members(app), [])
        with self.assertRaises(P.Hold):
            P.prepare(app)
        with open(os.path.join(outside, "Contents/MacOS/Test"), "rb") as f:
            self.assertEqual(f.read(), members["Contents/MacOS/Test"])

    def test_nested_update_after_embedded_reprepared(self):
        app, _ = make_app()
        P.prepare(app)
        write(os.path.join(app, "Contents/Helpers/helper"),
              arm_exe("helper-v2"))
        result = P.prepare(app)
        self.assertEqual(result["status"], "embedded")
        self.assertEqual(result["generation"], 2)
        with open(os.path.join(STATE, P.REGISTRY_NAME)) as f:
            rows = C.parse_registry(f.read())
        self.assertEqual(len(rows), 5)

    def test_native_main_with_arm_helpers_is_reported_and_held(self):
        app, _members = make_app()
        main = C.bundle_executable(app)
        write(main, thin_macho(0x01000007, "native-main"))
        self.assertEqual(W.classify_app(app)[0], "arm64-only")
        before = {}
        for m in C.discover_members(app):
            with open(m.executable, "rb") as f:
                before[m.rel] = f.read()
        with self.assertRaisesRegex(P.Hold, "native main with arm64-only"):
            P.prepare(app)
        for m in C.discover_members(app):
            with open(m.executable, "rb") as f:
                self.assertEqual(f.read(), before[m.rel])
        self.assertEqual(P.load_state()["bundles"][app]["status"], "held")
        for m in C.discover_members(app):
            if m.kind != "main":
                write(m.executable, thin_macho(0x01000007, "native"))
        self.assertEqual(W.classify_app(app)[0], "universal")
        self.assertEqual(P.prepare(app)["status"], "superseded-universal")
        self.assertNotIn("hold_reason", P.load_state()["bundles"][app])

    def test_native_main_without_arm_helpers_remains_universal(self):
        app, _members = make_app()
        for m in C.discover_members(app):
            write(m.executable, thin_macho(0x01000007, "native"))
        self.assertEqual(W.classify_app(app)[0], "universal")
        self.assertEqual(P.prepare(app)["status"], "universal")

    def test_sealed_resource_helper_is_embedded_and_reverted(self):
        app, _ = make_app()
        path, seal, rel = add_resource_helper(app)
        self.assertIn("resource-helper", {m.kind for m in C.discover_members(app)})
        self.assertEqual(P.prepare(app)["status"], "embedded")
        with open(path, "rb") as f:
            data = f.read()
        with open(seal, "rb") as f:
            cr = plistlib.load(f)
        self.assertEqual(cr["files2"][rel]["hash2"], hashlib.sha256(data).digest())
        self.assertEqual(P.prepare(app)["detail"], "already current")
        P.revert(app)
        with open(path, "rb") as f:
            self.assertEqual(f.read(), arm_exe("resource"))

    def test_tampered_resource_helper_and_invalid_seal_are_held(self):
        app, _ = make_app()
        path, _seal, _rel = add_resource_helper(app)
        write(path, arm_exe("tampered"))
        with self.assertRaisesRegex(P.Hold, "does not match the app seal"):
            P.prepare(app)
        write(path, arm_exe("resource"))
        self.fake.seal_ok = False
        with self.assertRaisesRegex(P.Hold, "resource seal is incomplete or invalid"):
            P.prepare(app)
        with open(path, "rb") as f:
            self.assertEqual(f.read(), arm_exe("resource"))

    def test_resource_discovery_excludes_nested_and_linked_files(self):
        app, _ = make_app()
        path, seal, rel = add_resource_helper(app)
        with open(seal, "rb") as f:
            cr = plistlib.load(f)
        nested = "Resources/app/Other.framework/command"
        write(os.path.join(app, "Contents", nested), arm_exe("nested"))
        cr["files2"][nested] = {"hash2": hashlib.sha256(arm_exe("nested")).digest()}
        linked = "Resources/app/bin/linked"
        os.symlink(path, os.path.join(app, "Contents", linked))
        cr["files2"][linked] = cr["files2"][rel]
        cr["files2"]["Resources/app/bin/signed-bundle"] = {
            "hash2": b"x" * 32, "requirement": "identifier example"}
        cr["files2"]["Resources/app/../../outside"] = {"hash2": b"x" * 32}
        write(seal, plistlib.dumps(cr), 0o644)
        self.assertEqual(list(C.resource_executables(app)), [path])

    def test_incomplete_seal_holds_before_any_embedding(self):
        app, members = make_app()
        self.fake.seal_ok = False
        with self.assertRaisesRegex(P.Hold, "resource seal is incomplete or invalid"):
            P.prepare(app, dry_run=True)
        self.assertNotIn(app, P.load_state()["bundles"])
        with self.assertRaisesRegex(P.Hold, "resource seal is incomplete or invalid"):
            P.prepare(app)
        self.assertEqual(self.fake.embed_order, [])
        for rel, data in members.items():
            with open(os.path.join(app, rel), "rb") as f:
                self.assertEqual(f.read(), data)
        self.assertEqual(P.status([app])["bundles"][app]["status"], "held")

    def test_watcher_retries_incomplete_copy_before_request(self):
        app, _ = make_app()
        pending, requests = [], []
        with mock.patch.object(W, "bundle_ready", side_effect=[False, False, True]), \
                mock.patch.object(W, "request", side_effect=lambda a, p: requests.append(p) or "id"), \
                mock.patch.object(W, "log"):
            W.process_app(app, pending=pending)
            self.assertEqual(pending, [app])
            self.assertEqual(requests, [])
            W.retry_pending(pending, delays=(0, 0))
        self.assertEqual(requests, [app])

    def test_broken_seal_repaired_by_rebind(self):
        # Partial-then-full embed resealed top CodeResources after
        # main was embedded: seal verify fails, prepare must re-bind
        # the main stub instead of reporting "already current".
        app, _members = make_app()
        self.assertEqual(P.prepare(app)["generation"], 1)
        # The seal changed on disk (partial-then-full embed resealed
        # it): the verified fingerprint no longer matches, so the
        # full verification path runs and finds the broken seal.
        seal = os.path.join(app, "Contents/_CodeSignature/CodeResources")
        with open(seal, "rb") as f:
            cr = plistlib.load(f)
        cr["resealed"] = True
        write(seal, plistlib.dumps(cr), 0o644)
        self.fake.seal_ok = False
        orig_rebind = P._rebind_embedded_main
        def fake_rebind(member, member_recs):
            self.fake.seal_ok = True
            return True
        P._rebind_embedded_main = fake_rebind
        try:
            result = P.prepare(app)
        finally:
            P._rebind_embedded_main = orig_rebind
        self.assertEqual(result["detail"], "seal repaired (stub re-bound)")
        self.assertEqual(result["generation"], 2)

    def test_dry_run_does_not_repair_broken_seal(self):
        app, _members = make_app()
        P.prepare(app)
        seal = os.path.join(app, "Contents/_CodeSignature/CodeResources")
        with open(seal, "rb") as f:
            cr = plistlib.load(f)
        cr["resealed"] = True
        write(seal, plistlib.dumps(cr), 0o644)
        self.fake.seal_ok = False
        main = C.bundle_executable(app)
        with open(main, "rb") as f:
            before = f.read()
        state_before = P.load_state()
        orig_rebind = P._rebind_embedded_main
        def unexpected_rebind(*args):
            self.fail("dry-run must not modify the bundle")
        P._rebind_embedded_main = unexpected_rebind
        try:
            result = P.prepare(app, dry_run=True)
        finally:
            P._rebind_embedded_main = orig_rebind
        self.assertEqual(result["status"], "dry-run")
        self.assertEqual(result["action"], "repair-seal")
        with open(main, "rb") as f:
            self.assertEqual(f.read(), before)
        self.assertEqual(P.load_state(), state_before)

    def test_partial_embed_failure_keeps_rows_and_revert(self):
        app, members = make_app()
        orig_embed = self.fake.embed
        calls = [0]

        def flaky(snap, out):
            calls[0] += 1
            if calls[0] == 3:
                return False, "boom"
            return orig_embed(snap, out)
        self.fake.embed = flaky
        with self.assertRaises(P.Hold):
            P.prepare(app)
        st = P.status([app])["bundles"][app]
        self.assertEqual(st["status"], "partial-embedded")
        with open(os.path.join(STATE, P.REGISTRY_NAME)) as f:
            self.assertEqual(len(C.parse_registry(f.read())), 2)
        P.revert(app)
        for rel, data in members.items():
            with open(os.path.join(app, rel), "rb") as f:
                self.assertEqual(f.read(), data, rel)

    def test_rename_fallback_blocked_by_helper_entitlements(self):
        # Main claims nothing, helpers claim restricted entitlements:
        # rename fallback would re-sign the whole bundle and drop them.
        app, _ = make_app()
        os.unlink(os.path.join(TOOLCHAIN, "build/hao-stub"))
        orig_ent = self.fake.entitlements

        def ent(path, arch):
            with open(path, "rb") as f:
                data = f.read()
            if b"main-" in data:
                return {}
            return orig_ent(path, arch)
        self.fake.entitlements = ent
        os.environ["LSM_ARM64_RENAME_FALLBACK"] = "1"
        try:
            with self.assertRaises(P.Hold):
                P.prepare(app)
        finally:
            os.environ.pop("LSM_ARM64_RENAME_FALLBACK", None)


    # ------------------------------------------------ queue dedupe
    def _queue(self, name, action, app):
        req_dir = os.path.join(STATE, "requests")
        os.makedirs(req_dir, exist_ok=True)
        with open(os.path.join(req_dir, name), "w") as f:
            json.dump({"action": action, "app": app,
                       "requested_at": 1}, f)

    def test_serve_collapses_duplicate_requests(self):
        app, _ = make_app()
        # Random-named duplicates as queued by older watchers.
        for name in ("501-aaa.json", "501-bbb.json", "501-ccc.json"):
            self._queue(name, "prepare", app)
        results = P.serve_once()
        self.assertEqual(len(results), 3)
        self.assertTrue(all(r["ok"] for r in results))
        self.assertEqual([bool(r.get("duplicate")) for r in results],
                         [False, True, True])
        self.assertEqual(results[1]["duplicate_of"], "501-aaa.json")
        # Embedded once, not three times.
        self.assertEqual(len(self.fake.embed_order), 5)
        self.assertEqual(os.listdir(os.path.join(STATE, "requests")), [])
        self.assertEqual(
            sorted(os.listdir(os.path.join(STATE, "results"))),
            ["501-aaa.json", "501-bbb.json", "501-ccc.json"])
        with open(os.path.join(STATE, "results", "501-bbb.json")) as f:
            self.assertTrue(json.load(f)["duplicate"])

    def test_serve_does_not_collapse_different_actions(self):
        app, members = make_app()
        self._queue("501-a.json", "prepare", app)
        self._queue("501-b.json", "prepare", app)
        self._queue("501-c.json", "revert", app)
        results = P.serve_once()
        self.assertEqual([r.get("status") for r in results],
                         ["embedded", "embedded", "reverted"])
        self.assertTrue(results[1]["duplicate"])
        with open(os.path.join(app, "Contents/MacOS/Test"), "rb") as f:
            self.assertEqual(f.read(), members["Contents/MacOS/Test"])

    def test_serve_duplicate_of_held_request_shares_error(self):
        app, _ = make_app()
        self.fake.anchor = "adhoc"
        self._queue("501-a.json", "prepare", app)
        self._queue("501-b.json", "prepare", app)
        results = P.serve_once()
        self.assertEqual([r["ok"] for r in results], [False, False])
        self.assertTrue(results[1]["duplicate"])
        self.assertEqual(results[0]["error"], results[1]["error"])

    def test_watcher_request_is_deterministic_and_deduped(self):
        app, _ = make_app()
        first = W.request("prepare", app)
        self.assertIsNotNone(first)
        self.assertEqual(first, C.request_name(os.getuid(), "prepare", app))
        self.assertIsNone(W.request("prepare", app))  # already queued
        req_dir = os.path.join(STATE, "requests")
        self.assertEqual(os.listdir(req_dir), [first])
        other, _ = make_app("Other.app")
        self.assertIsNotNone(W.request("prepare", other))
        self.assertEqual(len(os.listdir(req_dir)), 2)

    def test_watcher_suppresses_unchanged_embedded_app(self):
        app, _ = make_app()
        P.prepare(app)
        watcher_state = {}
        W.process_app(app, watcher_state=watcher_state)
        req_dir = os.path.join(STATE, "requests")
        self.assertEqual(len(os.listdir(req_dir)), 1)
        # Preparer drains the queue; unchanged bundle: no re-request.
        os.unlink(os.path.join(req_dir, os.listdir(req_dir)[0]))
        W.process_app(app, watcher_state=watcher_state)
        self.assertEqual(os.listdir(req_dir), [])
        # Bundle changed: re-request immediately.
        helper = os.path.join(app, "Contents/Helpers/helper")
        with open(helper, "ab") as f:
            f.write(b"\x00")
        W.process_app(app, watcher_state=watcher_state)
        self.assertEqual(len(os.listdir(req_dir)), 1)
        # Toolchain commit moved: re-request even if bundle unchanged.
        os.unlink(os.path.join(req_dir, os.listdir(req_dir)[0]))
        watcher_state[app]["toolchain_commit"] = "b" * 40
        W.process_app(app, watcher_state=watcher_state)
        self.assertEqual(len(os.listdir(req_dir)), 1)

    def test_watcher_arm64_only_retry_window(self):
        app, _ = make_app()
        watcher_state = {}
        with mock.patch.object(W, "bundle_ready", return_value=True), \
                mock.patch.object(W, "log"):
            W.process_app(app, pending=[], watcher_state=watcher_state)
            req_dir = os.path.join(STATE, "requests")
            self.assertEqual(len(os.listdir(req_dir)), 1)
            os.unlink(os.path.join(req_dir, os.listdir(req_dir)[0]))
            # Inside the retry window an unchanged held app is not
            # re-queued on every scan...
            W.process_app(app, pending=[], watcher_state=watcher_state)
            self.assertEqual(os.listdir(req_dir), [])
            # ...but it is retried once the window passes.
            watcher_state[app]["requested_at"] -= \
                W.ARM64_RETRY_SECONDS + 1
            W.process_app(app, pending=[], watcher_state=watcher_state)
            self.assertEqual(len(os.listdir(req_dir)), 1)

    def _prompting(self, outcome, qval=b"0183;6b2a3bb8;Safari;UUID"):
        """Patch the dialog + quarantine probe; returns prompt calls."""
        calls = []
        patches = [
            mock.patch.object(W, "bundle_ready", return_value=True),
            mock.patch.object(W, "quarantine_value", return_value=qval),
            mock.patch.object(W, "run_quarantine_prompt",
                              side_effect=lambda app: calls.append(app)
                              or outcome),
            mock.patch.object(W, "OSASCRIPT", "/bin/sh"),
            mock.patch.object(W, "PREPARER", __file__),
            mock.patch.object(W, "PREPARER_PYTHON", "/bin/sh"),
            mock.patch.object(W, "log"),
        ]
        for patch in patches:
            patch.start()
            self.addCleanup(patch.stop)
        return calls

    def test_quarantine_prompt_approved_embeds_and_never_repeats(self):
        app, _ = make_app()
        calls = self._prompting("approved")
        watcher_state = {}
        W.process_app(app, pending=[], watcher_state=watcher_state)
        self.assertEqual(calls, [app])
        rec = watcher_state[app]["quarantine_prompt"]
        self.assertEqual(rec["outcome"], "approved")
        # Approval embedded synchronously (approve-and-prepare), so
        # only the initial scan request is queued -- no re-queue for
        # the preparer daemon poll. Drain it and rescan unchanged
        # bytes: no second dialog for the same fingerprint +
        # quarantine.
        req_dir = os.path.join(STATE, "requests")
        self.assertEqual(len(os.listdir(req_dir)), 1)
        for name in os.listdir(req_dir):
            os.unlink(os.path.join(req_dir, name))
        W.process_app(app, pending=[], watcher_state=watcher_state)
        self.assertEqual(calls, [app])

    def test_prompt_script_approves_and_prepares_with_dialogs(self):
        # The administrator-authenticated command must be
        # approve-and-prepare (approval + embed in one process/lock),
        # the approval dialog must say to wait for preparation, and
        # a completion dialog must follow a successful embed.
        self.assertIn("approve-and-prepare --uid", W.PROMPT_SCRIPT)
        self.assertNotIn("approve-quarantine --uid", W.PROMPT_SCRIPT)
        self.assertIn("準備が完了するまで", W.PROMPT_SCRIPT)
        self.assertIn("準備が完了しました", W.PROMPT_SCRIPT)
        self.assertIn("prepare-failed", W.PROMPT_SCRIPT)
        self.assertIn("with administrator privileges", W.PROMPT_SCRIPT)

    def test_quarantine_prompt_prepare_failed_cools_down(self):
        app, _ = make_app()
        calls = self._prompting("prepare-failed")
        watcher_state = {}
        W.process_app(app, pending=[], watcher_state=watcher_state)
        W.process_app(app, pending=[], watcher_state=watcher_state)
        self.assertEqual(calls, [app])
        watcher_state[app]["quarantine_prompt"]["at"] -= \
            W.PROMPT_COOLDOWN_SECONDS["prepare-failed"] + 1
        W.process_app(app, pending=[], watcher_state=watcher_state)
        self.assertEqual(calls, [app, app])

    def test_quarantine_prompt_declined_cools_down_a_day(self):
        app, _ = make_app()
        calls = self._prompting("declined")
        watcher_state = {}
        W.process_app(app, pending=[], watcher_state=watcher_state)
        W.process_app(app, pending=[], watcher_state=watcher_state)
        self.assertEqual(calls, [app])
        watcher_state[app]["quarantine_prompt"]["at"] -= \
            W.PROMPT_COOLDOWN_SECONDS["declined"] + 1
        W.process_app(app, pending=[], watcher_state=watcher_state)
        self.assertEqual(calls, [app, app])

    def test_quarantine_prompt_gave_up_and_auth_failed_cooldowns(self):
        for outcome in ("gave-up", "auth-failed"):
            app, _ = make_app()
            calls = self._prompting(outcome)
            watcher_state = {}
            W.process_app(app, pending=[], watcher_state=watcher_state)
            W.process_app(app, pending=[], watcher_state=watcher_state)
            self.assertEqual(calls, [app], outcome)
            watcher_state[app]["quarantine_prompt"]["at"] -= \
                W.PROMPT_COOLDOWN_SECONDS[outcome] + 1
            W.process_app(app, pending=[], watcher_state=watcher_state)
            self.assertEqual(calls, [app, app], outcome)

    def test_no_quarantine_no_prompt_and_budget_caps_dialogs(self):
        app, _ = make_app()
        calls = self._prompting("approved", qval=None)
        W.process_app(app, pending=[], watcher_state={})
        self.assertEqual(calls, [])
        # Budget exhausted (another app already prompted this run).
        calls = self._prompting("approved")
        W.process_app(app, pending=[], watcher_state={},
                      prompt_budget=[0])
        self.assertEqual(calls, [])

    def test_quarantine_prompt_record_survives_re_request(self):
        # process_app used to replace the whole watcher-state record
        # on request; that would forget a decline and re-prompt.
        app, _ = make_app()
        calls = self._prompting("declined")
        watcher_state = {}
        W.process_app(app, pending=[], watcher_state=watcher_state)
        watcher_state[app]["requested_at"] -= W.ARM64_RETRY_SECONDS + 1
        req_dir = os.path.join(STATE, "requests")
        for name in os.listdir(req_dir):
            os.unlink(os.path.join(req_dir, name))
        W.process_app(app, pending=[], watcher_state=watcher_state)
        self.assertEqual(calls, [app])
        self.assertIn("quarantine_prompt", watcher_state[app])

    def test_already_current_fast_path_skips_codesign(self):
        app, _ = make_app()
        P.prepare(app)
        calls = []
        for name in ("codesign_info", "codesign_verify",
                     "codesign_verify_seal"):
            orig = getattr(self.fake, name)
            def counting(*args, _orig=orig, _name=name, **kwargs):
                calls.append(_name)
                return _orig(*args, **kwargs)
            setattr(self.fake, name, counting)
        result = P.prepare(app)
        self.assertEqual(result["detail"], "already current")
        self.assertEqual(calls, [])

    def test_legacy_state_records_fingerprint_then_fast(self):
        # State written before verified_fingerprint existed: first
        # prepare fully verifies and records it, second is fast.
        app, _ = make_app()
        P.prepare(app)
        state = P.load_state()
        del state["bundles"][app]["verified_fingerprint"]
        P.save_state(state)
        calls = []
        orig = self.fake.codesign_verify
        self.fake.codesign_verify = \
            lambda *a, **k: calls.append(a) or orig(*a, **k)
        self.assertEqual(P.prepare(app)["detail"], "already current")
        self.assertTrue(calls)  # full verification ran
        self.assertIn("verified_fingerprint",
                      P.load_state()["bundles"][app])
        calls.clear()
        self.assertEqual(P.prepare(app)["detail"], "already current")
        self.assertEqual(calls, [])

    def test_tampered_embedded_member_still_refused(self):
        app, _ = make_app()
        P.prepare(app)
        helper = os.path.join(app, "Contents/Helpers/helper")
        st = os.stat(helper)
        with open(helper, "r+b") as f:
            data = bytearray(f.read())
            data[-1] ^= 0xFF  # flip a code byte, same size
            f.seek(0)
            f.write(data)
        # Preserve mtime: only the content hash can catch this.
        os.utime(helper, ns=(st.st_atime_ns, st.st_mtime_ns))
        with self.assertRaisesRegex(P.Hold, "cdhash mismatch|tampered"):
            P.prepare(app)

    def test_fake_stub_member_still_refused(self):
        app, _ = make_app()
        P.prepare(app)
        helper = os.path.join(app, "Contents/Helpers/helper")
        write(helper, make_fat(arm_exe("evil")))
        with self.assertRaisesRegex(P.Hold, "cdhash mismatch|tampered"):
            P.prepare(app)


class PureLogicTest(unittest.TestCase):
    def test_discover_bare_macos_executables(self):
        with tempfile.TemporaryDirectory() as tmp:
            app = os.path.join(tmp, "Editor.app")
            contents = os.path.join(app, "Contents")
            macos = os.path.join(contents, "MacOS")
            write(os.path.join(contents, "Info.plist"),
                  plistlib.dumps({"CFBundleExecutable": "Editor"}), 0o644)
            for name in ("Editor", "cli", "git"):
                write(os.path.join(macos, name), arm_exe(name))
            os.symlink(os.path.join(macos, "cli"), os.path.join(macos, "alias"))
            write(os.path.join(macos, "data"), b"data", 0o644)
            write(os.path.join(macos, "script"), b"#!/bin/sh\n", 0o755)
            members = C.discover_members(app)
            self.assertEqual({m.rel for m in members},
                             {"Contents/MacOS/Editor", "Contents/MacOS/cli",
                              "Contents/MacOS/git"})
            self.assertEqual(members[-1].kind, "main")

    def test_staged_bundle_preserves_implicit_executable_name(self):
        with tempfile.TemporaryDirectory() as tmp:
            bundle = os.path.join(tmp, "Code Helper (GPU).app")
            exe = os.path.join(bundle, "Contents", "MacOS", "Code Helper (GPU)")
            os.makedirs(os.path.dirname(exe))
            info = plistlib.dumps({"CFBundleName": "Code Helper (GPU)"})
            with open(os.path.join(bundle, "Contents", "Info.plist"), "wb") as f:
                f.write(info)
            member = C.Member("helper", bundle, exe, tmp)
            snap = P._snapshot_for_embed(tmp, 0, member, exe, b"executable", None)
            self.assertTrue(snap.endswith("Code Helper (GPU).app/Contents/MacOS/Code Helper (GPU)"))
            staged_info = os.path.join(P._staged_bundle(tmp, "snap", 0, member),
                                       "Contents", "Info.plist")
            with open(staged_info, "rb") as f:
                self.assertEqual(f.read(), info)
            self.assertTrue(P._staged_bundle(tmp, "out", 0, member).endswith(
                "Code Helper (GPU).app"))

    def test_original_hao_entitlements_prevent_rename_fallback(self):
        for key in C.HAO_ENTITLEMENTS:
            with self.subTest(key=key):
                category = C.classify_entitlements({key: True}, False)
                self.assertEqual(category, "public")
                self.assertEqual(C.fallback_decision(category, False, True)[0],
                                 "hold")

    def test_entitlement_read_failure_is_not_an_empty_set(self):
        runner = P.Runner()
        for rc, data in ((1, b""), (0, b"not a plist"),
                         (0, plistlib.dumps(["wrong type"])),
                         (0, b'<?xml version="1.0"?><plist><dict>')):
            with self.subTest(rc=rc, data=data):
                runner.run = lambda argv, rc=rc, data=data: (
                    subprocess.CompletedProcess(argv, rc, data, b""))
                with self.assertRaises(P.Hold):
                    runner.entitlements("/example", "arm64")

    def test_entitlement_read_success(self):
        runner = P.Runner()
        for data, expected in ((b"", {}), (plistlib.dumps({"example": True}),
                                            {"example": True})):
            with self.subTest(data=data):
                runner.run = lambda argv, data=data: (
                    subprocess.CompletedProcess(argv, 0, data, b""))
                self.assertEqual(runner.entitlements("/example", "arm64"), expected)

    def test_registry_validation(self):
        row = {"stub_cdhash": "a" * 40, "arm_cdhash": "b" * 40,
               "arch": "arm64", "executable_path": "/Applications/X.app/Contents/MacOS/X",
               "bundle_id": "com.example.x", "signing_identifier": "com.example.x",
               "team_id": "TEAM123", "entitlements_sha256": "-",
               "profile_sha256": "-", "hao_runtime_commit": "c" * 40,
               "generation": "1"}
        C.validate_registry([row])
        chain = dict(row, stub_cdhash="b" * 40, arm_cdhash="d" * 40,
                     executable_path="/Applications/Y.app/Contents/MacOS/Y")
        with self.assertRaises(C.RegistryError):
            C.validate_registry([row, chain])
        with self.assertRaises(C.RegistryError):
            C.validate_registry([row, dict(row)])

    def test_fallback_matrix(self):
        self.assertEqual(C.fallback_decision("public", False, True)[0], "hold")
        self.assertEqual(C.fallback_decision("restricted", False, True)[0], "hold")
        self.assertEqual(C.fallback_decision("none", False, False)[0], "hold")
        self.assertEqual(C.fallback_decision("none", False, True)[0],
                         "rename-fallback")
        self.assertEqual(C.fallback_decision("public", True, False)[0], "embed")


    def test_private_entitlement_restricted_and_field_sanitize(self):
        self.assertEqual(
            C.classify_entitlements(
                {"com.apple.private.foo": True}, False), "restricted")
        self.assertEqual(
            C.classify_entitlements(
                {"com.apple.security.temporary-exception.files.home-relative-path.read-only": ["/"]},
                False), "restricted")
        self.assertEqual(C.registry_field("not set", 64), "-")
        self.assertEqual(C.registry_field("TEAM123", 64), "TEAM123")
        self.assertEqual(C.registry_commit("abc123"), "-")

    def test_reseal_nested_bundle_requirement_only(self):
        cr = plistlib.dumps({"files2": {
            "PlugIns/X.appex": {"requirement": 'cdhash H"' + "0" * 40 + '"'},
            "Helpers/helper": {"hash": b"\x00" * 20,
                               "requirement": 'cdhash H"' + "0" * 40 + '"'}}})
        out = C.reseal_coderesources(cr, {
            "PlugIns/X.appex": (None, "a" * 40, "b" * 40),
            "Helpers/helper": (b"new", "c" * 40, "d" * 40)})
        got = plistlib.loads(out)["files2"]
        self.assertIn("a" * 40, got["PlugIns/X.appex"]["requirement"])
        self.assertIn("b" * 40, got["PlugIns/X.appex"]["requirement"])
        self.assertEqual(got["Helpers/helper"]["hash"],
                         hashlib.sha1(b"new").digest())

    def test_clang_shim_translation(self):
        shim = load_module("hao_clang_shim",
                           os.path.join(ARM64_DIR, "toolchain/clang"))
        args = shim.translate(
            ["-arch", "x86_64", "-mmacosx-version-min=14.0",
             "build/front/stub.o", "-Lbuild", "-lhao", "-lhao_identity",
             "-lSystem", "dep0.tbd", "-Wl,-weak_library,dep1.tbd",
             "-Wl,-no_adhoc_codesign", "-Wl,-rpath,/usr/lib/hao",
             "-Wl,-headerpad,0x1000", "-Wl,-pagezero_size,0x100000000",
             "-Wl,-sectcreate,__TEXT,__info_plist,/tmp/sect0",
             "-Wl,-segprot,__DATA,rw-", "-o", "out"], "/tc")
        self.assertEqual(args[:4],
                         ["-platform_version", "macos", "14.0", "14.0"])
        self.assertIn("/tc/sdk/libSystem.tbd", args)
        self.assertIn("-weak_library", args)
        i = args.index("-sectcreate")
        self.assertEqual(args[i:i + 4],
                         ["-sectcreate", "__TEXT", "__info_plist", "/tmp/sect0"])
        with self.assertRaises(ValueError):
            shim.translate(["-arch", "arm64"], "/tc")

    def test_bind_special_slots(self):
        # Synthetic thin Mach-O with LC_CODE_SIGNATURE + one
        # CodeDirectory (SHA-256, 5 special slots).
        nspecial, hash_size = 5, 32
        hash_off = 44 + nspecial * hash_size
        cd_len = hash_off + hash_size
        cd = struct.pack(">9I", 0xFADE0C02, cd_len, 0x20400, 0,
                         hash_off, 44, nspecial, 1, 0)
        cd += bytes([hash_size, 2, 0, 12]) + b"\x00" * (cd_len - len(cd))
        superblob = struct.pack(">III", 0xFADE0CC0, 12 + 8 + cd_len, 1)
        superblob += struct.pack(">II", 0, 20) + cd
        hdr = b"\xcf\xfa\xed\xfe" + struct.pack(
            "<IIIIIII", 0x01000007, 0, 2, 1, 16, 0, 0)
        sig_off = len(hdr) + 16
        thin = hdr + struct.pack("<IIII", 0x1D, 16, sig_off,
                                 len(superblob)) + superblob
        out = C.bind_special_slots(thin, {1: b"info", 3: b"seal"})
        cd_at = sig_off + 20
        slot1 = out[cd_at + hash_off - hash_size:
                    cd_at + hash_off]
        slot3 = out[cd_at + hash_off - 3 * hash_size:
                    cd_at + hash_off - 2 * hash_size]
        self.assertEqual(slot1, hashlib.sha256(b"info").digest())
        self.assertEqual(slot3, hashlib.sha256(b"seal").digest())
        self.assertEqual(len(out), len(thin))
        with self.assertRaises(ValueError):
            C.bind_special_slots(thin, {9: b"x"})
        # Unsigned thin passes through (codesign verify refuses it).
        self.assertEqual(C.bind_special_slots(arm_exe("x"), {1: b"i"}),
                         arm_exe("x"))


if __name__ == "__main__":
    unittest.main(verbosity=2)
