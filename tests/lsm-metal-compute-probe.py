#!/usr/bin/env python3
"""Check Metal device creation, shader compilation and GPU readback on macOS."""
import argparse
import ctypes as c
import json
import os
import plistlib
import signal
import stat
import subprocess
import sys

VALUE = 0x1234ABCD
SOURCE = """
#include <metal_stdlib>
using namespace metal;
kernel void lsm_probe(device uint *out [[buffer(0)]]) { out[0] = 0x1234ABCDu; }
"""
EXTENDED_COUNT = 256
EXTENDED_GROUP_SIZE = 64
EXTENDED_SOURCE = """
#include <metal_stdlib>
using namespace metal;
kernel void lsm_probe(device uint *out [[buffer(0)]], uint i [[thread_position_in_grid]]) {
    out[i] = (i * 1664525u + 1013904223u) ^ 0x1234ABCDu;
}
"""


def expected_values(extended):
    if not extended:
        return [VALUE]
    return [((i * 1664525 + 1013904223) & 0xffffffff) ^ VALUE
            for i in range(EXTENDED_COUNT)]


class Size(c.Structure):
    _fields_ = [("width", c.c_ulong), ("height", c.c_ulong), ("depth", c.c_ulong)]


# Values published by reims-vgpu in RgfxGateInstallResult. The low byte
# describes the pass and the next byte contains a write errno, if any.
GATE_STATES = {
    0: "absent", 1: "running", 2: "unknown", 3: "present",
    4: "installed", 5: "tagged", 6: "failed", 7: "no-data-volume",
    8: "skipped", 9: "refused",
}


# Values published by reims-vgpu in RgfxGateDataWait (rgfx_pass.h,
# rgfx_data_wait_pack): the stage the wait before the install pass ended in,
# the errno of its last /Library/Preferences lookup and its elapsed seconds.
# Older RgfxGate builds publish none of it.
DATA_WAIT_STAGES = {0: "iobsd", 1: "preferences", 2: "ready"}


def data_wait(resource):
    value = resource.get("RgfxGateDataWait")
    if not isinstance(value, int):
        return None
    return {"stage": DATA_WAIT_STAGES.get(value & 255, "unknown"),
            "lookup_errno": (value >> 8) & 255,
            "elapsed_seconds": (value >> 16) & 65535}


def gate_state(resources):
    for resource in resources:
        value = resource.get("RgfxGateInstallResult")
        if isinstance(value, int):
            return {"state": GATE_STATES.get(value & 255, "unknown"),
                    "errno": (value >> 8) & 255,
                    "done": resource.get("RgfxGateInstallDone") is True,
                    "data_wait": data_wait(resource)}
    return None


def read_gate():
    if sys.platform != "darwin":
        return None
    try:
        data = subprocess.check_output(
            ["/usr/sbin/ioreg", "-a", "-r", "-c", "IOResources"],
            stderr=subprocess.DEVNULL, timeout=10)
        return gate_state(plistlib.loads(data))
    except (OSError, ValueError, subprocess.SubprocessError):
        return None


def volume_observation(stat_path=os.stat, stat_vfs=os.statvfs):
    """Snapshot fixed paths after boot without exposing device identifiers."""
    if sys.platform != "darwin":
        return None
    paths = {"root": "/", "data": "/System/Volumes/Data",
             "preferences": "/Library/Preferences"}
    entries, devices = {}, {}
    for name, path in paths.items():
        entry = {"available": False, "directory": None, "read_only": None,
                 "same_device_as_data": None}
        entries[name] = entry
        try:
            info = stat_path(path)
            entry.update(available=True, directory=stat.S_ISDIR(info.st_mode))
            devices[name] = info.st_dev
        except OSError:
            continue
        try:
            entry["read_only"] = bool(stat_vfs(path).f_flag & getattr(os, "ST_RDONLY", 1))
        except OSError:
            pass
    if "data" in devices:
        for name, device in devices.items():
            entries[name]["same_device_as_data"] = device == devices["data"]
    return entries


