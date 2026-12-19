#!/usr/bin/env python3
"""Opt-in isolated macOS display test. Requires Screen Recording permission."""
import argparse
import ctypes as c
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time

P = c.c_void_p
U = c.c_ulong
D = c.c_double


class Point(c.Structure):
    _fields_ = [("x", D), ("y", D)]


class Size(c.Structure):
    _fields_ = [("width", D), ("height", D)]


class Rect(c.Structure):
    _fields_ = [("origin", Point), ("size", Size)]


def bind(lib, name, result, *args):
    fn = getattr(lib, name)
    fn.restype, fn.argtypes = result, list(args)
    return fn


def count_marker_pixels(pixels):
    return sum(1 for i in range(0, len(pixels) - 3, 4)
               if pixels[i] > 190 and pixels[i+1] < 90 and pixels[i+2] > 190)


def magenta_pixels(path):
    """Count marker-colored pixels in a small resampling of the display."""
    cf = c.CDLL("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation")
    cg = c.CDLL("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics")
    io = c.CDLL("/System/Library/Frameworks/ImageIO.framework/ImageIO")
    url = source = image = space = context = None
    release = bind(cf, "CFRelease", None, P)
    try:
        raw = os.fsencode(path)
        url = bind(cf, "CFURLCreateFromFileSystemRepresentation", P, P, c.c_char_p, c.c_long, c.c_bool)(None, raw, len(raw), False)
        if not url:
            raise ValueError("image URL unavailable")
        source = bind(io, "CGImageSourceCreateWithURL", P, P, P)(url, None)
        if not source:
            raise ValueError("image source unavailable")
        image = bind(io, "CGImageSourceCreateImageAtIndex", P, P, U, P)(source, 0, None)
        if not image:
            raise ValueError("image unavailable")
        space = bind(cg, "CGColorSpaceCreateDeviceRGB", P)()
        if not space:
            raise ValueError("color space unavailable")
        pixels = (c.c_ubyte * (64 * 64 * 4))()
        context = bind(cg, "CGBitmapContextCreate", P, P, U, U, U, U, P, c.c_uint)(
            pixels, 64, 64, 8, 64 * 4, space, 0x4001)
        if not context:
            raise ValueError("bitmap unavailable")
        bind(cg, "CGContextDrawImage", None, P, Rect, P)(
            context, Rect(Point(0, 0), Size(64, 64)), image)
        return count_marker_pixels(pixels)
    finally:
        if context:
            bind(cg, "CGContextRelease", None, P)(context)
        for obj in (space, image, source, url):
            if obj:
                release(obj)


def marker_window():
    """Create an opaque AppKit window and return a function that pumps events."""
    appkit = c.CDLL("/System/Library/Frameworks/AppKit.framework/AppKit")
    objc = c.CDLL("/usr/lib/libobjc.A.dylib")
    cls = bind(objc, "objc_getClass", P, c.c_char_p)
    sel = bind(objc, "sel_registerName", P, c.c_char_p)
    address = c.cast(objc.objc_msgSend, P).value

    def send(obj, name, result=P, types=(), *args):
        if not obj:
            raise ValueError("Objective-C object unavailable")
        return c.CFUNCTYPE(result, P, P, *types)(address)(obj, sel(name.encode()), *args)

    app = send(cls(b"NSApplication"), "sharedApplication")
    send(app, "setActivationPolicy:", c.c_bool, (c.c_long,), 1)
    window = send(send(cls(b"NSWindow"), "alloc"),
                  "initWithContentRect:styleMask:backing:defer:", P,
                  (Rect, U, U, c.c_bool), Rect(Point(80, 80), Size(240, 180)), 0, 2, False)
    color = send(cls(b"NSColor"), "colorWithCalibratedRed:green:blue:alpha:",
                 P, (D, D, D, D), 1, 0, 1, 1)
    send(window, "setBackgroundColor:", None, (P,), color)
    send(window, "setOpaque:", None, (c.c_bool,), True)
    send(window, "setHasShadow:", None, (c.c_bool,), False)
    send(window, "orderFrontRegardless", None)

    def pump(seconds):
        until = time.monotonic() + seconds
        while time.monotonic() < until:
            date = send(cls(b"NSDate"), "dateWithTimeIntervalSinceNow:", P, (D,), 0.05)
            mode = send(cls(b"NSString"), "stringWithUTF8String:", P, (c.c_char_p,), b"kCFRunLoopDefaultMode")
            loop = send(cls(b"NSRunLoop"), "currentRunLoop")
            send(loop, "runMode:beforeDate:", c.c_bool, (P, P), mode, date)
    # Keep framework references and window alive until capture finishes.
    def close():
        send(window, "orderOut:", None, (P,), None)
        _ = appkit, app
    return pump, close


def run(directory):
    if sys.platform != "darwin":
        return "unsupported-platform"
    cg = c.CDLL("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics")
    preflight = bind(cg, "CGPreflightScreenCaptureAccess", c.c_bool)
    if not preflight():
        return "permission-required"
    before, after = Path(directory) / "before.png", Path(directory) / "after.png"

    def capture(path):
        subprocess.run(["/usr/sbin/screencapture", "-x", "-D", "1", str(path)],
                       check=True, timeout=10, stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL)

    capture(before)
    baseline = magenta_pixels(before)
    pump, close = marker_window()
    try:
        pump(1.5)
        capture(after)
        observed = magenta_pixels(after)
    finally:
        close()
    return "passed" if observed - baseline >= 8 else "marker-not-observed"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--isolated-display", action="store_true",
                        help="allow a temporary primary-display capture in an isolated VM")
    parser.add_argument("--worker", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args()
    if not args.isolated_display:
        parser.error("--isolated-display is required")
    if args.worker:
        try:
            result = run(os.environ["LSM_DISPLAY_PROBE_DIR"])
        except (OSError, AttributeError, KeyError, ValueError, subprocess.SubprocessError):
            result = "probe-error"
        print(json.dumps({"screen_compositing": result}), flush=True)
        return int(result != "passed")
    # The parent owns the directory, including on worker timeout or failure.
    with tempfile.TemporaryDirectory(prefix="lsm-display-") as tmp:
        env = os.environ.copy()
        env["LSM_DISPLAY_PROBE_DIR"] = tmp
        proc = subprocess.Popen([sys.executable, os.path.abspath(__file__),
                                 "--isolated-display", "--worker"], env=env,
                                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                start_new_session=True)
        try:
            output, _ = proc.communicate(timeout=35)
        except subprocess.TimeoutExpired:
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            proc.communicate()
            print(json.dumps({"screen_compositing": "timeout"}))
            return 124
        if not output:
            print(json.dumps({"screen_compositing": "worker-failed"}))
            return 1
        sys.stdout.buffer.write(output)
        return proc.returncode


if __name__ == "__main__":
    raise SystemExit(main())
