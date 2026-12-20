#!/usr/bin/env python3
"""Observe the synthetic Metal window on an isolated VM's QMP GPU scanout."""
import argparse
import json
from pathlib import Path
import re
import socket
import tempfile
import time


def count_marker(data):
    header = re.match(rb"P6\s+(\d+)\s+(\d+)\s+255(?:\r\n|\n)", data)
    if not header:
        raise ValueError("unexpected PPM header")
    pixels = data[header.end():]
    if len(pixels) != int(header[1]) * int(header[2]) * 3:
        raise ValueError("unexpected PPM size")
    return sum(pixels[i:i+3] == b"\xff\x00\xff" for i in range(0, len(pixels), 3))


def marker_observed(baseline, peak, after):
    return peak >= baseline + 3000 and after <= peak - 3000


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qmp-socket", required=True)
    parser.add_argument("--device", default="gfx")
    parser.add_argument("--wait-seconds", type=int, default=60)
    parser.add_argument("--isolated-vm", action="store_true")
    args = parser.parse_args()
    if not args.isolated_vm or not 1 <= args.wait_seconds <= 120:
        parser.error("require --isolated-vm and a wait between 1 and 120 seconds")
    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(30)
        sock.connect(args.qmp_socket)
        with sock.makefile("rwb", buffering=0) as qmp, tempfile.TemporaryDirectory(
                prefix="lsm-scanout-") as tmp:
            json.loads(qmp.readline())
            def command(name, arguments=None):
                qmp.write(json.dumps({"execute": name, "arguments": arguments or {}}).encode() + b"\n")
                while True:
                    line = qmp.readline()
                    if not line:
                        raise OSError("QMP disconnected")
                    reply = json.loads(line)
                    if "error" in reply:
                        raise RuntimeError(reply["error"]["desc"])
                    if "return" in reply:
                        return reply["return"]
            command("qmp_capabilities")
            image = Path(tmp) / "frame.ppm"
            def sample():
                try:
                    command("screendump", {"filename": str(image), "device": args.device, "head": 0})
                    return count_marker(image.read_bytes())
                finally:
                    image.unlink(missing_ok=True)
            baseline = sample()
            print("ready", flush=True)
            peak = baseline
            after = baseline
            samples = 0
            deadline = time.monotonic() + args.wait_seconds
            while time.monotonic() < deadline:
                after = sample()
                samples += 1
                peak = max(peak, after)
                if marker_observed(baseline, peak, after):
                    break
                time.sleep(0.3)
            passed = marker_observed(baseline, peak, after)
            print(json.dumps({"baseline_magenta_pixels": baseline, "peak_magenta_pixels": peak,
                              "after_magenta_pixels": after, "samples": samples,
                              "screen_compositing": "marker-observed" if passed else "unconfirmed"}))
            return int(not passed)


if __name__ == "__main__":
    raise SystemExit(main())
