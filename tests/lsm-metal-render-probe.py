#!/usr/bin/env python3
"""Verify an offscreen Metal render and texture readback on macOS."""
import argparse
import ctypes as c
import json
import os
import signal
import subprocess
import sys
import time

WIDTH = HEIGHT = 16
PIXEL = bytes((255, 0, 255, 255))
SOURCE = """
#include <metal_stdlib>
using namespace metal;
vertex float4 vertex_probe(uint i [[vertex_id]]) {
    const float2 p[3] = {float2(-1, -1), float2(3, -1), float2(-1, 3)};
    return float4(p[i], 0, 1);
}
fragment float4 fragment_probe() { return float4(1, 0, 1, 1); }
"""
TEXTURE_SOURCE = """
#include <metal_stdlib>
using namespace metal;
vertex float4 vertex_probe(uint i [[vertex_id]]) {
    const float2 p[3] = {float2(-1, -1), float2(3, -1), float2(-1, 3)};
    return float4(p[i], 0, 1);
}
fragment float4 fragment_probe(float4 pos [[position]],
                               texture2d<float, access::read> image [[texture(0)]]) {
    return image.read(uint2(pos.xy));
}
"""
STAGES = ("device", "shader_compile", "pipeline", "resources", "draw", "texture_readback")


class Origin(c.Structure):
    _fields_ = [(name, c.c_ulong) for name in ("x", "y", "z")]


class Size(c.Structure):
    _fields_ = [(name, c.c_ulong) for name in ("width", "height", "depth")]


class Region(c.Structure):
    _fields_ = [("origin", Origin), ("size", Size)]


class PointF(c.Structure):
    _fields_ = [("x", c.c_double), ("y", c.c_double)]


class SizeF(c.Structure):
    _fields_ = [("width", c.c_double), ("height", c.c_double)]


class RectF(c.Structure):
    _fields_ = [("origin", PointF), ("size", SizeF)]


def present_window(send, objc, device, queue, pipeline):
    """Submit a drawable to a temporary window without capturing the screen."""
    stages = dict.fromkeys(("window", "drawable", "submit", "presented_time"), "not-run")
    def failed(stage):
        stages[stage] = "failed"
        return stages

    c.CDLL("/System/Library/Frameworks/AppKit.framework/AppKit")
    c.CDLL("/System/Library/Frameworks/QuartzCore.framework/QuartzCore")
    ptr = c.c_void_p
    cls = objc.objc_getClass
    app = send(cls(b"NSApplication"), "sharedApplication", ptr)
    send(app, "setActivationPolicy:", c.c_bool, (c.c_long,), 1)
    send(app, "finishLaunching", None)
    window = send(send(cls(b"NSWindow"), "alloc", ptr),
                  "initWithContentRect:styleMask:backing:defer:", ptr,
                  (RectF, c.c_ulong, c.c_ulong, c.c_bool),
                  RectF(PointF(100, 100), SizeF(64, 64)), 0, 2, False)
    if not window:
        return failed("window")
    try:
        send(window, "setReleasedWhenClosed:", None, (c.c_bool,), False)
        view = send(window, "contentView", ptr)
        layer = send(cls(b"CAMetalLayer"), "layer", ptr)
        if not view or not layer:
            return failed("window")
        send(layer, "setDevice:", None, (ptr,), device)
        send(layer, "setPixelFormat:", None, (c.c_ulong,), 70)
        send(layer, "setDrawableSize:", None, (SizeF,), SizeF(64, 64))
        send(view, "setWantsLayer:", None, (c.c_bool,), True)
        send(view, "setLayer:", None, (ptr,), layer)
        send(window, "orderFrontRegardless", None)
        send(window, "displayIfNeeded", None)
        stages["window"] = "passed"
        loop = send(cls(b"NSRunLoop"), "currentRunLoop", ptr)
        def pump(seconds):
            date = send(cls(b"NSDate"), "dateWithTimeIntervalSinceNow:", ptr,
                        (c.c_double,), seconds)
            send(loop, "runUntilDate:", None, (ptr,), date)
        pump(0.5)
        drawable = send(layer, "nextDrawable", ptr)
        texture = send(drawable, "texture", ptr) if drawable else None
        if not texture:
            return failed("drawable")
        stages["drawable"] = "passed"
        render = send(cls(b"MTLRenderPassDescriptor"), "renderPassDescriptor", ptr)
        attachments = send(render, "colorAttachments", ptr)
        color = send(attachments, "objectAtIndexedSubscript:", ptr, (c.c_ulong,), 0)
        send(color, "setTexture:", None, (ptr,), texture)
        send(color, "setLoadAction:", None, (c.c_ulong,), 0)
        send(color, "setStoreAction:", None, (c.c_ulong,), 1)
        command = send(queue, "commandBuffer", ptr)
        encoder = send(command, "renderCommandEncoderWithDescriptor:", ptr, (ptr,), render)
        if not encoder:
            return failed("submit")
        send(encoder, "setRenderPipelineState:", None, (ptr,), pipeline)
        send(encoder, "drawPrimitives:vertexStart:vertexCount:", None,
             (c.c_ulong, c.c_ulong, c.c_ulong), 3, 0, 3)
        send(encoder, "endEncoding", None)
        send(command, "presentDrawable:", None, (ptr,), drawable)
        send(command, "commit", None)
        send(command, "waitUntilCompleted", None)
        if send(command, "status", c.c_ulong) != 4:
            return failed("submit")
        stages["submit"] = "passed"
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            if send(drawable, "presentedTime", c.c_double) > 0:
                stages["presented_time"] = "passed"
                return stages
            pump(0.2)
        stages["presented_time"] = "unconfirmed"
        return stages
    finally:
        send(window, "close", None)


