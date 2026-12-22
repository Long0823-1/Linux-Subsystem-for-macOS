#!/usr/bin/env python3
"""Bundled Golden Gate assembly boot driver for LSM.

Boots the packed Golden Gate installer image (Tahoe Recovery + GGKIT)
in the LSM runtime QEMU with the new target/work disks, drives Tahoe
Recovery to a Terminal, runs /Volumes/GGKIT/gg-run.sh, then monitors
/Volumes/GGWORK/install.log on screen (screendump + optional OCR)
until recovery-install.sh reports RESULT rc=0 and FIXUP_DONE.

This is the driver goldengate-install.sh runs by default; no
LSM_GG_BOOT_CMD / external boot-install.sh is required. Progress is
reported as "LSM_PROGRESS2 stage=<stage> bytes_done=<n>
bytes_total=<n> input_locked=<0|1> qemu_visible=<0|1>
activity=<text>" lines (measured bytes only, no guessed percent).

Exit codes: 0 assembled, 3 inputs missing, 4 assembly failed/timeout.
Existing VMs are never touched: only the --disk/--work files given by
goldengate-install.sh are attached writable.
"""
import argparse
import json
import os
import plistlib
import re
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path


def progress(stage, detail, bytes_done=0, bytes_total=0,
             input_locked=1, qemu_visible=1):
    print(f"LSM_PROGRESS2 stage={stage} bytes_done={bytes_done} "
          f"bytes_total={bytes_total} input_locked={input_locked} "
          f"qemu_visible={qemu_visible} activity={detail}", flush=True)


def allocated_bytes(path):
    try:
        return os.stat(path).st_blocks * 512
    except OSError:
        return 0


class StallDetector:
    """Detect an unresponsive Recovery screen with no disk activity."""

    def __init__(self, seconds):
        self.seconds = seconds
        self.last = None
        self.since = None

    def observe(self, screen, counters, now):
        # Missing OCR or block statistics cannot establish a stall.
        if not screen or counters is None:
            self.last = self.since = None
            return False
        sample = (screen, counters)
        if sample != self.last:
            self.last, self.since = sample, now
            return False
        return self.seconds > 0 and now - self.since >= self.seconds


def assembly_block_counters(reply):
    """Return counters for the three assembly disks, or None if incomplete."""
    rows = reply.get("return")
    if not isinstance(rows, list):
        return None
    found = {}
    for row in rows:
        name = row.get("device")
        if name in ("inst", "tgt", "wrk"):
            stats = row.get("stats", {})
            keys = ("rd_bytes", "wr_bytes", "rd_operations", "wr_operations")
            if not all(isinstance(stats.get(k), int) for k in keys):
                return None
            found[name] = tuple(stats[k] for k in keys)
    if len(found) != 3:
        return None
    return tuple(found[name] for name in ("inst", "tgt", "wrk"))


def assembly_activity(text):
    """Summarize the latest visible installer phase without estimating time."""
    phase = "Assembling Golden Gate"
    for line in text.lower().splitlines():
        if "kit verification:" in line or "kit verification：" in line:
            phase = "Verifying Golden Gate kit"
        elif ("materializing local hao-kit" in line or
              "copying hao-kit" in line or "reuse verified" in line):
            phase = "Preparing local hao-kit"
        elif "== assemble:" in line:
            phase = "Assembling Golden Gate"
    return phase


def prune_assembly_screen(state, index):
    """Keep the first 12 and most recent 24 assembly screenshots."""
    old = index - 24
    if old < 12:
        return
    for suffix in (".ppm", ".ocr.png", ".txt"):
        (state / f"screen-j{old:02d}{suffix}").unlink(missing_ok=True)


