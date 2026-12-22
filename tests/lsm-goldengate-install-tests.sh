#!/bin/sh
# goldengate-install.sh + goldengate-boot-install.py + kit check: OCR language
# fallback (no eng traineddata), tolerant RESULT/FIXUP_DONE classify,
# opencore.qcow2 extraction from target ESP, vms.toml registration,
# work disk placement. Uses fake qemu/qemu-img/tesseract where needed.
set -eu
INSTALL_SH=${1:?usage: lsm-goldengate-install-tests.sh <goldengate-install.sh> <goldengate-boot-install.py>}
DRIVER=${2:?usage: lsm-goldengate-install-tests.sh <goldengate-install.sh> <goldengate-boot-install.py>}
KIT_CHECK=${3:-$(dirname "$DRIVER")/goldengate-kit-check.py}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }

command -v python3 >/dev/null || { echo "SKIP: python3 missing"; exit 0; }

# --- driver unit checks: classify + OCR language selection ---
python3 - "$DRIVER" <<'PY' || fail "driver unit checks"
import importlib.util, sys
spec = importlib.util.spec_from_file_location("gg", sys.argv[1])
gg = importlib.util.module_from_spec(spec); spec.loader.exec_module(gg)
stall = gg.StallDetector(30)
assert not stall.observe("screen", (1,), 0)
assert not stall.observe("screen", (1,), 29)
assert stall.observe("screen", (1,), 30)
assert not stall.observe("screen", (2,), 31)
assert not stall.observe("changed", (2,), 60)
assert not stall.observe("changed", None, 100)
assert not stall.observe("changed", (2,), 200)
assert not gg.StallDetector(0).observe("screen", (1,), 999)
assert gg.assembly_activity("kit verification: bytes_read=123") == "Verifying Golden Gate kit"
assert gg.assembly_activity("kit verification: bytes_read=123\nmaterializing local hao-kit") == "Preparing local hao-kit"
assert gg.assembly_activity("copying hao-kit a\n== assemble: golden-assemble.sh") == "Assembling Golden Gate"
assert gg.assembly_activity("") == "Assembling Golden Gate"
assert gg.assembly_block_counters({}) is None
rows = [{"device": n, "stats": dict.fromkeys(
    ("rd_bytes", "wr_bytes", "rd_operations", "wr_operations"), 1)}
    for n in ("inst", "tgt", "wrk")]
assert gg.assembly_block_counters({"return": rows}) == ((1, 1, 1, 1),) * 3
assert gg.assembly_block_counters({"return": rows[:2]}) is None
import tempfile
from pathlib import Path
with tempfile.TemporaryDirectory() as tmp:
    p = Path(tmp)
    for i in (0, 12, 35):
        for suffix in (".ppm", ".ocr.png", ".txt"):
            (p / f"screen-j{i:02d}{suffix}").touch()
    gg.prune_assembly_screen(p, 36)
    assert (p / "screen-j00.ppm").exists()
    assert not (p / "screen-j12.ppm").exists()
    assert (p / "screen-j35.ppm").exists()
assert gg.classify_screen("RESULT rc=0\nFIXUP_DONE") == "success"
assert gg.classify_screen("RESULT rc = 0\nFIXUP DONE") == "success"
assert gg.classify_screen("result rc=0 assembly finished") is None
assert gg.classify_screen("RESULT rc=1") is None
assert gg.classify_screen("RESULT rc=9\nSTEP golden-system") is None
assert gg.classify_screen("LSM_INSTALL_FAILED:9") == "failure"
assert gg.classify_screen("LSM_INSTALL_OK") == "success"
assert gg.classify_screen("p(){ grep 'LSM_INSTALL_FAILED' log; }") is None
assert gg.classify_screen("kit is missing post-assembly fixup file: /Volumes/GGKIT/scripts/install-guest-toolchain.sh") == "failure"
assert gg.classify_screen("Stopping before any write to /dev/disk2.") == "failure"
assert gg.classify_screen("kit has no arm64-toolchain/toolchain.json") == "failure"
# Real afr OCR of the Recovery screen (2026-12-12 assembly):
assert gg.classify_screen("RESULT RC@\nFIXUP. DONE") == "success"
assert gg.classify_screen("RESULT RCZ@\nFIXUP. DONE") == "success"
assert gg.classify_screen("RESULT RC@9\nFIXUP. DONE") == "success"
# The typed grep command alone must not read as success:
assert gg.classify_screen(
    "grep -E 'RESULT|FIXUP_DONE' /Volumes/GGWORK/install.log") is None
