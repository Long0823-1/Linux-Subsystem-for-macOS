#!/usr/bin/env python3
"""Bundled Golden Gate assembly boot driver for LSM.

Boots the packed Golden Gate installer image (Tahoe Recovery + GGKIT)
in the LSM runtime QEMU with the new target/work disks, drives Tahoe
Recovery to a Terminal, runs /Volumes/GGKIT/gg-run.sh, then monitors
/Volumes/GGWORK/install.log on screen (screendump + optional OCR)
until recovery-install.sh reports RESULT rc=0 and FIXUP_DONE.

This is the driver goldengate-install.sh runs by default; no
LSM_GG_BOOT_CMD / external boot-install.sh is required. Progress is
reported as "LSM_PROGRESS <percent> <stage> <detail>" lines.

Exit codes: 0 assembled, 3 inputs missing, 4 assembly failed/timeout.
Existing VMs are never touched: only the --disk/--work files given by
goldengate-install.sh are attached writable.
"""
import argparse
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path


def progress(pct, stage, detail):
    print(f"LSM_PROGRESS {pct} {stage} {detail}", flush=True)


def log(*args):
    print("[gg-boot]", *args, flush=True)


def classify_screen(text):
    """Return 'success', 'failure', or None from OCR'd install.log tail.

    OCR of a 1280x800 Recovery screen mangles underscores/spacing, so
    match tolerantly (FIXUP_DONE / FIXUP DONE, RESULT rc = 0)."""
    if not text:
        return None
    t = text.upper()
    # Real OCR (afr, 1280x800, 2x) reads "RESULT rc=0" as
    # "RESULT RC@" / "RESULT RCZ@" and "FIXUP_DONE" as "FIXUP. DONE".
    # The typed grep command line itself contains RESULT/FIXUP_DONE,
    # so success still requires a RESULT RC line: rc followed by
    # =0/@ with no nonzero digit. A nonzero digit means failure.
    ok = failure = False
    for m in re.finditer(r"RESULT\s+RC([^\n]*)", t):
        rest = m.group(1).strip()
        if re.search(r"[1-9]", rest):
            failure = True
        elif rest.startswith(("=", "@", "0", "Z@")):
            ok = True
    # FIXUP_DONE must be a standalone grep-output line. The typed
    # grep command line also contains FIXUP_DONE (OCR: "FIXUP DONE"),
    # and install.log gains RESULT rc=0 lines from early sub-steps,
    # so matching FIXUP anywhere false-fires mid-assembly.
    done = any(re.fullmatch(r"FIXUP[^A-Z0-9]*DONE", ln.strip())
               for ln in t.splitlines()) or re.search(
        r"ASSEMBLY\s+FINISHED", t)
    if ok and done:
        return "success"
    if failure:
        return "failure"
    return None


def classify_account(text):
    """Return 'success', 'failure', or None from OCR of ACCOUNT_RC.

    The typed grep command contains ACCOUNT_RC with no value, so a
    value (0 or nonzero, OCR-mangled ':'/'=' as '@') is required."""
    if not text:
        return None
    # install.log accumulates across resume attempts: the LAST
    # ACCOUNT_RC is the current attempt's verdict. The value must be
    # on the same line: OCR renders "ACCOUNT_RC:0" as "ACCOUNT RC:@"
    # and a following "lsm-setup" line would otherwise supply a
    # bogus digit across the newline (verified 2026-12-12).
    upper = text.upper()
    matches = list(re.finditer(r"ACCOUNT[ _.]+RC[ \t]*[:=@]?[ \t]*([0-9]+)",
                               upper))
    if matches:
        return "success" if matches[-1].group(1) == "0" else "failure"
    if re.search(r"ACCOUNT[ _.]+RC[ \t]*[:=@][ \t]*@?[ \t]*(\n|$)", upper):
        return "success"
    if re.search(r"ACCOUNT[ _.]+RC[ \t]*[:=@][ \t]*[^0-9\n]*[1-9]", upper):
        return "failure"
    return None


_OCR_LANG = None


