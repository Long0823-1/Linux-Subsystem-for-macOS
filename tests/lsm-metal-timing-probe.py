#!/usr/bin/env python3
"""Measure Metal/OpenGL/display hardware-acceleration timings on macOS.

Run inside the GoldenGate guest with a real Python (the guest has no
Command Line Tools, so /usr/bin/python3 is a stub; the hao-embed
toolchain Python works):

  /usr/local/lib/lsm/hao-embed/python/bin/python3 tests/lsm-metal-timing-probe.py

Prints one JSON object: device properties, shader-compile cold/warm
cost, compute dispatch wall/GPU time, 1920x1080 render frame time,
shared-buffer copy bandwidth, OpenGL accelerated-renderer presence and
the display mode. Compare runs before/after a graphics change with
the same guest state; preparer-queue load skews wall times.
"""
import ctypes as c, json, time, uuid

import sys as _sys
if _sys.platform != "darwin":
    print(json.dumps({"result": "unsupported-platform"}))
    raise SystemExit(0)
ptr = c.c_void_p
objc = c.CDLL("/usr/lib/libobjc.A.dylib")
objc.objc_getClass.argtypes = [c.c_char_p]; objc.objc_getClass.restype = ptr
objc.sel_registerName.argtypes = [c.c_char_p]; objc.sel_registerName.restype = ptr
_addr = c.cast(objc.objc_msgSend, ptr).value
def send(r, sel, res, argtypes=(), *args):
    return c.CFUNCTYPE(res, ptr, ptr, *argtypes)(_addr)(r, objc.sel_registerName(sel.encode()), *args)
def nsstr(s):
    cls = objc.objc_getClass(b"NSString")
    return send(cls, "stringWithUTF8String:", ptr, (c.c_char_p,), s.encode())
def tostr(o):
    if not o: return None
    u = send(o, "UTF8String", c.c_char_p)
    return u.decode() if u else None

out = {}
import sys
metal = c.CDLL("/System/Library/Frameworks/Metal.framework/Metal")
metal.MTLCreateSystemDefaultDevice.restype = ptr
t0 = time.perf_counter(); dev = metal.MTLCreateSystemDefaultDevice(); t1 = time.perf_counter()
out["device_create_ms"] = round((t1-t0)*1000, 2)
assert dev, "no Metal device"
out["device_name"] = tostr(send(dev, "name", ptr))
for sel, key in [("recommendedMaxWorkingSetSize","recommended_max_working_set"),
                 ("maxBufferLength","max_buffer_length"),
                 ("maxThreadgroupMemoryLength","max_threadgroup_mem")]:
    out[key] = send(dev, sel, c.c_ulonglong)
for sel, key in [("hasUnifiedMemory","unified_memory"),("isLowPower","low_power"),
                 ("isHeadless","headless"),("isRemovable","removable")]:
    out[key] = bool(send(dev, sel, c.c_bool))
# MTLGPUFamily: Apple1=1001.. Apple9=1009, Mac1=2001, Mac2=2002, Common1=3001..
fams = []
for fam in list(range(1001,1010))+[2001,2002,3001,3002,3003,4001,4002,5001]:
    if send(dev, "supportsFamily:", c.c_bool, (c.c_long,), fam): fams.append(fam)
out["gpu_families"] = fams

COMPUTE = """
#include <metal_stdlib>
using namespace metal;
kernel void k(device float *buf [[buffer(0)]], constant uint &iters [[buffer(1)]],
              uint i [[thread_position_in_grid]]) {
  float x = buf[i];
  for (uint n = 0; n < iters; n++) x = x * 1.0000001f + 0.0000001f;
  buf[i] = x;
}
// MARKER
"""
def compile_lib(src):
    err = ptr()
    lib = send(dev, "newLibraryWithSource:options:error:", ptr,
               (ptr, ptr, c.POINTER(ptr)), nsstr(src), None, c.byref(err))
    return lib

cold = []
for i in range(3):
    src = COMPUTE.replace("MARKER", f"cold {uuid.uuid4()}")
    t0 = time.perf_counter(); lib = compile_lib(src); t1 = time.perf_counter()
    assert lib; cold.append(round((t1-t0)*1000,1))
out["shader_compile_cold_ms"] = cold
warm = []
for i in range(3):
    t0 = time.perf_counter(); lib = compile_lib(COMPUTE); t1 = time.perf_counter()
    warm.append(round((t1-t0)*1000,1))