# Mid-assembly false fire (2026-12-12): early sub-step RESULT rc=0
# in the log plus FIXUP_DONE only in the typed command echo.
assert gg.classify_screen(
    "[-bash-3.2# grep -E 'RESULT|FIXUP DONE' "
    "/Volumes/GGWORK/install.log; tail -5 /Volumes/GGWORK/install.log\n"
    "RESULT rc@\nSTEP tahoe-extensions") is None
assert gg.classify_screen("still assembling") is None
assert gg.classify_screen("") is None
assert gg.classify_account("ACCOUNT_RC:0") == "success"
assert gg.classify_account("ACCOUNT RC@0") == "success"
assert gg.classify_account("ACCOUNT_RC:1") == "failure"
assert gg.classify_account("ACCOUNT_RC:9\nFIXUP_DONE\nLSM_INSTALL_OK") == "success"
assert gg.classify_account("LSM_ACCOUNT_OK") == "success"
assert gg.classify_account("LSM_ACCOUNT_FAILED") == "failure"
assert gg.classify_account("echo ACCOUNT_RC:$? >> log; tail -5 account.log") is None
assert gg.classify_account("grep ACCOUNT_RC /Volumes/GGWORK/install.log") is None
assert gg.classify_account("ACCOUNT RC:@\nlsm-setup: done") == "success"
assert gg.classify_account("ACCOUNT. RC:@\nlsm-setup: done") == "success"
assert gg.classify_account("ACCOUNT_RC:2\nACCOUNT_RC:0") == "success"
assert gg.classify_account("ACCOUNT_RC:0\nACCOUNT_RC:2") == "failure"
assert gg.recovery_screen("Restore from Time Machine\nDisk Utility") == "utilities"
assert gg.recovery_screen("macOS Tahoe を再インストール\nディスクユーティリティ") == "utilities"
assert gg.recovery_screen("macOS Tahoe を 再 イ ンス トー ル\nディ スク ユー ティ リティ") == "utilities"
assert gg.recovery_screen("Choose a language\nEnglish") == "language"
assert gg.recovery_screen("主に日本語") == "language"
# Japanese utilities screen OCR'd with Latin-only data (afr): only the
# Latin fragments survive (measured 2026-12-22).
assert gg.recovery_screen("Time Machine #5#5\nmacos Tahoe") == "utilities"
assert gg.recovery_screen("Utilities") is None  # menu bar alone is ambiguous
assert gg.assembly_launch_status("Started erase on disk0\nFormatting disk0s2") is None
assert gg.assembly_launch_status("install started pid 123") == "started"
assert gg.assembly_launch_status("Error: -69877: Couldn't open device") == "failure"
assert gg.assembly_launch_status("diskutil: interrupted") == "failure"
assert gg.assembly_launch_status("disk selection failed") == "failure"
# afr-only tesseract (Arch default here) must not pick eng
import subprocess
orig = gg.subprocess.run
gg.subprocess.run = lambda *a, **k: subprocess.CompletedProcess(
    a, 0, stdout='List of available languages in "/usr/share/tessdata/" (2):\nafr\nosd\n')
