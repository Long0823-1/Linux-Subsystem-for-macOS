# arm64-only .app support on GoldenGate (hao-embed方式)

GoldenGate translates arm64 code (HaoExec), and direct exec of an
arm64-only app works. LaunchServices, however, inspects the bundle's
main executable architecture and refuses arm64-only bundles on the
x86_64 guest. The old fix (rename the real executable to
`<name>.lsm-arm64`, install an x86_64 launcher stub, re-sign ad hoc
without entitlements, clear quarantine) launched apps but dropped
sandbox container, App Groups, Keychain groups and TCC identity.
It is retired.

Current design (Phase 1 of
`arm64-entitlement-identity-design-20261217.md`): **hao-embed
in-place + identity registry**.

- `lsm-arm64-watcher.py` (user LaunchAgent `com.lsm.arm64-fixer`,
  RunAtLoad + WatchPaths + 1-minute poll -- WatchPaths alone missed
  a Finder copy into `/Applications` on 2026-12-22, leaving VS Code
  unprepared with only Finder's "not supported" error visible;
  `lsm-arm64-fixer.sh`
  is a compatibility shim) scans `/Applications` and
  `~/Applications`, detects arm64-only bundles and updates, and
  drops a JSON request into the sticky request directory. It never
  modifies a bundle or the registry itself.
  When a newly copied app has an incomplete seal, the watcher retries
  briefly. The preparer independently verifies the original resource seal
  before modifying a signed bundle and holds incomplete or invalid seals.
- `lsm-arm64-preparer.py` (root LaunchDaemon
  `com.lsm.arm64-preparer`) checks the request queue at load and every
  30 seconds. Periodic checks avoid missed filesystem notifications and
  repeated launches from permission changes to the queue directory.
  It is the security boundary: path
  normalization under allowed roots with no symlink components,
  original-signature verification (`anchor trusted` required for
  identity registration; unsigned/ad-hoc apps claiming restricted
  entitlements are held), descriptor-read snapshots with TOCTOU
  checks, set-ID/hardlink refusal.
