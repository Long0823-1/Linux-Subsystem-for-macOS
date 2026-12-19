# GoldenGate Metal verification

From the repository on the logged-in macOS guest, run

```sh
/usr/local/lib/lsm/hao-embed/python/bin/python3 tests/lsm-metal-compute-probe.py
```

The probe requests the default Metal device, compiles a small compute shader,
submits it and checks a shared-buffer readback. It reports a JSON result and,
when available, the read-only RgfxGate install status. Exit 0 means this
compute test passed on the default device. Exit 124 means it timed out.
The JSON `stages` field separates device, shader compilation, pipeline and
GPU readback. Screen compositing is explicitly reported as not tested.
A successful compute test alone does not establish WindowServer compositing,
video acceleration or full Metal API coverage.

On the isolated GoldenGate 27.2.1 fresh install, the RX 570 presentation
appeared in System Information with Metal marked supported. The actual
device request returned no device. RgfxGate reported `no-data-volume`
after both a fresh boot and a normal reboot. No Metal bundle was present.
The shader and GPU readback stages therefore remain unverified.

The upstream bundle build currently uses ad hoc signing. A supported
deployment needs an appropriately signed and authorized driver distribution.
This project does not change signature validation, Gatekeeper or approval
records to install or load a driver.