def ocr_language(exe):
    """Pick a tesseract language that is actually installed.

    Arch installs may ship only afr/osd (no eng); calling tesseract
    with its eng default then fails and OCR is always empty, so the
    assembly success markers are never seen. Prefer eng, else the
    first installed non-osd language (afr reads Latin text fine)."""
    global _OCR_LANG
    if _OCR_LANG is not None:
        return _OCR_LANG
    _OCR_LANG = os.environ.get("LSM_GG_OCR_LANG", "")
    if not _OCR_LANG:
        try:
            out = subprocess.run([exe, "--list-langs"], capture_output=True,
                                 text=True, timeout=30).stdout
            langs = [ln.strip() for ln in out.splitlines()[1:] if ln.strip()]
        except (OSError, subprocess.TimeoutExpired):
            langs = []
        if "eng" in langs:
            _OCR_LANG = "eng"
        else:
            _OCR_LANG = next((l for l in langs if l != "osd"), "")
    return _OCR_LANG


KEYMAP = {
    " ": "spc", "\n": "ret", "-": "minus", ".": "dot", "/": "slash",
    "_": "shift-minus", ":": "shift-semicolon", "=": "equal",
    "$": "shift-4", ">": "shift-dot", "<": "shift-comma",
    "|": "shift-backslash", "'": "apostrophe", '"': "shift-apostrophe",
    "&": "shift-7", ";": "semicolon", "(": "shift-9", ")": "shift-0",
    "*": "shift-8", "?": "shift-slash", "!": "shift-1", "@": "shift-2",
    "#": "shift-3", "%": "shift-5", "^": "shift-6", "+": "shift-equal",
    "~": "shift-grave_accent", "`": "grave_accent",
    "[": "bracket_left", "]": "bracket_right",
    "{": "shift-bracket_left", "}": "shift-bracket_right",
    "\\": "backslash", ",": "comma",
}


def key_name(ch):
    if ch.isupper():
        return "shift-" + ch.lower()
    return KEYMAP.get(ch, ch)


def firmware_candidates(root, vm_dir):
    roots = [vm_dir, root / "goldengate", root / "runtime" / "templates"]
    vms = root / "runtime" / "reims-ctl" / "vms"
    if vms.is_dir():
        roots += sorted(p for p in vms.iterdir() if p.is_dir())
    return roots


def find_firmware(root, vm_dir):
    code = vars_ = None
    for base in firmware_candidates(root, vm_dir):
        if code is None and (base / "OVMF_CODE.fd").is_file():
            code = base / "OVMF_CODE.fd"
        if vars_ is None and (base / "OVMF_VARS.fd").is_file():
            vars_ = base / "OVMF_VARS.fd"
    return code, vars_