gg._OCR_LANG = None
assert gg.ocr_language("tesseract") == "afr", gg._OCR_LANG
gg.subprocess.run = orig
# GPT round-trip
import io
buf = io.BytesIO(); buf.truncate(300000 * 512)
gg._write_gpt(buf, 300000, 2048, 2048 + 260063 - 1)
parts = gg._gpt_partitions(buf.getvalue()[:34 * 512])
assert parts == [(gg.ESP_GUID, 2048, 2048 + 260063 - 1)], parts
# QEMU args: installer image read-only via snapshot, work disk
# locking off for NTFS secondary mounts.
class A: pass
a = A(); a.vm = "X"; a.root = "/r"; a.disk = "/r/vms/X/disk.qcow2"
a.work = "/mnt/ntfs-sda1/lsm-gg-work/X/work.qcow2"
a.installer = "/r/goldengate/installer-fresh.img"; a.check = False
a.account_payload = "/r/cache/tmp/lsm-payload"
import tempfile, pathlib
with tempfile.TemporaryDirectory() as td:
    a.disk = str(pathlib.Path(td) / "disk.qcow2")
    drv = gg.Driver.__new__(gg.Driver)
    drv.args = a; drv.root = pathlib.Path("/r")
    drv.disk = pathlib.Path(a.disk); drv.work = pathlib.Path(a.work)
    drv.installer = pathlib.Path(a.installer)
    drv.vm_dir = drv.disk.parent; drv.state = drv.vm_dir
    drv.mon_sock = drv.vm_dir / "monitor.sock"
    drv.qmp_sock = drv.vm_dir / "qmp.sock"
    drv.qemu = pathlib.Path("/r/qemu")
    drv.account_payload = pathlib.Path(a.account_payload)
    joined = " ".join(drv.qemu_args("/r/CODE.fd", "/r/VARS.fd"))
    assert "snapshot=on" in joined or "installer-overlay" in joined, joined
    assert "cache=writeback" in joined, joined
    # Input lock by default: no tablet/mouse device reaches the
    # guest; automation is QMP keyboard only.
    assert "usb-tablet" not in joined, joined
    assert "usb-kbd,id=lsm-auto-kbd" in joined, joined
    assert "driver=vvfat" in joined and "label=LSMPAYLOAD" in joined, joined
    assert "read-only=on" in joined, joined
    assert "file.locking=off" in joined, joined
    import os
    previous_storage = os.environ.get("LSM_GG_RECOVERY_STORAGE")
    try:
        os.environ["LSM_GG_RECOVERY_STORAGE"] = "ahci"
        ahci = " ".join(drv.qemu_args("/r/CODE.fd", "/r/VARS.fd"))
        assert "q35,accel=kvm,sata=on" in ahci
        assert "ide-hd,drive=inst,bus=ide.0" in ahci
        assert "ide-hd,drive=wrk,bus=ide.1" in ahci
        assert "nvme,drive=tgt,serial=GGTARGET" in ahci
        os.environ["LSM_GG_RECOVERY_STORAGE"] = "invalid"
        try:
            drv.qemu_args("/r/CODE.fd", "/r/VARS.fd")
        except RuntimeError:
            pass
        else:
            raise AssertionError("invalid storage must be rejected")
    finally:
        if previous_storage is None:
            os.environ.pop("LSM_GG_RECOVERY_STORAGE", None)
        else:
            os.environ["LSM_GG_RECOVERY_STORAGE"] = previous_storage
    # Assembly window on the desktop when a session is reachable,
    # headless otherwise; LSM_GG_DISPLAY overrides.
    import os
    saved = {k: os.environ.pop(k, None)
             for k in ("DISPLAY", "WAYLAND_DISPLAY", "LSM_GG_DISPLAY")}
    try:
        assert "-display none" in " ".join(
            drv.qemu_args("/r/CODE.fd", "/r/VARS.fd"))
        os.environ["WAYLAND_DISPLAY"] = "wayland-1"
        locked_args = " ".join(drv.qemu_args("/r/CODE.fd", "/r/VARS.fd"))
        assert "-display gtk,grab-on-hover=off" in locked_args, locked_args
        assert "window-close=off" in locked_args, locked_args
        os.environ["LSM_GG_PHYSICAL_INPUT"] = "1"
        phys = " ".join(drv.qemu_args("/r/CODE.fd", "/r/VARS.fd"))
        assert "usb-tablet" in phys and "-display gtk " in phys + " ", phys
        del os.environ["LSM_GG_PHYSICAL_INPUT"]
        os.environ["LSM_GG_DISPLAY"] = "none"
        assert "-display none" in " ".join(
            drv.qemu_args("/r/CODE.fd", "/r/VARS.fd"))
    finally:
        for k, v in saved.items():
            if v is not None:
                os.environ[k] = v
            else:
                os.environ.pop(k, None)
