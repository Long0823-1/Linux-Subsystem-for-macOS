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
GPU readback. On macOS, `volume_observation` reports whether the root,
Data and Library/Preferences paths currently exist, are directories, are
read-only and report the same device ID as the Data path. This is a post-boot
snapshot. It cannot establish what was mounted when RgfxGate ran. Screen compositing is explicitly reported as not tested.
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

## Display compositing

On an isolated guest only, the optional display probe can check whether a
synthetic AppKit window appears in a primary-display capture.

```sh
/usr/local/lib/lsm/hao-embed/python/bin/python3 tests/lsm-display-compositing-probe.py --isolated-display
```

The probe first checks Screen Recording permission. If it reports
`permission-required`, grant permission through macOS System Settings if
appropriate, then rerun in the logged-in session. The probe never requests or
changes permission. It temporarily captures the primary display before and
after opening its own window. Captures can contain other visible content and
are removed when the probe exits, including on timeout. Use a clean isolated
guest. No screenshots are included in the report.

A pass indicates the synthetic window was observed in the display capture.
It does not establish that Metal or the virtual GPU performed compositing.
Run the compute probe separately to verify device creation and GPU readback.