class Driver:
    def __init__(self, args):
        self.args = args
        self.root = Path(args.root)
        self.disk = Path(args.disk)
        self.work = Path(args.work)
        self.installer = Path(args.installer)
        self.account_payload = (Path(args.account_payload)
                                if getattr(args, "account_payload", "")
                                else None)
        self.vm_dir = self.disk.parent
        self.state = self.vm_dir / "install-state"
        self.state.mkdir(parents=True, exist_ok=True)
        self.mon_sock = self.state / "monitor.sock"
        self.qmp_sock = self.state / "qmp.sock"
        self.proc = None
        self.qemu = self.root / "runtime/reims-ctl/qemu/current/bin/qemu-system-x86_64"

    def check_inputs(self):
        missing = []
        if not self.installer.is_file():
            missing.append(f"installer image {self.installer}")
        if not self.disk.is_file():
            missing.append(f"target disk {self.disk}")
        if not self.work.is_file():
            missing.append(f"work disk {self.work}")
        if self.account_payload is not None:
            for name in ("settings", "password", "kcpassword",
                         "authorized_keys", "lsm-offline-setup.sh"):
                if not (self.account_payload / name).is_file():
                    missing.append(
                        f"account payload file {name} in "
                        f"{self.account_payload}")
        if not os.access(self.qemu, os.X_OK):
            missing.append(f"LSM runtime QEMU {self.qemu}")
        code, vars_ = find_firmware(self.root, self.vm_dir)
        if code is None or vars_ is None:
            missing.append("OVMF_CODE.fd/OVMF_VARS.fd (place in "
                           f"{self.root}/goldengate/ or install a Tahoe VM first)")
        return missing

    def prepare_firmware(self):
        code_src, vars_src = find_firmware(self.root, self.vm_dir)
        code = self.vm_dir / "OVMF_CODE.fd"
        vars_ = self.vm_dir / "OVMF_VARS.fd"
        if not code.exists():
            shutil.copyfile(code_src, code)
        if not vars_.exists():
            # Fresh NVRAM copy; never share another VM's vars file.
            shutil.copyfile(vars_src, vars_)
        return code, vars_

    def qemu_args(self, code, vars_):
        # Show the assembly on the user's desktop when a graphical
        # session is reachable (lsmd recovers DISPLAY/WAYLAND_DISPLAY
        # into its environment); LSM_GG_DISPLAY=none forces headless.
        display = os.environ.get("LSM_GG_DISPLAY") or (
            "gtk" if (os.environ.get("DISPLAY")
                      or os.environ.get("WAYLAND_DISPLAY")) else "none")
        return [
            str(self.qemu), "-name", f"{self.args.vm} (Golden Gate assembly)",
            "-machine", "q35,accel=kvm,sata=off",
            "-cpu", "Skylake-Client-noTSX-IBRS,+ssse3,+sse4.2,+popcnt,"
                    "+avx,+aes,+xsave,+xsaveopt",
            "-m", os.environ.get("LSM_GG_MEMORY_MIB", "16384"),
            "-smp", os.environ.get("LSM_GG_CPUS", "8"),
            "-drive", f"if=pflash,format=raw,readonly=on,file={code}",
            "-drive", f"if=pflash,format=raw,file={vars_}",
            # snapshot=on: the packed installer image is a shared,
            # reusable input; Recovery must never write into it.
            "-drive", f"file={self.installer},format=raw,snapshot=on,"
                      "if=none,id=inst",
            "-device", "nvme,drive=inst,serial=GGINST,bootindex=1",
            # Target on an NTFS secondary mount needs locking off
            # for the same fuseblk reason as the work disk below.
            "-drive", f"file={self.disk},format=qcow2,if=none,id=tgt"
                      + (",file.locking=off"
                         if "/mnt/ntfs-" in str(self.disk) else ""),
            "-device", "nvme,drive=tgt,serial=GGTARGET",
            # file.locking=off: the work disk usually lives on an
            # NTFS (fuseblk) secondary mount where qcow2 fcntl
            # locking fails; it is exclusively this driver's disk.
            "-drive", f"file={self.work},format=qcow2,if=none,id=wrk,"
                      "file.locking=off",
            "-device", "nvme,drive=wrk,serial=GGWORKDISK",
            "-device", "isa-applesmc,osk=ourhardworkbythesewordsguarded"
                       "pleasedontsteal(c)AppleComputerInc",
            "-device", "VGA", "-display", display,
            "-device", "qemu-xhci,id=xhci", "-device", "usb-kbd",
            "-device", "usb-tablet",
            "-netdev", "user,id=net0", "-device", "virtio-net-pci,netdev=net0",
            # Account payload as a read-only vvfat USB disk (the same
            # transport Tahoe fresh install uses): Recovery mounts it
            # as /Volumes/LSMPAYLOAD. Only the path is in argv; the
            # password stays inside the 0700 payload directory.
            *(["-drive",
               "if=none,id=lsmpayload,driver=vvfat,dir="
               + str(self.account_payload).replace(",", ",,")
               + ",fat-type=16,label=LSMPAYLOAD,read-only=on",
               "-device",
               "usb-storage,bus=xhci.0,drive=lsmpayload,removable=on"]
              if getattr(self, "account_payload", None) is not None else []),
            "-monitor", f"unix:{self.mon_sock},server,nowait",
            "-qmp", f"unix:{self.qmp_sock},server,nowait",
            "-serial", f"file:{self.state}/serial.log",
        ]

    def mon(self, cmd):
        try:
            with socket.socket(socket.AF_UNIX) as s:
                s.settimeout(5)
                s.connect(str(self.mon_sock))
                time.sleep(0.3)
                try:
                    s.recv(65536)
                except OSError:
                    pass
                s.sendall((cmd + "\n").encode())
                time.sleep(0.5)
        except OSError as e:
            log("monitor error", cmd, repr(e))

    def qmp(self, obj):
        with socket.socket(socket.AF_UNIX) as s:
            s.settimeout(5)
            s.connect(str(self.qmp_sock))
            f = s.makefile("rw")
            f.readline()
            f.write(json.dumps({"execute": "qmp_capabilities"}) + "\n")
            f.flush(); f.readline()
            f.write(json.dumps(obj) + "\n")
            f.flush(); f.readline()

    def shot(self, name):
        path = self.state / f"screen-{name}.ppm"
        self.mon(f"screendump {path}")
        return path

    def ocr(self, path):
        exe = shutil.which("tesseract")
        if not exe or not path.is_file():
            return ""
        src = path
        try:
            from PIL import Image
            img = Image.open(path).convert("L")
            img = img.resize((img.width * 2, img.height * 2),
                             Image.LANCZOS)
            src = path.with_suffix(".ocr.png")
            img.save(src)
        except Exception:
            src = path
        cmd = [exe, str(src), "stdout", "--psm", "6"]
        lang = ocr_language(exe)
        if lang:
            cmd += ["-l", lang]
        try:
            out = subprocess.run(cmd, capture_output=True, text=True,
                                 timeout=60)
            return out.stdout
        except (OSError, subprocess.TimeoutExpired):
            return ""

    def key(self, k, hold=150):
        self.mon(f"sendkey {k} {hold}")

    def click(self, x, y):
        # Recovery VGA framebuffer is 1280x800 in the verified route.
        self.qmp({"execute": "input-send-event", "arguments": {"events": [
            {"type": "abs", "data": {"axis": "x", "value": int(x * 32767 / 1280)}},
            {"type": "abs", "data": {"axis": "y", "value": int(y * 32767 / 800)}}]}})
        time.sleep(0.6)
        for down in (True, False):
            self.qmp({"execute": "input-send-event", "arguments": {"events": [
                {"type": "btn", "data": {"down": down, "button": "left"}}]}})
            time.sleep(0.4)

    def type_text(self, text):
        for ch in text:
            self.key(key_name(ch), 50)
            time.sleep(0.08)

    def wait(self, seconds):
        end = time.time() + seconds
        while time.time() < end:
            if self.proc.poll() is not None:
                raise RuntimeError(f"QEMU exited rc={self.proc.returncode}")
            time.sleep(min(5, max(0, end - time.time())))

    def run_account_setup(self):
        """Create the user-chosen account on the assembled target.

        Runs the same lsm-offline-setup.sh Tahoe fresh install uses,
        inside this Recovery session against the target Data volume:
        account + display name + password, Setup Assistant skip,
        auto-login, SSH key, guest agent. Completion is the
        ACCOUNT_RC line appended to install.log (OCR-read)."""
        progress(93, "offline-provisioning",
                 "Creating your macOS account (auto-login, guest agent)")
        if getattr(self.args, "account_only", False):
            # Resume: if a previous attempt already completed account
            # setup (ACCOUNT_RC:0 is the last verdict in install.log)
            # but a later step failed, do not rerun it — rerunning
            # with a re-entered password cannot reset the existing
            # account password offline and would desync kcpassword.
            self.type_text(
                "grep ACCOUNT_RC /Volumes/GGWORK/install.log | tail -1\n")
            self.wait(4)
            shot = self.shot("acct-prev")
            text = self.ocr(shot)
            (self.state / "screen-acct-prev.txt").write_text(text)
            if classify_account(text) == "success":
                progress(95, "offline-provisioning",
                         "Account already created in a previous attempt")
                return 0
        self.type_text(
            "ls /Volumes/LSMPAYLOAD; "
            "sh /Volumes/LSMPAYLOAD/lsm-offline-setup.sh "
            "/Volumes/LSMPAYLOAD > /Volumes/GGWORK/account.log 2>&1; "
            "echo ACCOUNT_RC:$? >> /Volumes/GGWORK/install.log; "
            "tail -5 /Volumes/GGWORK/account.log\n")
        deadline = time.time() + 1800
        i = 0
        while time.time() < deadline:
            self.wait(30)
            self.type_text(
                "grep ACCOUNT_RC /Volumes/GGWORK/install.log | tail -1; "
                "tail -3 /Volumes/GGWORK/account.log\n")
            self.wait(4)
            shot = self.shot(f"acct{i:02d}")
            text = self.ocr(shot)
            (self.state / f"screen-acct{i:02d}.txt").write_text(text)
            verdict = classify_account(text)
            if verdict == "success":
                progress(95, "offline-provisioning",
                         "Account created; auto-login and guest agent set")
                return 0
            if verdict == "failure":
                print("account setup reported ACCOUNT_RC!=0; see "
                      f"{self.state}", file=sys.stderr)
                return 4
            i += 1
        print(f"account setup timed out; see {self.state}",
              file=sys.stderr)
        return 4

    def run(self):
        missing = self.check_inputs()
        if missing:
            for m in missing:
                print(f"missing: {m}", file=sys.stderr)
            return 3
        if self.args.check:
            print("Golden Gate boot driver inputs present.")
            return 0
        code, vars_ = self.prepare_firmware()
        for sock in (self.mon_sock, self.qmp_sock):
            sock.unlink(missing_ok=True)
        env = dict(os.environ)
        deps = self.root / "deps/usr/lib"
        if deps.is_dir():
            env["LD_LIBRARY_PATH"] = str(deps) + (
                ":" + env["LD_LIBRARY_PATH"] if env.get("LD_LIBRARY_PATH") else "")
        args = self.qemu_args(code, vars_)
        log("qemu start", " ".join(args))
        with open(self.state / "qemu.log", "ab") as qlog:
            self.proc = subprocess.Popen(args, env=env, stdout=qlog, stderr=qlog)
        (self.state / "qemu.pid").write_text(str(self.proc.pid) + "\n")
        scale = float(os.environ.get("LSM_GG_TIME_SCALE", "1"))
        try:
            progress(12, "recovery", "Booting Tahoe Recovery from installer image")
            self.wait(35 * scale)
            self.shot("a-picker"); self.key("ret", 300)
            self.wait(210 * scale)
            self.shot("b-lang"); self.key("ret", 200)
            self.wait(120 * scale)
            progress(18, "recovery", "Opening Recovery Terminal")
            self.shot("c-util"); self.click(245, 12)
            time.sleep(3 * scale); self.shot("d-menu"); self.click(270, 95)
            self.wait(10 * scale)
            self.shot("e-term")
            self.type_text("diskutil list\n")
            self.wait(6 * scale)
            self.shot("f-diskutil")
            if getattr(self.args, "account_only", False):
                # Resume after assembly succeeded but account setup
                # failed: the target disk is already assembled, so go
                # straight to offline account creation in Recovery.
                return self.run_account_setup()
            progress(22, "assembly", "Running gg-run.sh in Recovery")
            self.type_text("sh /Volumes/GGKIT/gg-run.sh\n")
            self.wait(30 * scale)
            self.shot("g-run")
            deadline = time.time() + self.args.timeout
            started = time.time()
            i = 0
            while time.time() < deadline:
                self.wait(min(120 * scale, max(1, deadline - time.time())))
                shot = self.shot(f"i{i:02d}")
                # No clear(1) in Tahoe Recovery; the grep output
                # itself is the success signal OCR looks for.
                self.type_text(
                    "grep -E 'RESULT|FIXUP_DONE|ACCOUNT_RC' "
                    "/Volumes/GGWORK/install.log; "
                    "tail -5 /Volumes/GGWORK/install.log\n")
                self.wait(4 * scale)
                shot = self.shot(f"j{i:02d}")
                text = self.ocr(shot)
                (self.state / f"screen-j{i:02d}.txt").write_text(text)
                verdict = classify_screen(text)
                elapsed = time.time() - started
                pct = min(90, 25 + int(elapsed / max(1, self.args.timeout) * 65))
                progress(pct, "assembly",
                         f"Assembling Golden Gate ({int(elapsed // 60)} min)")
                if verdict == "success":
                    progress(92, "assembly", "Assembly reported RESULT rc=0")
                    if self.account_payload is None:
                        return 0
                    # Newer kits run account setup inside
                    # recovery-install.sh and log ACCOUNT_RC there.
                    if classify_account(text) == "success":
                        progress(95, "offline-provisioning",
                                 "Account created during assembly")
                        return 0
                    if classify_account(text) == "failure":
                        print("account setup reported ACCOUNT_RC!=0; "
                              f"see {self.state}", file=sys.stderr)
                        return 4
                    return self.run_account_setup()
                if verdict == "failure":
                    print("assembly reported RESULT rc!=0; see "
                          f"{self.state}", file=sys.stderr)
                    return 4
                i += 1
            print(f"assembly timed out after {self.args.timeout}s; see "
                  f"{self.state}", file=sys.stderr)
            return 4
        finally:
            if self.proc and self.proc.poll() is None:
                self.mon("quit")
                try:
                    self.proc.wait(timeout=20)
                except subprocess.TimeoutExpired:
                    self.proc.kill()