# amfi_force_policy must be stripped from the installed ESP config:
# it breaks dyld @executable_path (Chrome renderer libaperitif).
import plistlib, shutil
if shutil.which("mkfs.vfat") and shutil.which("mcopy"):
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        esp = td / "esp.raw"
        with open(esp, "wb") as f: f.truncate(64 * 1024 * 1024)
        subprocess.run(["mkfs.vfat", "-F", "32", "-n", "ESP", str(esp)],
                       check=True, capture_output=True)
        cfg = {"NVRAM": {"Add": {"7C436110-AB2A-4BBB-A880-FE41995C9F82": {
            "boot-args": "keepsyms=1 amfi_get_out_of_my_way=1 "
                         "amfi_force_policy=8 auxKCAtBoot=false"}}}}
        (td / "EFI" / "OC").mkdir(parents=True)
        with open(td / "EFI" / "OC" / "config.plist", "wb") as fh:
            plistlib.dump(cfg, fh)
        subprocess.run(["mmd", "-i", str(esp), "::/EFI", "::/EFI/OC"],
                       check=True, capture_output=True)
        subprocess.run(["mcopy", "-i", str(esp),
                        str(td / "EFI" / "OC" / "config.plist"),
                        "::/EFI/OC/config.plist"],
                       check=True, capture_output=True)
        assert gg.strip_amfi_force_policy(esp, td) is True
        out = td / "out.plist"
        subprocess.run(["mcopy", "-n", "-i", str(esp),
                        "::/EFI/OC/config.plist", str(out)],
                       check=True, capture_output=True)
        got = plistlib.load(open(out, "rb"))["NVRAM"]["Add"][
            "7C436110-AB2A-4BBB-A880-FE41995C9F82"]["boot-args"]
        assert "amfi_force_policy" not in got, got
        assert "amfi_get_out_of_my_way=1" in got, got
        assert gg.strip_amfi_force_policy(esp, td) is False
print("driver unit checks OK")
PY

# --- install.sh end-to-end with fakes ---
ROOT="$TMP/root"; BIN="$TMP/bin"; SHARE="$TMP/share"
mkdir -p "$ROOT/runtime/reims-ctl/qemu/current/bin" \
         "$ROOT/runtime/reims-ctl/vms/Existing" "$ROOT/goldengate" \
         "$BIN" "$SHARE" "$TMP/config/reims-ctl" "$TMP/workarea"
cp "$INSTALL_SH" "$SHARE/goldengate-install.sh"
cp "$DRIVER" "$SHARE/goldengate-boot-install.py"
cp "$KIT_CHECK" "$SHARE/goldengate-kit-check.py"
: > "$ROOT/goldengate/installer.img"
# Stale kit (no manifest) must refuse before creating a VM when the
# bundled driver would run; BOOT_CMD override owns its own kit.
if PATH="$BIN:$PATH" XDG_CONFIG_HOME="$TMP/config" \
   sh "$SHARE/goldengate-install.sh" --check --root "$ROOT" \
   > "$TMP/stale.log" 2>&1; then
  fail "stale kit accepted by --check"
fi
grep -qi 'stale' "$TMP/stale.log" || fail "stale kit reason missing"
python3 "$SHARE/goldengate-kit-check.py" --installer \
  "$ROOT/goldengate/installer.img" --write-manifest \
  --hao-runtime-commit d25585f7d4ad1215953fc0ee2fe9876c339e5944 \
  >/dev/null || fail "kit manifest write"
LSM_GG_HAO_CHECK=0 python3 "$SHARE/goldengate-kit-check.py" \
  --installer "$ROOT/goldengate/installer.img" >/dev/null \
  || fail "fresh kit rejected"
printf 'name = "Existing"\n[network]\nssh_port = 2222\n' \
  > "$ROOT/runtime/reims-ctl/vms/Existing/vm.toml"
printf '[[vm]]\nname = "Existing"\ndir = "%s"\n' \
  "$ROOT/runtime/reims-ctl/vms/Existing" > "$TMP/config/reims-ctl/vms.toml"