def pixels_match(data):
    return data == PIXEL * (WIDTH * HEIGHT)


def texture_pattern():
    return bytes(channel for y in range(HEIGHT) for x in range(WIDTH)
                 for channel in (x * 17, y * 17, (x ^ y) * 17, 255))


def presentation_confirmed(stages):
    return all(stages.get(stage) == "passed"
               for stage in ("window", "drawable", "submit", "presented_time"))


def probe(present=False, texture_check=False):
    stages = dict.fromkeys(STAGES, "not-run")
    stages["screen_compositing"] = "not-tested"
    stages["window_presentation"] = "not-tested"

    def failed(stage):
        stages[stage] = "failed"
        return {"result": "failed", "stages": stages}

    if sys.platform != "darwin":
        return {"result": "unsupported-platform", "stages": stages}
    ptr = c.c_void_p
    c.CDLL("/System/Library/Frameworks/Foundation.framework/Foundation")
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
        return failed("device")
    stages["device"] = "passed"
    string_class = objc.objc_getClass(b"NSString")
    def string(value):
        return send(string_class, "stringWithUTF8String:", ptr, (c.c_char_p,), value.encode())
    error = ptr()
    library = send(device, "newLibraryWithSource:options:error:", ptr,
                   (ptr, ptr, c.POINTER(ptr)),
                   string(TEXTURE_SOURCE if texture_check else SOURCE), None, c.byref(error))
    if not library:
        return failed("shader_compile")
    stages["shader_compile"] = "passed"
    vertex = send(library, "newFunctionWithName:", ptr, (ptr,), string("vertex_probe"))
    fragment = send(library, "newFunctionWithName:", ptr, (ptr,), string("fragment_probe"))
    descriptor = send(objc.objc_getClass(b"MTLRenderPipelineDescriptor"), "new", ptr)
    if not vertex or not fragment or not descriptor:
        return failed("pipeline")
    send(descriptor, "setVertexFunction:", None, (ptr,), vertex)
    send(descriptor, "setFragmentFunction:", None, (ptr,), fragment)
    attachments = send(descriptor, "colorAttachments", ptr)
    color = send(attachments, "objectAtIndexedSubscript:", ptr, (c.c_ulong,), 0)
    send(color, "setPixelFormat:", None, (c.c_ulong,), 70)  # RGBA8Unorm
    pipeline = send(device, "newRenderPipelineStateWithDescriptor:error:", ptr,
                    (ptr, c.POINTER(ptr)), descriptor, c.byref(error))
    if not pipeline:
        return failed("pipeline")
    stages["pipeline"] = "passed"
    texture_desc = send(objc.objc_getClass(b"MTLTextureDescriptor"),
                        "texture2DDescriptorWithPixelFormat:width:height:mipmapped:", ptr,
                        (c.c_ulong, c.c_ulong, c.c_ulong, c.c_bool), 70, WIDTH, HEIGHT, False)
    send(texture_desc, "setStorageMode:", None, (c.c_ulong,), 0)  # shared
    send(texture_desc, "setUsage:", None, (c.c_ulong,), 4)  # render target
    texture = send(device, "newTextureWithDescriptor:", ptr, (ptr,), texture_desc)
    queue = send(device, "newCommandQueue", ptr)
    if not texture or not queue:
        return failed("resources")
    input_texture = None
    if texture_check:
        source_desc = send(objc.objc_getClass(b"MTLTextureDescriptor"),
                           "texture2DDescriptorWithPixelFormat:width:height:mipmapped:", ptr,
                           (c.c_ulong, c.c_ulong, c.c_ulong, c.c_bool), 70, WIDTH, HEIGHT, False)
        send(source_desc, "setStorageMode:", None, (c.c_ulong,), 0)
        send(source_desc, "setUsage:", None, (c.c_ulong,), 1)  # shader read
        input_texture = send(device, "newTextureWithDescriptor:", ptr, (ptr,), source_desc)
        if not input_texture:
            return failed("resources")
        data = texture_pattern()
        source_bytes = (c.c_ubyte * len(data)).from_buffer_copy(data)
        send(input_texture, "replaceRegion:mipmapLevel:withBytes:bytesPerRow:", None,
             (Region, c.c_ulong, ptr, c.c_ulong),
             Region(Origin(0, 0, 0), Size(WIDTH, HEIGHT, 1)), 0, source_bytes, WIDTH * 4)
    stages["resources"] = "passed"
    render = send(objc.objc_getClass(b"MTLRenderPassDescriptor"), "renderPassDescriptor", ptr)
    attachments = send(render, "colorAttachments", ptr)
    color = send(attachments, "objectAtIndexedSubscript:", ptr, (c.c_ulong,), 0)
    send(color, "setTexture:", None, (ptr,), texture)
    send(color, "setLoadAction:", None, (c.c_ulong,), 0)  # don't care
    send(color, "setStoreAction:", None, (c.c_ulong,), 1)  # store
    command = send(queue, "commandBuffer", ptr)
    encoder = send(command, "renderCommandEncoderWithDescriptor:", ptr, (ptr,), render)
    if not encoder:
        return failed("draw")
    send(encoder, "setRenderPipelineState:", None, (ptr,), pipeline)
    if input_texture:
        send(encoder, "setFragmentTexture:atIndex:", None, (ptr, c.c_ulong), input_texture, 0)
    send(encoder, "drawPrimitives:vertexStart:vertexCount:", None,
         (c.c_ulong, c.c_ulong, c.c_ulong), 3, 0, 3)
    send(encoder, "endEncoding", None)
    send(command, "commit", None)
    send(command, "waitUntilCompleted", None)
    if send(command, "status", c.c_ulong) != 4:
        return failed("draw")
    stages["draw"] = "passed"
    output = (c.c_ubyte * (WIDTH * HEIGHT * 4))()
    send(texture, "getBytes:bytesPerRow:fromRegion:mipmapLevel:", None,
         (ptr, c.c_ulong, Region, c.c_ulong), output, WIDTH * 4,
         Region(Origin(0, 0, 0), Size(WIDTH, HEIGHT, 1)), 0)
    if not (bytes(output) == texture_pattern() if texture_check else pixels_match(bytes(output))):
        return failed("texture_readback")
    stages["texture_readback"] = "passed"
    if present:
        presentation = present_window(send, objc, device, queue, pipeline)
        stages["window_presentation"] = presentation
        if not presentation_confirmed(presentation):
            return {"result": "presentation-unconfirmed", "stages": stages}
    return {"result": "ok", "stages": stages}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--timeout", type=int, default=90)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--present", action="store_true", help="also present a temporary Metal window")
    mode.add_argument("--texture", action="store_true", help="verify fragment texture reads")
    parser.add_argument("--worker", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args()
    if not 1 <= args.timeout <= 600:
        parser.error("timeout must be between 1 and 600 seconds")
    if args.worker:
        try:
            report = probe(args.present, args.texture)
        except (OSError, AttributeError, ValueError):
            report = {"result": "probe-error"}
        print(json.dumps(report), flush=True)
        return int(report["result"] != "ok")
    process = subprocess.Popen([sys.executable, os.path.abspath(__file__), "--worker"]
                               + (["--present"] if args.present else [])
                               + (["--texture"] if args.texture else []),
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
    try:
        report = json.loads(output)
    except ValueError:
        report = {"result": "worker-failed"}
    print(json.dumps(report))
    return int(process.returncode != 0 or report.get("result") != "ok")


if __name__ == "__main__":
    raise SystemExit(main())