ESP_GUID = "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"


def _gpt_partitions(raw):
    """Parse GPT from the first 34 sectors of a raw disk image."""
    import struct
    import uuid
    if raw[510:512] != b"\x55\xaa" or raw[512:520] != b"EFI PART":
        raise ValueError("no GPT header")
    entries_lba, count, size = struct.unpack_from("<QII", raw, 512 + 72)
    parts = []
    for i in range(count):
        off = entries_lba * 512 + i * size
        guid = str(uuid.UUID(bytes_le=raw[off:off + 16]))
        first, last = struct.unpack_from("<QQ", raw, off + 32)
        if first and guid != "00000000-0000-0000-0000-000000000000":
            parts.append((guid, first, last))
    return parts


def _write_gpt(f, total_sectors, first, last):
    """Write a one-partition (ESP) GPT, primary+backup."""
    import struct
    import uuid
    import zlib

    def header(current, backup, entries_lba):
        h = bytearray(512)
        h[0:8] = b"EFI PART"
        struct.pack_into("<IIII", h, 8, 0x00010000, 92, 0, 0)
        struct.pack_into("<QQQQ", h, 24, current, backup, 34,
                         total_sectors - 34)
        h[56:72] = uuid.uuid4().bytes_le
        struct.pack_into("<QII", h, 72, entries_lba, 128, 128)
        crc = zlib.crc32(bytes(h[:92]))
        struct.pack_into("<I", h, 16, crc)
        return h

    entries = bytearray(128 * 128)
    entries[0:16] = uuid.UUID(ESP_GUID).bytes_le
    entries[16:32] = uuid.uuid4().bytes_le
    struct.pack_into("<QQQ", entries, 32, first, last, 0)
    name = "ESP".encode("utf-16-le")
    entries[56:56 + len(name)] = name
    ecrc = zlib.crc32(bytes(entries))
    for hdr_lba, entries_lba, backup in ((1, 2, total_sectors - 1),
                                         (total_sectors - 1,
                                          total_sectors - 33, 1)):
        h = header(hdr_lba, backup, entries_lba)
        struct.pack_into("<I", h, 88, ecrc)
        struct.pack_into("<I", h, 16, 0)
        struct.pack_into("<I", h, 16, zlib.crc32(bytes(h[:92])))
        f.seek(hdr_lba * 512)
        f.write(h)
        f.seek(entries_lba * 512)
        f.write(entries)
    f.seek(0)
    mbr = bytearray(512)
    mbr[446 + 4] = 0xEE
    struct.pack_into("<II", mbr, 446 + 8, 1,
                     min(total_sectors - 1, 0xFFFFFFFF))
    mbr[510:512] = b"\x55\xaa"
    f.write(mbr)