out["shader_compile_warm_ms"] = warm

fn = send(lib, "newFunctionWithName:", ptr, (ptr,), nsstr("k"))
err = ptr()
t0 = time.perf_counter()
pipe = send(dev, "newComputePipelineStateWithFunction:error:", ptr, (ptr, c.POINTER(ptr)), fn, c.byref(err))
out["pipeline_create_ms"] = round((time.perf_counter()-t0)*1000,1)
out["max_threads_per_threadgroup"] = send(pipe, "maxTotalThreadsPerThreadgroup", c.c_ulong)
queue = send(dev, "newCommandQueue", ptr)

class Size(c.Structure):
    _fields_ = [("w", c.c_ulong), ("h", c.c_ulong), ("d", c.c_ulong)]

N = 1 << 22  # 4M floats = 16MB
buf = send(dev, "newBufferWithLength:options:", ptr, (c.c_ulong, c.c_ulong), N*4, 0)
contents = send(buf, "contents", ptr)
arr = (c.c_float * N).from_address(contents)
for i in range(0, N, 4096): arr[i] = 1.0

def dispatch(iters, reps):
    walls, gpus = [], []
    it = c.c_uint(iters)
    for _r in range(reps):
        cmd = send(queue, "commandBuffer", ptr)
        enc = send(cmd, "computeCommandEncoder", ptr)
        send(enc, "setComputePipelineState:", None, (ptr,), pipe)
        send(enc, "setBuffer:offset:atIndex:", None, (ptr, c.c_ulong, c.c_ulong), buf, 0, 0)
        send(enc, "setBytes:length:atIndex:", None, (ptr, c.c_ulong, c.c_ulong),
             c.addressof(it), 4, 1)
        send(enc, "dispatchThreadgroups:threadsPerThreadgroup:", None, (Size, Size),
             Size(N//256,1,1), Size(256,1,1))
        send(enc, "endEncoding", None)
        t0 = time.perf_counter(); send(cmd, "commit", None)
        send(cmd, "waitUntilCompleted", None); t1 = time.perf_counter()
        assert send(cmd, "status", c.c_ulong) == 4
        walls.append((t1-t0)*1000)
        gs = send(cmd, "GPUStartTime", c.c_double); ge = send(cmd, "GPUEndTime", c.c_double)
        if ge > gs > 0: gpus.append((ge-gs)*1000)
    return walls, gpus

# empty/small dispatch overhead
w, g = dispatch(1, 20)
out["dispatch_4M_x1_wall_ms_min"] = round(min(w),3)
out["dispatch_4M_x1_wall_ms_med"] = round(sorted(w)[len(w)//2],3)
if g: out["dispatch_4M_x1_gpu_ms_min"] = round(min(g),3)
# heavy: 4M threads x 256 FMA = ~2.1 GFLOP per dispatch
w, g = dispatch(256, 10)
best = min(g) if g else min(w)
out["compute_4Mx256_wall_ms"] = [round(x,1) for x in w]
if g: out["compute_4Mx256_gpu_ms"] = [round(x,1) for x in g]
out["compute_gflops_best"] = round(2.0*N*256/(best/1000)/1e9, 1)
# readback copy 16MB via contents memcpy (shared buffer)
import ctypes.util
libc = c.CDLL(None)
libc.memcpy.argtypes=[ptr,ptr,c.c_ulong]; libc.memcpy.restype=ptr
dst = (c.c_char * (N*4))()
t0 = time.perf_counter()
for _ in range(10): libc.memcpy(c.addressof(dst), contents, N*4)
out["shared_buffer_memcpy_16MB_ms"] = round((time.perf_counter()-t0)*100,2)

# ---- render 1920x1080 fragment-heavy ----
RENDER = """
#include <metal_stdlib>
using namespace metal;
struct V { float4 p [[position]]; };
vertex V vs(uint id [[vertex_id]]) {
  float2 xy[3] = {float2(-1,-1), float2(3,-1), float2(-1,3)};
  V v; v.p = float4(xy[id], 0, 1); return v;
}
fragment float4 fs(V in [[stage_in]], constant uint &iters [[buffer(0)]]) {
  float x = in.p.x * 0.001f;
  for (uint n = 0; n < iters; n++) x = x * 1.0000001f + 0.0000001f;
  return float4(x, x*0.5f, 0.25f, 1.0f);
}
"""
rlib = compile_lib(RENDER); assert rlib
vs = send(rlib, "newFunctionWithName:", ptr, (ptr,), nsstr("vs"))
fs = send(rlib, "newFunctionWithName:", ptr, (ptr,), nsstr("fs"))
# MTLRenderPipelineDescriptor
desc_cls = objc.objc_getClass(b"MTLRenderPipelineDescriptor")
desc = send(send(desc_cls, "alloc", ptr), "init", ptr)
send(desc, "setVertexFunction:", None, (ptr,), vs)
send(desc, "setFragmentFunction:", None, (ptr,), fs)
atts = send(desc, "colorAttachments", ptr)
att0 = send(atts, "objectAtIndexedSubscript:", ptr, (c.c_ulong,), 0)
send(att0, "setPixelFormat:", None, (c.c_ulong,), 80)  # BGRA8Unorm
err = ptr()
rpipe = send(dev, "newRenderPipelineStateWithDescriptor:error:", ptr,
             (ptr, c.POINTER(ptr)), desc, c.byref(err))
assert rpipe, "render pipeline failed"
# texture descriptor 1920x1080 render target
td_cls = objc.objc_getClass(b"MTLTextureDescriptor")
td = send(td_cls, "texture2DDescriptorWithPixelFormat:width:height:mipmapped:", ptr,
          (c.c_ulong, c.c_ulong, c.c_ulong, c.c_bool), 80, 1920, 1080, False)
send(td, "setUsage:", None, (c.c_ulong,), 4 | 1)  # renderTarget|shaderRead
send(td, "setStorageMode:", None, (c.c_ulong,), 2)  # private
tex = send(dev, "newTextureWithDescriptor:", ptr, (ptr,), td)
assert tex
def render_frames(iters, frames):
    walls, gpus = [], []
    it = c.c_uint(iters)
    for _ in range(frames):
        rpd_cls = objc.objc_getClass(b"MTLRenderPassDescriptor")
        rpd = send(rpd_cls, "renderPassDescriptor", ptr)
        catts = send(rpd, "colorAttachments", ptr)
        ca = send(catts, "objectAtIndexedSubscript:", ptr, (c.c_ulong,), 0)
        send(ca, "setTexture:", None, (ptr,), tex)
        send(ca, "setLoadAction:", None, (c.c_ulong,), 2)  # clear
        send(ca, "setStoreAction:", None, (c.c_ulong,), 1)  # store
        cmd = send(queue, "commandBuffer", ptr)
        enc = send(cmd, "renderCommandEncoderWithDescriptor:", ptr, (ptr,), rpd)
        send(enc, "setRenderPipelineState:", None, (ptr,), rpipe)
        send(enc, "setFragmentBytes:length:atIndex:", None, (ptr, c.c_ulong, c.c_ulong),
             c.addressof(it), 4, 0)
        send(enc, "drawPrimitives:vertexStart:vertexCount:", None,
             (c.c_ulong, c.c_ulong, c.c_ulong), 3, 0, 3)  # triangle
        send(enc, "endEncoding", None)
        t0 = time.perf_counter(); send(cmd, "commit", None)
        send(cmd, "waitUntilCompleted", None); t1 = time.perf_counter()
        assert send(cmd, "status", c.c_ulong) == 4
        walls.append((t1-t0)*1000)
        gs = send(cmd, "GPUStartTime", c.c_double); ge = send(cmd, "GPUEndTime", c.c_double)
        if ge > gs > 0: gpus.append((ge-gs)*1000)
    return walls, gpus
w, g = render_frames(1, 30)
out["render_1080p_light_wall_ms_min"] = round(min(w),3)
out["render_1080p_light_wall_ms_med"] = round(sorted(w)[len(w)//2],3)
if g: out["render_1080p_light_gpu_ms_min"] = round(min(g),3)
w, g = render_frames(64, 20)
best = min(g) if g else min(w)
out["render_1080p_x64_wall_ms_min"] = round(min(w),2)
if g: out["render_1080p_x64_gpu_ms_min"] = round(min(g),2)
out["render_1080p_x64_gflops_best"] = round(2.0*1920*1080*64/(best/1000)/1e9,1)


# Small/private dispatches isolate fixed submission overhead from the
# shared-buffer synchronisation cost measured above (a 16 MiB shared
# buffer dispatch costs ~10x a private one on the paravirtual GPU).
def dispatch_small(n, options, reps=20):
    small = send(dev, "newBufferWithLength:options:", ptr,
                 (c.c_ulong, c.c_ulong), n * 4, options)
    it = c.c_uint(1)
    walls = []
    for _ in range(reps):
        cmd = send(queue, "commandBuffer", ptr)
        enc = send(cmd, "computeCommandEncoder", ptr)
        send(enc, "setComputePipelineState:", None, (ptr,), pipe)
        send(enc, "setBuffer:offset:atIndex:", None,
             (ptr, c.c_ulong, c.c_ulong), small, 0, 0)
        send(enc, "setBytes:length:atIndex:", None,
             (ptr, c.c_ulong, c.c_ulong), c.addressof(it), 4, 1)
        tg = 256 if n >= 256 else n
        send(enc, "dispatchThreadgroups:threadsPerThreadgroup:", None,
             (Size, Size), Size(max(1, n // tg), 1, 1), Size(tg, 1, 1))
        send(enc, "endEncoding", None)
        t0 = time.perf_counter(); send(cmd, "commit", None)
        send(cmd, "waitUntilCompleted", None)
        walls.append((time.perf_counter() - t0) * 1000)
    return round(min(walls), 3)

out["dispatch_256_private_wall_ms_min"] = dispatch_small(256, 32)
out["dispatch_4M_private_wall_ms_min"] = dispatch_small(1 << 22, 32)

# ---- OpenGL accelerated? ----
try:
    gl = c.CDLL("/System/Library/Frameworks/OpenGL.framework/OpenGL")
    # CGLChoosePixelFormat attribs: kCGLPFAAccelerated=73, kCGLPFAColorSize=8,32, 0
    attribs = (c.c_int * 4)(73, 8, 32, 0)
    pix = ptr(); npix = c.c_int()
    gl.CGLChoosePixelFormat.argtypes = [ptr, c.POINTER(ptr), c.POINTER(c.c_int)]
    err = gl.CGLChoosePixelFormat(attribs, c.byref(pix), c.byref(npix))
    out["opengl_accelerated_pixelformat"] = {"err": err, "count": npix.value}
    if pix:
        # kCGLPFAAccelerated value via CGLDescribePixelFormat(pix,0,73,&v)
        v = c.c_int()
        gl.CGLDescribePixelFormat.argtypes = [ptr, c.c_int, c.c_int, c.POINTER(c.c_int)]
        gl.CGLDescribePixelFormat(pix, 0, 73, c.byref(v))
        out["opengl_accelerated_value"] = v.value
        # renderer id 70? kCGLPFARendererID=70
        gl.CGLDescribePixelFormat(pix, 0, 70, c.byref(v))
        out["opengl_renderer_id"] = hex(v.value & 0xffffffff)
except Exception as e:
    out["opengl_error"] = str(e)

# ---- display refresh ----
try:
    cg = c.CDLL("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics")
    cg.CGMainDisplayID.restype = c.c_uint32
    did = cg.CGMainDisplayID()
    cg.CGDisplayCopyDisplayMode.argtypes = [c.c_uint32]; cg.CGDisplayCopyDisplayMode.restype = ptr
    mode = cg.CGDisplayCopyDisplayMode(did)
    cg.CGDisplayModeGetRefreshRate.argtypes = [ptr]; cg.CGDisplayModeGetRefreshRate.restype = c.c_double
    cg.CGDisplayModeGetWidth.argtypes = [ptr]; cg.CGDisplayModeGetWidth.restype = c.c_ulong
    cg.CGDisplayModeGetHeight.argtypes = [ptr]; cg.CGDisplayModeGetHeight.restype = c.c_ulong
    cg.CGDisplayModeGetPixelWidth.argtypes = [ptr]; cg.CGDisplayModeGetPixelWidth.restype = c.c_ulong
    out["display"] = {"refresh_hz": cg.CGDisplayModeGetRefreshRate(mode),
                      "points": [cg.CGDisplayModeGetWidth(mode), cg.CGDisplayModeGetHeight(mode)],
                      "pixels_w": cg.CGDisplayModeGetPixelWidth(mode)}
except Exception as e:
    out["display_error"] = str(e)

print(json.dumps(out, indent=1))