- Embed order is fixed and measured: **nested members first**
  (Helpers, PlugIns/*.appex, XPCServices/*.xpc,
  Library/LoginItems/*.app), **then CodeResources is edited**
  (hashes updated, helper requirement rewritten to the fat
  designated requirement `cdhash H"<stub>" or cdhash H"<arm>"`),
  **then the main executable** so hao-embed binds slot -3 to the
  updated CodeResources. No re-signing after embed, ever: it
  re-signs both fat slices, changes the arm cdhash, and hao refuses
  the stub on `__hao_slice` mismatch. The preparer verifies the arm
  cdhash is unchanged after install and rolls back otherwise.
- Originals are kept content-addressed under
  `/Library/Application Support/LSM/arm64-originals`;
  `revert` restores executables and CodeResources byte-for-byte.
  Revert first checks recorded backups and current executable signatures.
  It refuses changed executables and symlinked paths before restoring files.
  App updates are re-embedded with a registry generation bump;
  still-embedded nested members keep their rows.
- The root-owned registry
  `/Library/Application Support/LSM/hao-app-identities` maps stub
  cdhash → arm cdhash, arch, path, bundle ID, signing identifier,
  team ID, entitlement/profile hashes, hao-runtime commit and
  generation, for the Security.framework requirement bridge.
  Duplicate stub cdhashes and identity chains are rejected. (hao's
  current `installed-identities` reader only accepts
  Xcode/Library-Developer paths, so third-party rows are not
  written there; widening that reader is the bridge half of
  Phase 1.)
- Queue bounds (run37: duplicates grew the queue 42 -> 47 and each
  duplicate re-verified every member): request filenames are
  deterministic per (uid, action, app), so an already-queued app
  cannot be queued twice; the preparer collapses identical queued
  requests (including random-named ones from older watchers) into
  one prepare; the watcher suppresses re-requests for an unchanged
  bundle (embedded/universal at most daily, arm64-only holds retried
  every 5 minutes, any bundle or toolchain change re-requests at
  once); and an already-current bundle whose member/CodeResources
  content hashes and whole-bundle stat fingerprint match the state
  recorded after full verification skips codesign re-verification.
  A tampered or fake-stub member changes the content hash, so it
  still takes the full path and is refused.
- Existing TCC grants are migrated to the fat DR's csreq following
  the `lsm-tcc-grant.sh` pattern (csreq generation + TCC.db update
  of already-granted rows only; no new grants). DR extraction from
  the embedded app is not used (measured OBS: `codesign -d -r-`
  fails and `spctl` rejects embedded apps; neither is a gate).
- Quarantine is never cleared silently: a quarantined bundle is
  held (`quarantine-pending`) until `approve-quarantine` records a
  root approval bound to the exact executable bytes and quarantine
  value. The watcher surfaces that hold as an approval dialog in
  the user's GUI session; approving runs `approve-and-prepare`
  under macOS administrator authentication, so the approval record
  and the embed run back to back under the preparer lock in one
  process (no re-queue for the daemon poll -- that left VS Code
  unopenable and invisible for ~70 s, measured 2026-12-22). The
  dialog says to wait until preparation finishes, and a completion
  dialog follows a successful embed. Re-prompts for unchanged
  bytes are cooled down per outcome (approved: never, declined:
  a day, dialog timeout / prepare failure: 30 minutes,
  failed/cancelled password: 5 minutes), at most one dialog per
  watcher run.
- Fallback policy: if hao-embed is unavailable or fails,
  entitlement-claiming apps are **held with a warning** — never
  rename-fallback'ed. Entitlement-less apps may use the old rename
 方式 only with explicit opt-in (`LSM_ARM64_RENAME_FALLBACK=1`).
- Guest toolchain (`/usr/local/lib/lsm/hao-embed`): hao-embed +
  modules, `build/hao-stub`, `build/front/stub.o`, `libhao` pair,
  `bin/ld64.lld` with a clang-driver shim (`toolchain/clang`),
  bundled python runtime, `sdk/libSystem.tbd`. Assembly and
  freshness gate: `packaging/linux/fetch-hao-embed-toolchain.sh`,
  `toolchain-manifest.json`, `goldengate-kit-check.py`
  (toolchain commit must equal kit hao-runtime commit).
- Everything is a no-op without `/usr/libexec/hao` (Tahoe).

Status: preparer/watcher/registry/CodeResources/TCC-migration/
quarantine logic and all install wiring (fresh-install payload,
offline-setup, offline-repair, guest-agent install, agent ISO) are
implemented with unit tests (`tests/lsm-arm64-preparer-tests.py`).
The toolchain build-product inputs (hao-stub/stub.o/libhao,
ld64.lld, python runtime, libSystem.tbd) still need to be produced
and hash-pinned; until then the preparer reports
`toolchain incomplete` and holds entitlement-claiming apps.
System extensions are detected and reported unsupported (Phase 2).

## Measured application behavior

On a fresh GoldenGate SSD install, OBS 33.0.3 embedded its main executable
and four helpers automatically. Its camera system extension remains unsupported.
Audio and video access were denied in the test and capture was not verified.
On the isolated run 28 guest it embedded six members, deep strict x86_64
verification passed and `--version` ran with no Hao diagnostics. A GUI
launch stayed in the AppKit event loop but produced no window contents and
its log stopped after the macOS permission checks; a pre-created synthetic
color/media scene with `--startrecording` (also with `--safe-mode`) created
no recording. Synthetic capture and recording remain unverified.

VS Code 1.151.0 uses helper bundles without `CFBundleExecutable`. Staging
preserves the original `.app` name so macOS can resolve their Info.plist slot
while verifying the stub. The default VS Code launch was refused when HaoExec
encountered generated code outside a loaded image. A diagnostic launch with
`--js-flags=--jitless --disable-gpu` started the main process and renderer,
but the renderer subsequently crashed at an ARM `brk` instruction. Full VS Code
functionality remains unverified. The flags are not applied automatically.
Electron's Node mode shows the same split as GitHub Desktop: by default it
aborted with the Hao binding refusal, while the process-local
`ELECTRON_RUN_AS_NODE=1 NODE_OPTIONS=--jitless` setting executed JavaScript
and edited a file with no Hao diagnostics. The bundled `bin/code` wrapper
unsets `NODE_OPTIONS`, so its `--version` still aborted; invoking
`Contents/Resources/app/out/cli.js` directly under the same jitless setting
printed the version and exited 0. That verifies jitless JavaScript
execution, file editing and the CLI entry point only, not the editor
window. To repeat these checks, run
`tests/lsm-vscode-goldengate-test.sh /path/to/Visual\ Studio\ Code.app` as
the logged-in user.

For an opt-in CLI launcher on a normally prepared bundle, run

```sh
sh scripts/lsm-vscode-cli-jitless.sh "/path/to/Visual Studio Code.app" --version
```

Pass other CLI arguments after the app path. The launcher verifies the
prepared signature and runs the CLI with jitless Node mode for that process.
On the isolated guest, version, help and extension listing passed without
Hao diagnostics. Editor windows and rendering remain unverified.

Zed 1.33.0 also ships `cli` and `git` beside its main executable. These
bare executables are included in preparation. On the test guest, the bundle
verified and both `--version` commands ran. Opening a Zed window failed because
the guest had no compatible Metal device.

Electron resource executables under `Contents/Resources/app` and
`app.asar.unpacked` are included when directly hash-sealed by the app.
The original app seal and each resource hash must verify before modification.
Nested framework and bundle signatures are left untouched. On VS Code
1.151.0, this added nine command-line helpers, including ripgrep and the
PTY spawn helper. Deep signature verification and `rg --version` passed.
The renderer and full editor functionality remain subject to the runtime
limitations described above.

KeePassXC 2.8.0 ARM64 was prepared with three executables and passed deep
strict signature verification on the isolated GoldenGate guest. The default
CLI path encountered a HaoExec refusal for generated executable code in
PCRE2. With Qt's documented per-process regular-expression JIT setting,
the CLI successfully created and opened a disposable key-file database:

```sh
QT_ENABLE_REGEXP_JIT=0 /path/to/KeePassXC.app/Contents/MacOS/keepassxc-cli \
  ls --no-password --key-file /path/to/keyfile /path/to/database.kdbx
```

Set the same variable on each CLI invocation that needs it. Disabling the
regular-expression JIT may reduce performance. For a GUI launch from the logged-in user's Terminal, macOS `open` can
pass the setting to the new process:

```sh
open -n --env QT_ENABLE_REGEXP_JIT=0 -a /path/to/KeePassXC.app
```

On the isolated guest, KeePassXC became the active application and registered
on-screen windows with this command. The captured display did not show their
contents, so visual rendering and interactive GUI operations remain unverified.
Other KeePassXC operations remain unverified. No global environment or signature settings
are changed. See [Qt's QRegularExpression documentation](https://doc.qt.io/qt-6.8/qregularexpression.html).

To repeat the KeePassXC CLI check on a prepared GoldenGate bundle, run
`tests/lsm-keepassxc-goldengate-test.sh /path/to/KeePassXC.app` as the
logged-in user. It verifies the x86_64 signature and creates and reads a
disposable key-file database in a private temporary directory. The test
removes the temporary files on exit and never uses an existing database.

## Graphics / hardware acceleration (measured 2026-12-21)

ARM apps get real GPU hardware acceleration through the paravirtual
reims GPU; no per-app opt-in is needed beyond the jitless flag for
Electron. Measured on the isolated run 37 GoldenGate guest (host AMD
Radeon RX 570 via RADV, guest reports Metal 3, 8 GiB VRAM,
`MTLGPUFamily` Mac1/Mac2/Common1-3) with
`tests/lsm-metal-timing-probe.py`:

- Device creation 65-102 ms in a fresh process. Shader compilation
  11-25 ms for a new source after the first compile in the process
  (first: 0.3-1.3 s under load); the on-disk shader cache makes a
  repeat compile 0.1-0.7 ms, so no extra warmup machinery is needed.
- A light 1920x1080 render pass: 0.43-0.67 ms wall, 0.062 ms GPU.
  A fragment-heavy 1080p pass (64 FMA/pixel): 0.16 ms GPU
  (~1.7 TFLOPS effective). Compute dispatch throughput is similar
  (~1.1-1.9 TFLOPS on a serial-FMA kernel).
- Fixed submission overhead is the main cost: a trivial private-buffer
  dispatch is 0.32-0.44 ms wall (pipelined: ~0.13 ms each). A dispatch
  touching a 16 MiB *shared* buffer costs ~2.5-3.1 ms wall / ~2.0 ms
  GPU versus 0.54-0.65 ms for the same buffer private: shared-buffer
  synchronisation, not shader execution, dominates there. Apps using
  private textures (the normal Metal/CoreAnimation path) do not pay it.
- Blit private->shared 16 MiB: 2.48 ms (~6.5 GB/s).
- OpenGL reports an accelerated pixel format
  (`kCGLPFAAccelerated=1`). `CGDisplayModeGetRefreshRate` returns 0,
  but `CVDisplayLink` callbacks arrive at exactly 60 Hz, so
  vsync-driven compositing is paced correctly.
- VideoToolbox decode is already the default and is hardware backed:
  VLC decoded a synthetic 20 s 1080p30 H.264 file in 4.7 s wall /
  2.5 s user CPU with VideoToolbox versus 17.6 s / 55.2 s with the
  software avcodec decoder (~129 fps vs ~34 fps). No flag changes this;
  `--avcodec-hw=none` still selects VideoToolbox.

Electron: `--disable-gpu` is **not** required. GitHub Desktop launched
with only `--js-flags=--jitless` started its GPU process, created
GPUCache/DawnGraphiteCache and rendered the Welcome window (verified
by screenshot). Use the opt-in launcher, which verifies the prepared
signature and keeps GPU acceleration enabled:

```sh
sh scripts/lsm-electron-launch.sh "/path/to/GitHub Desktop.app"
```

`LSM_ELECTRON_DISABLE_GPU=1` restores the old diagnostic fallback for
an app whose GPU process crashes. Finder/`open` launches get the same
switches from libhao stub argv injection (hao-runtime patch in
ARM-Support, built into libhao 2026-12-21): the preparer records them
in the root-owned `/Library/Application Support/LSM/hao-app-launch-args`
and `hao_self_main` inserts them for the exact executable path.
Verified on fresh-install run 38: `open` launched GitHub Desktop to
its Welcome window with no explicit flags.

VS Code's renderer crash (ARM `brk`, EXC_BREAKPOINT code 5, same with
GPU on/off) was isolated the same day: VS Code enables the Chromium
seatbelt sandbox for its renderer, GitHub Desktop passes `--no-sandbox`
itself. With `--js-flags=--jitless --no-sandbox` the first renderer
still crashes once, VS Code retries, and the Welcome window and a text
editor render (screenshot-verified); without `--no-sandbox` both
renderer attempts crash and the window stays blank. The launcher
therefore adds `--no-sandbox` automatically only for
`com.microsoft.VSCode` (`LSM_ELECTRON_NO_SANDBOX=1` opts another app
in); it drops Chromium's renderer sandbox. On fresh-install run 38
the VS Code renderer still crashed (code 5, same `brk`) via `open`
with injected switches and via explicit
`--js-flags=--jitless --no-sandbox` (also with `--disable-gpu`), so
the run 37 retry-render result did not reproduce there. The root
cause was hao's PIE slide: dyld slides arm64 images by a multiple
of the 16 KiB arm64 page and V8's ThreadIsolation CHECKs its
16 KiB-aligned trusted-data page, brk-crashing the renderer when
hao placed Electron Framework at a 4 KiB-only boundary. With the
16 KiB slide fix (ARM-Support patch, combined libhao 2026-12-21)
fresh-install run 39 verified VS Code via `open` with injected
switches: Welcome window and editor render, a file opens, and
keyboard input dismisses the trust dialog; no renderer crash.

VLC's GUI interface plugin (`libmacosx_plugin.dylib`) used to fail to
load with "guest library's required dependency closure refused": its
Sparkle dependency's legacy bind-opcode stream ends after the last
DO_BIND without a DONE opcode, which hao's loader refused (real dyld
accepts end-of-stream; several other VLC plugins share the pattern).
The hao loader now accepts bind-stream end-of-stream and binds the
absolute-0 `__objc_empty_vtable` to 0 (ARM-Support patch, libhao
rebuilt 2026-12-21). Verified on fresh-install run 38: `--version`
reports no unresolved imports, the playlist window renders via
`open`, the Sparkle update dialog appears, playback position
advances and the AUHAL output opens on the virtual sound device.
Video frames were black with the default VideoToolbox decoder on
run 38: VTDecompressionSessionCreate's callback record was not in
hao's callback table, so the plain register bridge marshalled the
24-byte CMTime arguments wrongly and every decoded frame was
dropped. With the VideoToolbox callback signature thunk
(ARM-Support patch, combined libhao 2026-12-21) run 39 verified
VT GUI playback rendering (crop YAVG 132) and VT sout transcode
producing 599 of 600 frames.
Zed rendered through Metal on run 38 but spun at ~800% CPU:
hao_probe_safe trusted interposer mask tracking, and a signal
mask changed past the hooks left SIGSEGV/SIGBUS blocked so probed
arguments spun at hao_probe_read8. With the kernel mask query
(ARM-Support patch, combined libhao 2026-12-21) run 39 measured
Zed idle at ~1.5% CPU with the editor rendering. Zed's
auto-installed html WASM extension then aborted the process:
wasmtime JIT-compiles it to arm64 code in guest-mapped executable
memory, which hao classified as a native call and refused. hao now
interprets guest-generated arm64 code from the live mapping (never
JIT-cached or chained, so rewrites and address reuse are seen as
written; ARM-Support patch, combined libhao 2026-12-21). Fresh-
install run 40 verified Zed auto-installing html 0.3.2, the
extension loading, test.html open, idle ~0.4% CPU, no crash
report. Guest JIT code runs interpreted, so JIT-heavy guests are
slow (managed Node: --version 0.97 s, a 1e7-iteration loop 17 s).
OBS's bare-name dlopen of libobs-opengl.dylib now resolves through
the guest caller's runpaths (ARM-Support patch); run 39 verified
the permissions dialog, main window, and OpenGL initialization on
the RX 570 (30/30 FPS). The preview then logged glBlitFramebuffer
GL_INVALID_ENUM every frame: glBlitFramebuffer was missing from
hao's stackargs table, so its narrow stack arguments were copied
verbatim instead of repacked to SysV slots. With the OpenGL
stackargs entries (ARM-Support patch, same combined libhao) run
40 verified OBS startup complete, OpenGL loaded, video settings
reset at 30/1 FPS, and zero GL_INVALID_ENUM in the log. Camera/mic
capture remains unverified; permissions were not granted.

## ARM64 Homebrew (measured 2026-12-21)

Stock Homebrew sees an x86_64 kernel and installs the Intel prefix.
`scripts/lsm-homebrew-arm64.sh` installs/repairs `/opt/homebrew` so
bottles are `arm64_golden_gate` while brew's own shell/ruby stay
native x86_64: `etc/homebrew/brew.env` sets
`HOMEBREW_FORCE_PROCESSOR=arm64-...` (bin/brew filters MACHTYPE out of
the environment but passes `HOMEBREW_*`), `utils/os.sh` honours it for
bottle arch while keeping the physical processor native (an arm64
portable ruby aborts in hao variadic interposers:
`native rb_struct_define/rb_funcall not found`, provider is the
translated guest ruby; the guest-variadic-provider redirect in the
2026-12-21 libhao also covers that abort), and `hardware/cpu.rb`
reports `:arm` instead of trusting `sysctl hw.cputype`. Verified on
run 37 and fresh-install run 38: `brew config`,
`brew doctor` (only CLT/PATH warnings), arm64 bottles for git, jq and
ripgrep poured and executed (`jq-1.8.2`, `git version 2.56.1`,
`ripgrep 16.0.0`, all `Mach-O 64-bit executable arm64`). Source builds
still need Command Line Tools, which are not installed.

## Runtime diagnostics

The optional `tests/lsm-arm64-runtime-check.py` runs a command as the
current user, counts known Hao diagnostics, and returns failure when it sees
unresolved imports or refusals even if the command exits successfully.
Output is discarded and no command arguments are printed. For example

```sh
python3 tests/lsm-arm64-runtime-check.py --timeout 60 -- \
  /path/to/VLC.app/Contents/MacOS/VLC --version
```

Exit 124 indicates a timeout. A clean result only covers the command
executed. Test actual application operations separately.

On the isolated guest, VLC 3.0.24 ARM64 passed prepared x86_64 signature
verification. Its `--version` exited 0 while Hao reported 596 unresolved
imports. A synthetic audio playback attempt timed out. With plugin scanning
disabled, two unresolved imports in libvlc remained. The corresponding
symbols exist in the bundled libvlccore. Playback remains unverified.
Re-measured on run 28 (one embedded member): `--version` again reported 596
unresolved imports covering 29 unique symbols, dominated by
`__objc_empty_vtable` (358) and `_config_ChainParse` (72). The two libvlc
symbols are `_input_resource_Terminate` and `_vlc_sem_wait`; both are
defined in the bundled libvlccore, as are 27 of the 29 symbols, and 23 of
those 27 are a strict prefix of another libvlccore export (for example
`_vlc_sem_wait` beside `_vlc_sem_wait_i11e`). Some prefix exports do
resolve, so the exact Hao export-resolution defect is not established.
Synthetic tone playback exited 5 with no audio output device, a transcode
attempt aborted or exited 5 and produced no file, and Hao reported the
bundled Sparkle framework dylib not loaded (`legacy dyld: missing DONE
opcode`). Playback remains unverified.

To repeat the signature, version and synthetic WAV transcode checks without
requiring an audio output device, run

```sh
sh tests/lsm-vlc-goldengate-test.sh /path/to/VLC.app
```

Run as the logged-in user after normal preparation. The isolated 27.2.1
guest reported 596 unresolved imports for both version and transcode.
Version exited 0, while transcode exited 1 and produced no valid WAV.
The check therefore fails on this configuration. The test uses a temporary
synthetic tone and removes its files on exit.

Audacity 4.0.2 ARM64 automatically embedded its main executable and
crashpad handler on the isolated guest. Deep strict x86_64 signature
verification, `--version` and `--plugin-registration-self-test` passed
without reported Hao diagnostics. To repeat these checks, run
`tests/lsm-audacity-goldengate-test.sh /path/to/Audacity.app` as the
logged-in user. Audio recording, playback and visual rendering remain
unverified.

The preparer requires a valid hao-runtime commit and SHA-256 entries for
the required toolchain files in `toolchain.json`. Missing, duplicate, invalid
or mismatched entries hold preparation. The installed Python executable is
extracted from the pinned Python archive and is not listed separately by the
current packagers. Rebuild older toolchains that lack the file manifest.

When rebuilding a GoldenGate installer, the ARM-Support kit builder checks
each `overlay-plan.json` file hash against its `overlay-files` input.
Regenerate the plan and all payload manifests when replacing libhao.
An inconsistent plan can otherwise pass the kit's file hashes and fail
only during Recovery assembly.

For a repeatable Zed check, run
`tests/lsm-zed-goldengate-test.sh /path/to/Zed.app` as the logged-in
user. It verifies the prepared x86_64 signature, checks the CLI version
and exercises the bundled Git with a disposable local repository and
isolated configuration. It does not test the editor window or Metal.

GitHub Desktop 4.0.1 ARM64 automatically prepared 176 members on the
isolated guest after a complete, verified bundle was moved into Applications.
Deep strict x86_64 verification and the bundled Git's local init/add/commit/show
checks passed. The main application's version command aborted (rc 134) with a
Hao binding refusal: the target was guest code outside a loaded image, called
from Electron Framework. This is the V8 JIT generated-code limitation also seen
with VS Code; Hao does not run arm64 code generated at run time. A diagnostic
launch with the jitless and disable-gpu diagnostic flags kept the main process, GPU and
network helpers and renderer running and registered as a foreground app, but a
captured display did not show the window contents, so visual rendering and GUI
operation remain unverified. The flags are not applied automatically.
Preparation of bundles with many helpers can take several minutes.
Electron's Node mode shows the same split: by default it aborted with the
same Hao binding refusal, while the process-local
`ELECTRON_RUN_AS_NODE=1 NODE_OPTIONS=--jitless` setting executed JavaScript
and wrote a file with no Hao diagnostics on the isolated guest. That
verifies jitless JavaScript execution and file editing only, not the GUI.

To repeat the signature, bundled Git and jitless Node-mode checks, run
`tests/lsm-github-desktop-goldengate-test.sh /path/to/GitHub\\ Desktop.app`
as the logged-in user. The test uses a private temporary repository and
directory.
