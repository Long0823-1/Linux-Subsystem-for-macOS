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
    """Return 'success', 'failure', or None from OCR'd install.log tail."""
    if not text:
        return None
    if "FIXUP_DONE" in text and re.search(r"RESULT\s+rc=0\b", text):
        return "success"
    m = re.search(r"RESULT\s+rc=([1-9][0-9]*)\b", text)
    if m:
        return "failure"
    return None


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
        display = os.environ.get("LSM_GG_DISPLAY", "none")
        return [
            str(self.qemu), "-machine", "q35,accel=kvm,sata=off",
            "-cpu", "Skylake-Client-noTSX-IBRS,+ssse3,+sse4.2,+popcnt,"
                    "+avx,+aes,+xsave,+xsaveopt",
            "-m", os.environ.get("LSM_GG_MEMORY_MIB", "16384"),
            "-smp", os.environ.get("LSM_GG_CPUS", "8"),
            "-drive", f"if=pflash,format=raw,readonly=on,file={code}",
            "-drive", f"if=pflash,format=raw,file={vars_}",
            "-drive", f"file={self.installer},format=raw,if=none,id=inst",
            "-device", "nvme,drive=inst,serial=GGINST,bootindex=1",
            "-drive", f"file={self.disk},format=qcow2,if=none,id=tgt",
            "-device", "nvme,drive=tgt,serial=GGTARGET",
            "-drive", f"file={self.work},format=qcow2,if=none,id=wrk",
            "-device", "nvme,drive=wrk,serial=GGWORKDISK",
            "-device", "isa-applesmc,osk=ourhardworkbythesewordsguarded"
                       "pleasedontsteal(c)AppleComputerInc",
            "-device", "VGA", "-display", display,
            "-device", "qemu-xhci", "-device", "usb-kbd",
            "-device", "usb-tablet",
            "-netdev", "user,id=net0", "-device", "virtio-net-pci,netdev=net0",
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
        try:
            out = subprocess.run([exe, str(path), "stdout", "--psm", "6"],
                                 capture_output=True, text=True, timeout=60)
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
                self.type_text(
                    "grep -E 'RESULT|FIXUP_DONE' /Volumes/GGWORK/install.log; "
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
                    return 0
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


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--vm", default="GoldenGate")
    p.add_argument("--root", required=True)
    p.add_argument("--disk", required=True)
    p.add_argument("--installer", required=True)
    p.add_argument("--work", required=True)
    p.add_argument("--check", action="store_true")
    p.add_argument("--timeout", type=int,
                   default=int(os.environ.get("LSM_GG_TIMEOUT_SECS", "14400")))
    args = p.parse_args(argv)
    try:
        return Driver(args).run()
    except (OSError, RuntimeError) as e:
        print(f"boot driver failed: {e}", file=sys.stderr)
        return 4


if __name__ == "__main__":
    sys.exit(main())
