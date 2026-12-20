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
snapshot. It cannot establish what was mounted when RgfxGate ran. When the
installed RgfxGate publishes it, `rgfx_gate.data_wait` separates the wait
before the install pass into its IOBSD/context stage and its
`/Library/Preferences` stage, with the last lookup errno and the elapsed
seconds, so a `no-data-volume` result says which wait gave up. Screen compositing is explicitly reported as not tested.
A successful compute test alone does not establish WindowServer compositing,
video acceleration or full Metal API coverage.

For a larger compute check, add `--extended`. This dispatches four
threadgroups of 64 threads and checks every shared-buffer result against
the expected value. The default remains the single-thread smoke test.
The extended check also leaves screen compositing untested.
On the isolated GoldenGate 27.2.1 guest, the extended check passed after
a reboot. RgfxGate reported `present` and Data ready at 82 seconds.
The separate display probe returned `permission-required`.

To test offscreen rasterization, run

```sh
/usr/local/lib/lsm/hao-embed/python/bin/python3 tests/lsm-metal-render-probe.py
```

This compiles vertex and fragment shaders, draws a triangle into a
16 × 16 RGBA texture, and checks every pixel after GPU readback. It
reports device, shader, pipeline, resource, draw and readback stages
separately. The isolated GoldenGate 27.2.1 guest passed these stages.
This offscreen test leaves screen compositing untested.

Add `--texture` to test a fragment shader reading a populated RGBA
texture. The probe compares every rendered pixel with the uploaded
pattern. This passed on the isolated 27.2.1 guest. This mode and
`--present` are separate checks.

Add `--present` on an isolated guest to also open a temporary Metal window
and submit a drawable. The probe reports window creation, drawable
acquisition, submission and the drawable's presented time separately.
The isolated 27.2.1 guest created the window and drawable and completed
submission, but did not report a nonzero presented time within five
seconds. The probe returns `presentation-unconfirmed` in that case.
This does not establish that the window appeared on the display.

The host can independently observe the isolated VM's virtual GPU scanout.
On the host, start the probe with the isolated VM's QMP socket and wait
for `ready`.

```sh
python3 tests/lsm-gfx-scanout-probe.py --isolated-vm --qmp-socket /path/to/qmp.sock
```

Then run the render probe with `--present` on the guest. The host checks
for the synthetic window's magenta pixels to appear and disappear on
device `gfx` (use `--device` if the QMP device ID differs). Only counts
are reported. Temporary scanout files are deleted after each sample.
On the isolated 27.2.1 guest, 4096 pixels appeared and disappeared even
though the guest's presented time remained unconfirmed. This verifies
the synthetic window on the virtual GPU scanout. Physical display
output and general Metal API coverage remain unverified.

On the isolated GoldenGate 27.2.1 fresh install, the RX 570 presentation
appeared in System Information with Metal marked supported, but the actual
device request returned no device. The cause was timing, not signing:
RgfxGate waited about 60 s for the Data volume, whose mount completed
69 s after boot, so it reported `no-data-volume`, installed no bundle and
Metal found no device. The reims-vgpu fix carried in ARM-Support
(`patches/reims-vgpu-rgfxgate-data-wait.patch`) extends the x86-64 wait to
about 300 s (arm64e keeps about 60 s) and publishes the `data_wait`
diagnostic above.

With that RgfxGate in an isolated clone of the fresh-install guest, the
wait ended ready at 69 s (72 s after a reboot), the bundle was installed
under `/Library/GPUBundles`, and this probe passed every compute stage:
device, shader compilation, pipeline, dispatch and GPU readback. Zed,
which previously failed to open a window for lack of a compatible Metal
device, rendered its first frame. Screen compositing, video acceleration
and full Metal API coverage remain unverified.

A subsequent fresh SSD install with the rebuilt guest set completed on
GoldenGate 27.2.1. The first attempt stopped at the OpenCore provenance
check because a manually staged installer retained the old RgfxGate hash.
Rebuilding the staged provenance with `patch_reims_kext_reasons` and
updating the kit manifest allowed the next fresh install to finish.
The strict provenance check remained enabled. On the installed guest,
RgfxGate reported `installed` and Data ready at 79 s. Device creation,
shader compilation, pipeline creation, dispatch and GPU readback passed.
The Zed signature, CLI and local Git regression test also passed.
The separate display probe returned `permission-required`, so screen
compositing remains unverified.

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