def finalize_opencore(disk, vm_dir):
    """Build opencore.qcow2 from the target disk's ESP.

    The hao OpenCore on the assembled target ESP (AICPM disabled,
    DummyPowerManagement) is what boots Golden Gate; the generic
    reims-ctl OpenCore has no boot entries for it. Extract the ESP
    partition verbatim (FAT preserved) into a small GPT disk."""
    disk, vm_dir = Path(disk), Path(vm_dir)
    head = vm_dir / ".esp-head.raw"
    esp = vm_dir / ".esp.raw"
    raw = vm_dir / ".opencore.raw"
    out = vm_dir / "opencore.qcow2"
    try:
        subprocess.run(["qemu-img", "dd", "-f", "qcow2", "-O", "raw",
                        "--force-share", "bs=512", "count=34",
                        f"if={disk}", f"of={head}"], check=True,
                       capture_output=True, text=True)
        parts = _gpt_partitions(head.read_bytes())
        esp_part = next((p for p in parts if p[0] == ESP_GUID), None)
        if esp_part is None:
            raise ValueError(f"no ESP partition on {disk}: {parts}")
        _, first, last = esp_part
        count = last - first + 1
        subprocess.run(["qemu-img", "dd", "-f", "qcow2", "-O", "raw",
                        "--force-share", "bs=512", f"skip={first}",
                        f"count={count}", f"if={disk}", f"of={esp}"],
                       check=True, capture_output=True, text=True)
        total = 2048 + count + 2048
        with open(raw, "wb") as f:
            f.truncate(total * 512)
            _write_gpt(f, total, 2048, 2048 + count - 1)
            f.seek(2048 * 512)
            with open(esp, "rb") as src:
                shutil.copyfileobj(src, f, 1024 * 1024)
        tmp_out = vm_dir / ".opencore.qcow2.tmp"
        subprocess.run(["qemu-img", "convert", "-f", "raw", "-O", "qcow2",
                        str(raw), str(tmp_out)], check=True,
                       capture_output=True, text=True)
        if out.exists():
            bak = vm_dir / "opencore.qcow2.bak-generic-reims"
            if not bak.exists():
                shutil.copyfile(out, bak)
        tmp_out.replace(out)
        log(f"opencore.qcow2 built from target ESP "
            f"({count * 512 // 1024**2} MiB ESP)")
        return 0
    except (OSError, ValueError, subprocess.CalledProcessError) as e:
        detail = getattr(e, "stderr", "") or ""
        print(f"finalize failed: {e} {detail}", file=sys.stderr)
        return 4
    finally:
        for p in (head, esp, raw):
            p.unlink(missing_ok=True)


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--vm", default="GoldenGate")
    p.add_argument("--root", required=True)
    p.add_argument("--disk", required=True)
    p.add_argument("--installer", required=True)
    p.add_argument("--work", required=True)
    p.add_argument("--account-payload", default="",
                   help="0700 offline account payload dir (lsmd); "
                        "attached read-only as /Volumes/LSMPAYLOAD")
    p.add_argument("--check", action="store_true")
    p.add_argument("--account-only", action="store_true",
                   help="skip assembly; only create the account on the "
                        "already-assembled target disk (resume)")
    p.add_argument("--finalize", action="store_true",
                   help="only build opencore.qcow2 from --disk ESP "
                        "into the disk's folder")
    # Measured assembly was ~2h52m with the work disk on NTFS; a
    # timeout quits QEMU mid-assembly, so default well above that.
    p.add_argument("--timeout", type=int,
                   default=int(os.environ.get("LSM_GG_TIMEOUT_SECS", "28800")))
    args = p.parse_args(argv)
    if args.finalize:
        return finalize_opencore(args.disk, Path(args.disk).parent)
    try:
        return Driver(args).run()
    except (OSError, RuntimeError) as e:
        print(f"boot driver failed: {e}", file=sys.stderr)
        return 4


if __name__ == "__main__":
    sys.exit(main())
