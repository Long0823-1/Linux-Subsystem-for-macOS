#!/usr/bin/env python3
"""Run a user-selected command and count Hao diagnostics without saving output."""
import argparse
import os
import re
import selectors
import signal
import subprocess
import time

MARKERS = (b"hao: unresolved import", b"call to unresolved import", b"hao-refusal")
PATTERN = re.compile(b"|".join(re.escape(marker) for marker in MARKERS), re.I)


def check(command, timeout):
    counts = [0] * len(MARKERS)
    process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                               start_new_session=True)
    deadline = time.monotonic() + timeout
    pending = b""
    timed_out = False

    def count(data):
        lower = data.lower()
        for i, marker in enumerate(MARKERS):
            counts[i] += lower.count(marker)

    try:
        with selectors.DefaultSelector() as selector:
            selector.register(process.stdout, selectors.EVENT_READ)
            while selector.get_map():
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    timed_out = True
                    break
                for key, _ in selector.select(remaining):
                    chunk = os.read(key.fd, 65536)
                    if not chunk:
                        selector.unregister(key.fileobj)
                        continue
                    data = pending + chunk
                    # Keep a suffix so a marker split across reads is counted once.
                    safe = max(0, len(data) - max(map(len, MARKERS)) + 1)
                    consumed = safe
                    for match in PATTERN.finditer(data):
                        if match.start() >= safe:
                            break
                        counts[MARKERS.index(match.group().lower())] += 1
                        consumed = max(consumed, match.end())
                    pending = data[consumed:]
            count(pending)
        if not timed_out:
            try:
                process.wait(timeout=max(0, deadline - time.monotonic()))
            except subprocess.TimeoutExpired:
                timed_out = True
    finally:
        if timed_out or process.poll() is None:
            try:
                os.killpg(process.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
        process.wait()
        process.stdout.close()
    return process.returncode, timed_out, counts


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--timeout", type=float, default=30)
    parser.add_argument("--max-unresolved", type=int, default=0,
                        help="tolerate up to N known unresolved-import "
                             "diagnostics (default 0); calls to unresolved "
                             "imports and refusals always fail")
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    command = args.command[1:] if args.command[:1] == ["--"] else args.command
    if not command or not 0 < args.timeout <= 600 or args.max_unresolved < 0:
        parser.error("provide a command and a timeout between 0 and 600 seconds")
    if os.geteuid() == 0:
        parser.error("run as the logged-in user without sudo")
    try:
        code, timed_out, counts = check(command, args.timeout)
    except OSError as exc:
        print("Could not start command:", exc.strerror)
        return 2
    print("exit=%s timeout=%s unresolved=%d calls=%d refusals=%d" %
          (code, timed_out, counts[0], counts[1], counts[2]))
    return 124 if timed_out else int(
        code != 0 or counts[0] > args.max_unresolved or counts[1] or counts[2])


if __name__ == "__main__":
    raise SystemExit(main())