# fake qemu binary (only existence is checked)
printf '#!/bin/sh\nexit 0\n' > "$ROOT/runtime/reims-ctl/qemu/current/bin/qemu-system-x86_64"
chmod +x "$ROOT/runtime/reims-ctl/qemu/current/bin/qemu-system-x86_64"
# fake qemu-img: create/check/convert/dd over plain files; dd writes a
# minimal GPT+ESP head for finalize (count=34) and ESP bytes otherwise.
cat > "$BIN/qemu-img" <<'EOF'
#!/bin/sh
cmd=$1; shift
case "$cmd" in
  create) for a in "$@"; do prev=$last; last=$a; done; : > "$prev" ;;
  check) [ -f "$1" ] ;;
  convert) cp "$5" "$6" ;;
  dd)
    for a in "$@"; do case "$a" in of=*) out=${a#of=};; count=*) n=${a#count=};; esac; done
    python3 - "$out" "$n" <<'PY'
import sys
out, n = sys.argv[1], int(sys.argv[2])
data = bytearray(n * 512)
if n == 34:  # GPT head with one ESP partition at 2048..262110
    import struct, uuid, zlib
    data[510:512] = b"\x55\xaa"
    h = bytearray(512); h[0:8] = b"EFI PART"
    struct.pack_into("<IIII", h, 8, 0x10000, 92, 0, 0)
    struct.pack_into("<QQQQ", h, 24, 1, 262143, 34, 262110)
    h[56:72] = uuid.uuid4().bytes_le
    struct.pack_into("<QII", h, 72, 2, 128, 128)
    e = bytearray(128)
    e[0:16] = uuid.UUID("c12a7328-f81f-11d2-ba4b-00a0c93ec93b").bytes_le
    e[16:32] = uuid.uuid4().bytes_le
    struct.pack_into("<QQQ", e, 32, 2048, 262110, 0)
    struct.pack_into("<I", h, 88, zlib.crc32(bytes(e) + bytes(127 * 128)))
    struct.pack_into("<I", h, 16, zlib.crc32(bytes(h[:92])))
    data[512:1024] = h; data[1024:1152] = e
open(out, "wb").write(data)
PY
    ;;
esac
EOF
printf '#!/bin/sh\nexit 0\n' > "$BIN/tesseract"
chmod +x "$BIN/qemu-img" "$BIN/tesseract"

# VM folder on a secondary mount (capacity placement): the script
# must link it back into the root vms folder for lsmd/Manager.
DISK="$TMP/secondary/lsm-vms/GoldenGate-9/disk.qcow2"
PATH="$BIN:$PATH" XDG_CONFIG_HOME="$TMP/config" \
LSM_GG_WORK_DIR="$TMP/workarea" LSM_GG_BOOT_CMD='true' \
  sh "$SHARE/goldengate-install.sh" --vm GoldenGate-9 --root "$ROOT" \
     --disk "$DISK" > "$TMP/install.log" 2>&1 \
  || { cat "$TMP/install.log"; fail "install.sh run"; }
VM_DIR=$(dirname "$DISK")
[ -f "$VM_DIR/opencore.qcow2" ] || fail "opencore.qcow2 not extracted"
grep -q 'ssh_port = 2223' "$VM_DIR/vm.toml" || fail "ssh_port not deconflicted"
grep -q 'disk = "disk.qcow2"' "$VM_DIR/vm.toml" || fail "disk not relative"
grep -q 'name = "GoldenGate-9"' "$TMP/config/reims-ctl/vms.toml" \
  || fail "vms.toml registration missing"
# lsmd runs reims-ctl with XDG_CONFIG_HOME=$ROOT/xdg-config; the VM
# must be registered there too or Manager never lists it.
grep -q 'name = "GoldenGate-9"' "$ROOT/xdg-config/reims-ctl/vms.toml" \
  || fail "root xdg-config vms.toml registration missing"
[ ! -e "$TMP/workarea/GoldenGate-9/work.qcow2" ] \
  || fail "work.qcow2 not cleaned after success"
grep -q "work disk: $TMP/workarea/GoldenGate-9/work.qcow2" "$TMP/install.log" \
  || fail "work disk not placed in LSM_GG_WORK_DIR"
[ -L "$ROOT/runtime/reims-ctl/vms/GoldenGate-9" ] \
  || fail "secondary VM folder not linked into root vms folder"
[ -f "$ROOT/runtime/reims-ctl/vms/GoldenGate-9/vm.toml" ] \
  || fail "linked VM folder has no vm.toml"
grep -q '^guest_performance=off$' "$VM_DIR/lsm-settings.conf" \
  || fail "new GoldenGate guest_performance default is not off"
grep -q 'LSM_PROGRESS2 stage=' "$TMP/install.log" \
  || fail "progress v2 lines missing"
grep -q 'LSM_PROGRESS [0-9]' "$TMP/install.log" \
  && fail "legacy guessed-percent progress still emitted"

# account payload: validated and handed to the boot command by path
# (template placeholder + env), never by value.
PAYLOAD="$TMP/payload"; mkdir -p "$PAYLOAD"
for f in settings password kcpassword authorized_keys lsm-offline-setup.sh; do
  : > "$PAYLOAD/$f"
done
DISK2="$TMP/secondary/lsm-vms/GoldenGate-10/disk.qcow2"
# lsmd/Manager may pre-create the settings file, even carrying
# another VM's guest_performance=performance; a fresh GoldenGate
# must still default to full glass (off), or the guest agent
# overwrites offline-setup with reduceTransparency=1 (2026-12-22).
mkdir -p "$(dirname "$DISK2")"
printf 'guest_performance=performance\ndisplay_mode=desktop\n' > "$(dirname "$DISK2")/lsm-settings.conf"
PATH="$BIN:$PATH" XDG_CONFIG_HOME="$TMP/config" \
LSM_GG_WORK_DIR="$TMP/workarea" \
BOOT_LOG="$TMP/boot-cmd.log" LSM_GG_BOOT_CMD='echo "payload=$LSM_GG_ACCOUNT_PAYLOAD {account_payload}" > "$BOOT_LOG"' \
  sh "$SHARE/goldengate-install.sh" --vm GoldenGate-10 --root "$ROOT" \
     --disk "$DISK2" --account-payload "$PAYLOAD" > "$TMP/install2.log" 2>&1 \
  || { cat "$TMP/install2.log"; fail "install.sh account payload run"; }
grep -q "payload=$PAYLOAD $PAYLOAD" "$TMP/boot-cmd.log" \
  || fail "account payload not passed to boot command"
grep -q '^guest_performance=off$' "$(dirname "$DISK2")/lsm-settings.conf" \
  || fail "pre-created settings did not gain guest_performance=off"
grep -q '^guest_performance=performance$' "$(dirname "$DISK2")/lsm-settings.conf" \
  && fail "inherited guest_performance=performance survived fresh install"
grep -q '^display_mode=desktop$' "$(dirname "$DISK2")/lsm-settings.conf" \
  || fail "pre-created display_mode lost by guest_performance normalization"
# incomplete payload refuses before creating a VM
rm "$PAYLOAD/password"
if PATH="$BIN:$PATH" XDG_CONFIG_HOME="$TMP/config" \
   LSM_GG_WORK_DIR="$TMP/workarea" LSM_GG_BOOT_CMD='true' \
   sh "$SHARE/goldengate-install.sh" --vm GoldenGate-11 --root "$ROOT" \
      --disk "$TMP/secondary/lsm-vms/GoldenGate-11/disk.qcow2" \
      --account-payload "$PAYLOAD" > "$TMP/install3.log" 2>&1; then
  fail "incomplete account payload accepted"
fi
[ ! -e "$TMP/secondary/lsm-vms/GoldenGate-11/disk.qcow2" ] \
  || fail "VM created despite incomplete account payload"

# idempotent registration on re-check
PATH="$BIN:$PATH" XDG_CONFIG_HOME="$TMP/config" \
  sh "$SHARE/goldengate-install.sh" --check --root "$ROOT" >/dev/null \
  || fail "--check"
echo "goldengate install tests OK"