def probe(extended=False):
    if sys.platform != "darwin":
        return "unsupported-platform"
    ptr = c.c_void_p
    foundation = c.CDLL("/System/Library/Frameworks/Foundation.framework/Foundation")
    objc = c.CDLL("/usr/lib/libobjc.A.dylib")
    objc.objc_getClass.argtypes = [c.c_char_p]
    objc.objc_getClass.restype = ptr
    objc.sel_registerName.argtypes = [c.c_char_p]
    objc.sel_registerName.restype = ptr
    address = c.cast(objc.objc_msgSend, ptr).value

    def send(receiver, selector, result, argtypes=(), *args):
        method = c.CFUNCTYPE(result, ptr, ptr, *argtypes)(address)
        return method(receiver, objc.sel_registerName(selector.encode()), *args)

    metal = c.CDLL("/System/Library/Frameworks/Metal.framework/Metal")
    metal.MTLCreateSystemDefaultDevice.argtypes = []
    metal.MTLCreateSystemDefaultDevice.restype = ptr
    device = metal.MTLCreateSystemDefaultDevice()
    if not device:
        return "no-device"
    string_class = objc.objc_getClass(b"NSString")
    if not string_class:
        return "foundation-unavailable"
    shader = EXTENDED_SOURCE if extended else SOURCE
    values = expected_values(extended)
    source = send(string_class, "stringWithUTF8String:", ptr, (c.c_char_p,), shader.encode())
    name = send(string_class, "stringWithUTF8String:", ptr, (c.c_char_p,), b"lsm_probe")
    error = ptr()
    library = send(device, "newLibraryWithSource:options:error:", ptr,
                   (ptr, ptr, c.POINTER(ptr)), source, None, c.byref(error))
    if not library:
        return "shader-compile-failed"
    function = send(library, "newFunctionWithName:", ptr, (ptr,), name)
    if not function:
        return "function-unavailable"
    pipeline = send(device, "newComputePipelineStateWithFunction:error:", ptr,
                    (ptr, c.POINTER(ptr)), function, c.byref(error))
    if not pipeline:
        return "pipeline-creation-failed"
    buffer = send(device, "newBufferWithLength:options:", ptr,
                  (c.c_ulong, c.c_ulong), len(values) * 4, 0)
    queue = send(device, "newCommandQueue", ptr)
    if not buffer or not queue:
        return "resource-creation-failed"
    contents = send(buffer, "contents", ptr)
    if not contents:
        return "buffer-not-shared"
    words = (c.c_uint32 * len(values)).from_address(contents)
    for i, value in enumerate(values):
        words[i] = value ^ 0xffffffff
    command = send(queue, "commandBuffer", ptr)
    encoder = send(command, "computeCommandEncoder", ptr) if command else None
    if not encoder:
        return "encoder-creation-failed"
    send(encoder, "setComputePipelineState:", None, (ptr,), pipeline)
    send(encoder, "setBuffer:offset:atIndex:", None, (ptr, c.c_ulong, c.c_ulong), buffer, 0, 0)
    group_size = EXTENDED_GROUP_SIZE if extended else 1
    send(encoder, "dispatchThreadgroups:threadsPerThreadgroup:", None,
         (Size, Size), Size(len(values) // group_size, 1, 1), Size(group_size, 1, 1))
    send(encoder, "endEncoding", None)
    send(command, "commit", None)
    send(command, "waitUntilCompleted", None)
    status = send(command, "status", c.c_ulong)
    if status != 4:
        return "command-failed"
    return "ok" if list(words) == values else "readback-mismatch"


def stages(result):
    """Describe only stages reached by the compute probe."""
    names = ("device", "shader_compile", "pipeline", "resources", "dispatch", "gpu_readback")
    values = dict.fromkeys(names, "not-run")
    values["screen_compositing"] = "not-tested"
    failures = {
        "no-device": "device",
        "shader-compile-failed": "shader_compile",
        "function-unavailable": "pipeline",
        "pipeline-creation-failed": "pipeline",
        "resource-creation-failed": "resources",
        "buffer-not-shared": "resources",
        "encoder-creation-failed": "dispatch",
        "command-failed": "dispatch",
        "readback-mismatch": "gpu_readback",
    }
    if result == "ok":
        values.update(dict.fromkeys(names, "passed"))
    elif result in failures:
        failed = failures[result]
        for name in names:
            values[name] = "failed" if name == failed else "passed"
            if name == failed:
                break
    return values


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--timeout", type=int, default=90)
    parser.add_argument("--extended", action="store_true",
                        help="verify a 256-element, four-threadgroup compute workload")
    parser.add_argument("--worker", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args()
    if not 1 <= args.timeout <= 600:
        parser.error("timeout must be between 1 and 600 seconds")
    if args.worker:
        try:
            result = probe(args.extended)
        except (OSError, AttributeError, ValueError):
            result = "probe-error"
        print(json.dumps({"result": result, "workload": "extended" if args.extended else "basic",
                          "rgfx_gate": read_gate(),
                          "volume_observation": volume_observation(),
                          "stages": stages(result)}), flush=True)
        return int(result != "ok")
    process = subprocess.Popen([sys.executable, os.path.abspath(__file__), "--worker"]
                               + (["--extended"] if args.extended else []),
                               stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                               start_new_session=True)
    try:
        output, _ = process.communicate(timeout=args.timeout)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(process.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        process.communicate()
        print(json.dumps({"result": "timeout"}))
        return 124
    if output:
        try:
            report = json.loads(output)
            result = report["result"]
        except (ValueError, KeyError):
            result = "worker-failed"
            report = {"result": result}
    else:
        result = "worker-failed"
        report = {"result": result}
    print(json.dumps(report))
    return int(result != "ok" or process.returncode != 0)


if __name__ == "__main__":
    raise SystemExit(main())