def default_resources():
    """Assembly sizing when lsmd did not pass LSM_GG_CPUS/MEMORY:
    host minus a reserve, capped (see choose_install_resources)."""
    threads = os.cpu_count() or 4
    cpus = max(2, min(16, threads - max(2, threads // 4)))
    mem_mib = 16384
    try:
        for line in open("/proc/meminfo"):
            if line.startswith("MemTotal:"):
                total = int(line.split()[1]) // 1024
                mem_mib = max(4096, min(24576, (total - 8192) // 1024 * 1024))
                break
    except OSError:
        pass
    return cpus, mem_mib


def log(*args):
    print("[gg-boot]", *args, flush=True)


def classify_screen(text):
    """Return 'success', 'failure', or None from OCR'd install.log tail.

    OCR of a 1280x800 Recovery screen mangles underscores/spacing, so
    match tolerantly (FIXUP_DONE / FIXUP DONE, RESULT rc = 0)."""
    if not text:
        return None
    t = text.upper()
    # The installer can exit before golden-image.py prints RESULT. These
    # messages are emitted by the preflight itself, outside the typed poll.
    if any(contains_marker(text, marker) for marker in (
            "kit is missing post-assembly fixup file:",
            "stopping before any write to /dev/",
            "kit has no arm64-toolchain/toolchain.json",
            "kit has no hao-patcher subset")):
        return "failure"
    lines = [line.strip() for line in t.splitlines()]
    # RESULT occurs in intermediate steps, and OCR can read a zero as 9.
    # Only the wrapper's standalone final marker proves failure.
    if any(re.match(r"LSM[ _.:-]+INSTALL[ _.:-]+FAILED\b", line)
           for line in lines):
        return "failure"
    if any(re.fullmatch(r"LSM[ _.:-]+INSTALL[ _.:-]+OK", line)
           for line in lines):
        return "success"
    # Older kits have no wrapper marker. FIXUP_DONE is emitted after all
    # fixups and account setup, unlike intermediate RESULT messages.
    done = any(re.fullmatch(r"FIXUP[^A-Z0-9]*DONE", line) for line in lines)
    if done and re.search(r"RESULT\s+RC", t):
        return "success"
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
    lines = [line.strip() for line in upper.splitlines()]
    if any(re.match(r"LSM[ _.:-]+ACCOUNT[ _.:-]+FAILED\b", line)
           for line in lines):
        return "failure"
    if any(re.fullmatch(r"LSM[ _.:-]+ACCOUNT[ _.:-]+OK", line)
           for line in lines):
        return "success"
    # A successful installer wrapper proves the account step succeeded
    # when it emitted an ACCOUNT_RC line. OCR may read its zero as 9.
    if (any(re.fullmatch(r"LSM[ _.:-]+INSTALL[ _.:-]+OK", line)
            for line in lines) and
            any(re.match(r"ACCOUNT[ _.]+RC\s*[:=@]", line) for line in lines)):
        return "success"
    # Ignore the typed shell command, including digits in its arguments.
    upper = "\n".join(line for line in lines
                      if re.match(r"^ACCOUNT[ _.]+RC\s*[:=@]", line))
    matches = list(re.finditer(r"ACCOUNT[ _.]+RC[ \t]*[:=@]?[ \t]*([0-9]+)",
                               upper))
    if matches:
        return "success" if matches[-1].group(1) == "0" else "failure"
    if re.search(r"ACCOUNT[ _.]+RC[ \t]*[:=@][ \t]*@?[ \t]*(\n|$)", upper):
        return "success"
    if re.search(r"ACCOUNT[ _.]+RC[ \t]*[:=@][ \t]*[^0-9\n]*[1-9]", upper):
        return "failure"
    return None


def contains_marker(text, marker):
    # Japanese OCR often inserts spaces between characters.
    return "".join(marker.lower().split()) in "".join((text or "").lower().split())


def recovery_screen(text):
    """Identify the Recovery pane before sending keyboard input."""
    # "time machine" alone: on a Japanese Recovery screen with only
    # Latin OCR data installed (Arch tesseract-data-afr, measured
    # 2026-12-22 fresh install), the Japanese markers are unreadable
    # but "Time Machine" and "macOS Tahoe" still OCR cleanly. The
    # language picker contains neither.
    if any(contains_marker(text, s) for s in ("disk utility", "reinstall macos",
                             "restore from time machine", "time machine",
                             "macos tahoe",
                             "ディスクユーティリティ", "再インストール",
                             "time machine から復元")):
        return "utilities"
    if any(contains_marker(text, s) for s in ("choose a language", "select a language",
                             "select your language", "english",
                             "言語を選択", "主に日本語")):
        return "language"
    return None


def assembly_launch_status(text):
    """Recognize gg-run's response without interrupting disk formatting."""
    failures = ("disk selection failed", "GGKIT not mounted",
                "kit is on work/target", "diskutil: interrupted",
                "couldn't open device", "error: -")
    if any(contains_marker(text, s) for s in failures):
        return "failure"
    if contains_marker(text, "install started"):
        return "started"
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
        if "eng" in langs and "jpn" in langs:
            _OCR_LANG = "eng+jpn"
        elif "eng" in langs:
            _OCR_LANG = "eng"
        elif "jpn" in langs:
            _OCR_LANG = "jpn"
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

    def physical_input_allowed(self):
        return os.environ.get("LSM_GG_PHYSICAL_INPUT") == "1"

    def prepare_overlay(self):
        """Writable overlay for the installer image on the VM folder
        filesystem (SSD), instead of snapshot=on whose temporary
        overlay lands in /tmp (often tmpfs/RAM). The packed image
        itself is never written. Returns the drive spec."""
        overlay = self.state / "installer-overlay.qcow2"
        qemu_img = shutil.which("qemu-img")
        if qemu_img:
            overlay.unlink(missing_ok=True)
            rc = subprocess.run(
                [qemu_img, "create", "-f", "qcow2", "-b",
                 str(self.installer), "-F", "raw", str(overlay)],
                capture_output=True, text=True)
            if rc.returncode == 0:
                return (f"file={overlay},format=qcow2,if=none,id=inst,"
                        "cache=writeback,discard=unmap,detect-zeroes=unmap")
            log("installer overlay failed, snapshot fallback:",
                rc.stderr.strip())
        return (f"file={self.installer},format=raw,snapshot=on,"
                "if=none,id=inst,cache=writeback")

    def qemu_args(self, code, vars_):
        # Show the assembly on the user's desktop when a graphical
        # session is reachable (lsmd recovers DISPLAY/WAYLAND_DISPLAY
        # into its environment); LSM_GG_DISPLAY=none forces headless.
        display = os.environ.get("LSM_GG_DISPLAY") or (
            "gtk" if (os.environ.get("DISPLAY")
                      or os.environ.get("WAYLAND_DISPLAY")) else "none")
        self.qemu_visible = display != "none"
        locked = not self.physical_input_allowed()
        if display == "gtk" and locked:
            # Visible but not grabbable/closable by accident; lsmd's
            # KWin guard also bounces keyboard focus away. Pointer
            # input cannot reach the guest at all: no tablet/mouse
            # device is attached (automation is keyboard-only via
            # QMP, which bypasses the host window).
            display = "gtk,grab-on-hover=off,window-close=off,show-menubar=off"
        def drive_opts(path):
            opts = ",cache=writeback"
            if "/mnt/ntfs-" in str(path):
                # fuseblk: fcntl locking fails; discard unsupported.
                opts += ",file.locking=off"
            else:
                opts += ",discard=unmap,detect-zeroes=unmap"
            return opts
        cpus_env = os.environ.get("LSM_GG_CPUS")
        mem_env = os.environ.get("LSM_GG_MEMORY_MIB")
        def_cpus, def_mem = default_resources()
        storage = os.environ.get("LSM_GG_RECOVERY_STORAGE", "nvme")
        if storage not in ("nvme", "ahci"):
            raise RuntimeError("LSM_GG_RECOVERY_STORAGE must be nvme or ahci")
        # The target remains NVMe to match the installed VM. AHCI provides
        # an alternative Recovery path for the installer and work disks.
        machine = "q35,accel=kvm,sata=" + ("on" if storage == "ahci" else "off")
        installer_device = ("ide-hd,drive=inst,bus=ide.0,serial=GGINST,bootindex=1"
                            if storage == "ahci" else
                            "nvme,drive=inst,serial=GGINST,bootindex=1")
        work_device = ("ide-hd,drive=wrk,bus=ide.1,serial=GGWORKDISK"
                       if storage == "ahci" else "nvme,drive=wrk,serial=GGWORKDISK")
        return [
            str(self.qemu), "-name", f"{self.args.vm} (Golden Gate assembly)",
            "-machine", machine,
            "-cpu", "Skylake-Client-noTSX-IBRS,+ssse3,+sse4.2,+popcnt,"
                    "+avx,+aes,+xsave,+xsaveopt",
            "-m", mem_env or str(def_mem),
            "-smp", cpus_env or str(def_cpus),
            "-drive", f"if=pflash,format=raw,readonly=on,file={code}",
            "-drive", f"if=pflash,format=raw,file={vars_}",
            "-drive", self.prepare_overlay(),
            "-device", installer_device,
            "-drive", f"file={self.disk},format=qcow2,if=none,id=tgt"
                      + drive_opts(self.disk),
            "-device", "nvme,drive=tgt,serial=GGTARGET",
            # file.locking=off on NTFS: the work disk may live on a
            # fuseblk secondary mount where qcow2 fcntl locking
            # fails; it is exclusively this driver's disk.
            "-drive", f"file={self.work},format=qcow2,if=none,id=wrk"
                      + (",file.locking=off,cache=writeback"
                         if "/mnt/ntfs-" in str(self.work)
                         else drive_opts(self.work)),
            "-device", work_device,
            "-device", "isa-applesmc,osk=ourhardworkbythesewordsguarded"
                       "pleasedontsteal(c)AppleComputerInc",
            "-device", "VGA", "-display", display,
            "-device", "qemu-xhci,id=xhci",
            "-device", "usb-kbd,id=lsm-auto-kbd",
            *(["-device", "usb-tablet"] if not locked else []),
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

    # Persistent monitor/QMP connections: the old code opened a new
    # connection (plus 0.3s+0.5s sleeps) for every single keystroke,
    # which made typing the account command take ~158s.
    def _mon_conn(self):
        if getattr(self, "_mon", None) is None:
            sock = socket.socket(socket.AF_UNIX)
            sock.settimeout(10)
            sock.connect(str(self.mon_sock))
            self._mon = sock
            self._mon_buf = b""
            self._mon_read_prompt()
        return self._mon

    def _mon_read_prompt(self):
        while b"(qemu)" not in self._mon_buf:
            chunk = self._mon.recv(65536)
            if not chunk:
                raise OSError("monitor closed")
            self._mon_buf += chunk
        _, _, self._mon_buf = self._mon_buf.partition(b"(qemu)")

    def mon(self, cmd):
        for attempt in (0, 1):
            try:
                sock = self._mon_conn()
                sock.sendall((cmd + "\n").encode())
                self._mon_read_prompt()
                return
            except OSError as e:
                self._mon = None
                if attempt:
                    log("monitor error", cmd, repr(e))

    def _qmp_conn(self):
        if getattr(self, "_qmp", None) is None:
            sock = socket.socket(socket.AF_UNIX)
            sock.settimeout(10)
            sock.connect(str(self.qmp_sock))
            self._qmp = sock
            self._qmp_file = sock.makefile("rw")
            self._qmp_file.readline()  # greeting
            self._qmp_send({"execute": "qmp_capabilities"})
        return self._qmp_file

    def _qmp_send(self, obj):
        f = self._qmp_file
        f.write(json.dumps(obj) + "\n")
        f.flush()
        while True:
            line = f.readline()
            if not line:
                raise OSError("qmp closed")
            msg = json.loads(line)
            if "return" in msg or "error" in msg:
                return msg
            # async event; keep reading for the response

    def qmp(self, obj):
        for attempt in (0, 1):
            try:
                self._qmp_conn()
                return self._qmp_send(obj)
            except (OSError, ValueError) as e:
                self._qmp = None
                if attempt:
                    log("qmp error", obj.get("execute"), repr(e))
        return {}

    def close_conns(self):
        for attr in ("_mon", "_qmp"):
            sock = getattr(self, attr, None)
            if sock is not None:
                try:
                    sock.close()
                except OSError:
                    pass
                setattr(self, attr, None)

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

    def _key_events(self, keys, down):
        return [{"type": "key", "data": {"down": down,
                                         "key": {"type": "qcode",
                                                 "data": k}}}
                for k in keys]

    def key_combo(self, keys, hold_ms=80):
        self.qmp({"execute": "input-send-event", "arguments": {
            "events": self._key_events(keys, True)}})
        time.sleep(hold_ms / 1000)
        self.qmp({"execute": "input-send-event", "arguments": {
            "events": self._key_events(list(reversed(keys)), False)}})

    def key(self, k, hold=150):
        # k is a monitor-style name ("ret", "shift-minus", ...).
        self.key_combo(k.split("-") if k.startswith("shift-") else [k],
                       hold)

    def click(self, x, y):
        # Only used when physical input is allowed (tablet attached);
        # the locked route opens Terminal by keyboard instead.
        self.qmp({"execute": "input-send-event", "arguments": {"events": [
            {"type": "abs", "data": {"axis": "x", "value": int(x * 32767 / 1280)}},
            {"type": "abs", "data": {"axis": "y", "value": int(y * 32767 / 800)}}]}})
        time.sleep(0.6)
        for down in (True, False):
            self.qmp({"execute": "input-send-event", "arguments": {"events": [
                {"type": "btn", "data": {"down": down, "button": "left"}}]}})
            time.sleep(0.4)

    def type_text(self, text):
        # Down and up MUST be separate QMP calls with a real hold:
        # down+up in one event batch garbles in the guest (measured
        # 2026-12-15: "cat ... 2>/dev/null" typed as
        # "cat ... 22OOPPPRRR>>>...", gg-run.sh never executed).
        # The USB HID device needs the key held across a poll and
        # released before the next, or it autorepeats/drops.
        # ~50ms/char, still far under the old ~880ms/char
        # per-key-connection route.
        for ch in text:
            name = key_name(ch)
            keys = name.split("-") if name.startswith("shift-") else [name]
            self.qmp({"execute": "input-send-event", "arguments": {
                "events": self._key_events(keys, True)}})
            time.sleep(0.03)
            self.qmp({"execute": "input-send-event", "arguments": {
                "events": self._key_events(list(reversed(keys)), False)}})
            time.sleep(0.02)

    def screen_signature(self, path):
        try:
            data = Path(path).read_bytes()
        except OSError:
            return None
        if len(data) < 1000:
            return None
        # Sampled hash: stable screen => same signature; a mostly
        # black picker/boot screen reports lit=False.
        import hashlib
        sample = data[::97]
        lit = sum(1 for b in sample if b > 60)
        # Dark Recovery UI is ~1.8% lit; 5% never fired and every
        # wait ran to its deadline (measured 2026-12-15: language
        # 212s + utilities 122s). 0.5% still excludes a black screen.
        return hashlib.sha256(sample).hexdigest(), lit > len(sample) // 200

    def wait_screen(self, name, min_wait, timeout, ocr_markers=(),
                    allow_dark=False):
        """Condition wait replacing fixed sleeps: return when the
        screen is lit and stable across two polls (or an OCR marker
        appears), at the latest after timeout (the old fixed wait).
        Returns the OCR text of the final screen (may be '')."""
        scale = float(os.environ.get("LSM_GG_TIME_SCALE", "1"))
        deadline = time.time() + timeout * scale
        earliest = time.time() + min_wait * scale
        prev_sig = None
        text = ""
        while True:
            self.wait(1)
            shot = self.shot(name)
            sig = self.screen_signature(shot)
            now = time.time()
            if sig and (sig[1] or allow_dark) and now >= earliest:
                if ocr_markers:
                    # Markers are the condition: a stable dark boot
                    # screen (Apple logo) must NOT count as the
                    # language/utilities UI. Returning on stability
                    # alone sent Return/Shift+Cmd+T into the language
                    # list, whose type-ahead selected Portugues
                    # (measured 2026-12-15).
                    text = self.ocr(shot)
                    if any(contains_marker(text, m) for m in ocr_markers):
                        return text
                elif prev_sig == sig[0]:
                    return text
                prev_sig = sig[0]
            if now >= deadline:
                return text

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
        progress("offline-provisioning",
                 "Creating your macOS account (auto-login, guest agent)")
        if getattr(self.args, "account_only", False):
            # Resume: if a previous attempt already completed account
            # setup (ACCOUNT_RC:0 is the last verdict in install.log)
            # but a later step failed, do not rerun it — rerunning
            # with a re-entered password cannot reset the existing
            # account password offline and would desync kcpassword.
            self.type_text(
                "grep ACCOUNT_RC /Volumes/GGWORK/install.log | tail -1\n")
            self.wait(2)
            shot = self.shot("acct-prev")
            text = self.ocr(shot)
            (self.state / "screen-acct-prev.txt").write_text(text)
            if classify_account(text) == "success":
                progress("offline-provisioning",
                         "Account already created in a previous attempt")
                return 0
        self.type_text(
            "a(){ grep -E 'ACCOUNT_RC|LSM_ACCOUNT_' /Volumes/GGWORK/install.log | tail -2; "
            "tail -3 /Volumes/GGWORK/account.log; }\n")
        self.wait(1)
        self.type_text(
            "ls /Volumes/LSMPAYLOAD; "
            "sh /Volumes/LSMPAYLOAD/lsm-offline-setup.sh "
            "/Volumes/LSMPAYLOAD > /Volumes/GGWORK/account.log 2>&1; "
            "rc=$?; echo ACCOUNT_RC:$rc >> /Volumes/GGWORK/install.log; "
            "if [ $rc -eq 0 ]; then echo LSM_ACCOUNT_OK; "
            "else echo LSM_ACCOUNT_FAILED; fi >> /Volumes/GGWORK/install.log; "
            "tail -5 /Volumes/GGWORK/account.log\n")
        deadline = time.time() + 1800
        i = 0
        while time.time() < deadline:
            self.wait(3)
            self.type_text("a\n")
            self.wait(1)
            shot = self.shot(f"acct{i:02d}")
            text = self.ocr(shot)
            (self.state / f"screen-acct{i:02d}.txt").write_text(text)
            verdict = classify_account(text)
            if verdict == "success":
                progress("offline-provisioning",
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

    def boot_to_terminal(self):
        """Drive Recovery to a Terminal with condition waits.

        Old route slept a fixed 35+210+120s regardless of boot
        speed. Each step now waits for a lit, stable screen (or an
        OCR marker) with the old fixed wait as the deadline, so a
        fast boot proceeds immediately and a slow one is unchanged.
        Terminal opens by keyboard (Shift+Cmd+T, the route Tahoe
        fresh install verifies) because the locked route attaches
        no mouse/tablet device."""
        scale = float(os.environ.get("LSM_GG_TIME_SCALE", "1"))
        visible = 1 if getattr(self, "qemu_visible", True) else 0
        locked = 0 if self.physical_input_allowed() else 1
        progress("recovery", "Booting Tahoe Recovery from installer image",
                 input_locked=locked, qemu_visible=visible)
        # OpenCore picker: mostly black with a gray selection box.
        # Wait for the dark screen to stabilize (old fixed wait was
        # 35s; that stays the deadline), then Return as before.
        self.wait_screen("a-picker", min_wait=4, timeout=35,
                         allow_dark=True)
        self.key("ret", 300)
        # Language picker / Recovery UI.
        markers = ("English", "Choose a language", "Disk Utility",
                   "Reinstall macOS", "Restore from Time Machine",
                   "Time Machine", "macOS Tahoe",
                   "ディスクユーティリティ", "再インストール",
                   "言語を選択", "主に日本語")
        pane = self.wait_screen("b-lang", min_wait=15, timeout=210,
                                ocr_markers=markers)
        screen = recovery_screen(pane)
        if screen == "language":
            self.key("ret", 200)
        elif screen != "utilities":
            raise RuntimeError("Unrecognized Recovery screen; check OCR language data")
        # OCR reads the menu as "Utiities"; the window body text
        # is the reliable marker (measured 2026-12-15).
        pane = self.wait_screen("c-util", min_wait=5, timeout=120,
                                ocr_markers=markers)
        if recovery_screen(pane) != "utilities":
            raise RuntimeError("Recovery utilities not recognized; check OCR language data")
        progress("recovery", "Opening Recovery Terminal",
                 input_locked=locked, qemu_visible=visible)
        if self.physical_input_allowed():
            self.click(245, 12)
            time.sleep(3 * scale)
            self.shot("d-menu")
            self.click(270, 95)
        else:
            self.key("esc", 150)
            time.sleep(0.5 * scale)
            self.key_combo(["shift", "meta_l", "t"], 150)
        terminal_markers = ("Terminal", "bash-3.2", "ターミナル")
        pane = self.wait_screen("e-term", min_wait=2, timeout=30,
                                ocr_markers=terminal_markers)
        if not any(contains_marker(pane, m) for m in terminal_markers):
            raise RuntimeError("Recovery Terminal not recognized; check OCR language data")
        self.type_text("diskutil list\n")
        self.wait(1.5 * scale)
        self.shot("f-diskutil")

    def run_once(self, account_only):
        code, vars_ = self.prepare_firmware()
        for sock in (self.mon_sock, self.qmp_sock):
            sock.unlink(missing_ok=True)
        self.close_conns()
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
        visible = 1 if getattr(self, "qemu_visible", True) else 0
        locked = 0 if self.physical_input_allowed() else 1
        try:
            self.boot_to_terminal()
            if account_only:
                # Resume after assembly succeeded but account setup
                # failed: the target disk is already assembled, so go
                # straight to offline account creation in Recovery.
                return self.run_account_setup()
            progress("assembly", "Running gg-run.sh in Recovery",
                     input_locked=locked, qemu_visible=visible)
            self.type_text(
                "cat /Volumes/GGKIT/lsm-kit-protocol 2>/dev/null; "
                "echo LSM_KIT_PROTOCOL_END\n")
            self.wait(1 * scale)
            kit_text = self.ocr(self.shot("g-kit"))
            (self.state / "screen-g-kit.txt").write_text(kit_text)
            log("kit protocol screen:", kit_text.replace("\n", " | ")[:200])
            # Poll helper defined once so each assembly poll types
            # just "p" instead of a ~90-char grep (typing is the
            # fragile part; keep it minimal).
            self.type_text(
                "p(){ grep -E 'RESULT|FIXUP_DONE|ACCOUNT_RC|LSM_INSTALL_' "
                "/Volumes/GGWORK/install.log; "
                "tail -5 /Volumes/GGWORK/install.log; }\n")
            self.wait(1 * scale)
            self.type_text("sh /Volumes/GGKIT/gg-run.sh\n")
            # gg-run formats GGWORK in the foreground before printing
            # "install started". Formatting can take minutes. Never
            # interrupt it or retry a potentially destructive operation.
            launch_deadline = time.time() + 600 * scale
            while time.time() < launch_deadline:
                self.wait(5 * scale)
                run_text = self.ocr(self.shot("g-run"))
                launch = assembly_launch_status(run_text)
                if launch == "started":
                    break
                if launch == "failure":
                    print(f"gg-run.sh failed before assembly; see {self.state}",
                          file=sys.stderr)
                    return 4
            else:
                print(f"gg-run.sh did not confirm startup; see {self.state}",
                      file=sys.stderr)
                return 4
            deadline = time.time() + self.args.timeout
            started = time.time()
            stall = StallDetector(int(os.environ.get("LSM_GG_STALL_SECONDS", "1800")))
            i = 0
            while time.time() < deadline:
                # 10s poll (was 120s, then 25s): OCR is <1s, so
                # completion is noticed ~5s after it happens.
                self.wait(min(10 * scale, max(1, deadline - time.time())))
                self.type_text("p\n")
                self.wait(1 * scale)
                shot = self.shot(f"j{i:02d}")
                text = self.ocr(shot)
                (self.state / f"screen-j{i:02d}.txt").write_text(text)
                prune_assembly_screen(self.state, i)
                verdict = classify_screen(text)
                elapsed = time.time() - started
                progress("assembly",
                         f"{assembly_activity(text)} ({int(elapsed // 60)} min)",
                         bytes_done=allocated_bytes(self.work)
                         + allocated_bytes(self.disk),
                         input_locked=locked, qemu_visible=visible)
                if verdict == "success":
                    progress("assembly", "Assembly reported RESULT rc=0",
                             bytes_done=allocated_bytes(self.work)
                             + allocated_bytes(self.disk),
                             input_locked=locked, qemu_visible=visible)
                    if self.account_payload is None:
                        return 0
                    # Kit protocol >=2 runs account setup inside
                    # recovery-install.sh, before Data unmount, and
                    # logs ACCOUNT_RC there.
                    if classify_account(text) == "success":
                        progress("offline-provisioning",
                                 "Account created during assembly",
                                 input_locked=locked, qemu_visible=visible)
                        return 0
                    if classify_account(text) == "failure":
                        # Signal run() to reboot into Recovery and
                        # resume account-only automatically.
                        print("account setup reported ACCOUNT_RC!=0 "
                              "during assembly", file=sys.stderr)
                        return 5
                    rc = self.run_account_setup()
                    return 5 if rc == 4 else rc
                if verdict == "failure":
                    print("assembly reported RESULT rc!=0; see "
                          f"{self.state}", file=sys.stderr)
                    return 4
                counters = assembly_block_counters(
                    self.qmp({"execute": "query-blockstats"}))
                if stall.observe(text, counters, time.monotonic()):
                    print("Recovery screen and assembly disk I/O unchanged "
                          "for the stall interval; stopping without retry. "
                          f"See {self.state}", file=sys.stderr)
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
            self.close_conns()
            # Unlock + hide: the job is over either way; lsmd also
            # releases its KWin guard and restores display_mode.
            print("LSM_PROGRESS2 input_locked=0 qemu_visible=0 "
                  "activity=Golden Gate QEMU stopped", flush=True)

    def run(self):
        missing = self.check_inputs()
        if missing:
            for m in missing:
                print(f"missing: {m}", file=sys.stderr)
            return 3
        if self.args.check:
            print("Golden Gate boot driver inputs present.")
            return 0
        account_only = bool(getattr(self.args, "account_only", False))
        rc = self.run_once(account_only)
        if rc == 5 and not account_only and self.account_payload is not None \
                and os.environ.get("LSM_GG_ACCOUNT_RESUME", "1") != "0":
            # Account creation failed in the assembly Recovery
            # session (old kit: Data was unmounted first and could
            # not be rediscovered, ACCOUNT_RC:2). A fresh Recovery
            # boot rediscovers Data (the route that succeeded for
            # AcctTest), so resume account-only automatically
            # instead of failing the whole install.
            progress("offline-provisioning",
                     "Account setup failed in the assembly session; "
                     "restarting Recovery to resume account creation")
            log("account resume: rebooting Recovery for account-only retry")
            rc = self.run_once(True)
            if rc == 5:
                rc = 4
        return 4 if rc == 5 else rc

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


def strip_amfi_force_policy(esp, vm_dir):
    """Drop amfi_force_policy=* from the installed ESP's boot-args.

    The installer ESP carries amfi_force_policy=8 for the Recovery
    assembly environment, and the assembled target ESP inherits it.
    On the installed system it makes AMFI count CS_RESTRICT programs
    as restricted, so dyld refuses @executable_path expansion:
    Chrome's renderer helper dies at launch with "Library not
    loaded: @executable_path/.../libaperitif.dylib (security policy
    does not allow @ path expansion)" (measured 2026-12-15; removing
    the token fixed Chrome, renderer crashes 25 -> 0 new).
    amfi_get_out_of_my_way=1 stays: hao still needs AMFI relaxed.
    Returns True when the config was rewritten."""
    cfg_tmp = vm_dir / ".oc-config.plist"
    try:
        try:
            subprocess.run(["mcopy", "-n", "-i", str(esp),
                            "::/EFI/OC/config.plist", str(cfg_tmp)],
                           check=True, capture_output=True, text=True)
        except (OSError, subprocess.CalledProcessError) as e:
            # Never fail an otherwise finished install over this;
            # mtools is a documented LSM dependency, so this is a
            # broken-ESP warning, not an expected path.
            log(f"warning: could not read ESP config.plist to strip "
                f"amfi_force_policy: {e}")
            return False
        with open(cfg_tmp, "rb") as fh:
            cfg = plistlib.load(fh)
        changed = False
        for guid, vals in cfg.get("NVRAM", {}).get("Add", {}).items():
            if not isinstance(vals, dict):
                continue
            args = vals.get("boot-args")
            if not isinstance(args, str):
                continue
            kept = [t for t in args.split()
                    if not t.startswith("amfi_force_policy=")]
            if kept != args.split():
                vals["boot-args"] = " ".join(kept)
                changed = True
            # A stale NVRAM boot-args (written during the Recovery
            # assembly boot) would override Add; Delete forces the
            # config value to win on the installed system.
            delete = cfg.setdefault("NVRAM", {}).setdefault("Delete", {})
            lst = delete.setdefault(guid, [])
            if "boot-args" not in lst:
                lst.append("boot-args")
                changed = True
        if not changed:
            return False
        with open(cfg_tmp, "wb") as fh:
            plistlib.dump(cfg, fh)
        subprocess.run(["mcopy", "-o", "-i", str(esp), str(cfg_tmp),
                        "::/EFI/OC/config.plist"],
                       check=True, capture_output=True, text=True)
        # Verify by re-reading: a silent mcopy failure must not
        # leave the token in the installed ESP.
        subprocess.run(["mcopy", "-n", "-i", str(esp),
                        "::/EFI/OC/config.plist", str(cfg_tmp)],
                       check=True, capture_output=True, text=True)
        with open(cfg_tmp, "rb") as fh:
            verify = plistlib.load(fh)
        for vals in verify.get("NVRAM", {}).get("Add", {}).values():
            if isinstance(vals, dict) and isinstance(
                    vals.get("boot-args"), str):
                assert not any(
                    t.startswith("amfi_force_policy=")
                    for t in vals["boot-args"].split()), vals["boot-args"]
        log("removed amfi_force_policy from installed boot-args "
            "(dyld @executable_path / Chrome renderer)")
        return True
    finally:
        cfg_tmp.unlink(missing_ok=True)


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
        strip_amfi_force_policy(esp, vm_dir)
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
