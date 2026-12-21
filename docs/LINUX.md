# Linux Subsystem for macOS on Arch Linux

Forked from [WSM](https://github.com/mxhm11cr/WSM) (Windows Subsystem
for macOS). LSM is Linux-only; the tested/supported host is Arch Linux
x86_64 with KVM, and other distributions are untested. LSM names
(`lsm`, `lsmd`, `~/.local/share/lsm`, `lsm-default`) are primary; the
old WSM names remain only as compatibility aliases. Shared upstream
`WIN32` code remains behind CMake/source conditionals as an
unsupported compile guard only — this repository ships no Windows
installer or winget package (see README "Windows policy").

## Build and install (user-local)

```sh
packaging/linux/build-user.sh
~/.local/bin/lsm doctor
~/.local/bin/LsmManager
```

Prerequisites: KVM (`/dev/kvm` accessible) and, for the Qt Manager app,
Arch packages `qt6-base` and `qt6-webengine` (Qt6 Widgets +
WebEngineWidgets + Network; without Qt6 CMake skips the Manager app
with a warning and only the CLI/launcher remain). `build-user.sh` uses
CMake/Ninja when present and falls back to a direct `g++` build on
minimal Arch installs without them. It installs binaries to
`~/.local/bin`, the Manager UI to `~/.local/share/lsm/manager`, a desktop
entry to `~/.local/share/applications/lsm.desktop`, a user service unit
to `~/.config/systemd/user/lsmd.service` (not enabled automatically), and
a **Linux Subsystem for macOS** shortcut on your Linux desktop (XDG
desktop directory; idempotent, never overwrites a foreign file —
`lsm desktop-shortcut` recreates it). The shortcut is also (re)created
when a macOS installation completes. An isolated instance's shortcut
embeds that instance's root/VM/ports and opens its Manager.

Isolated instance (recommended entry point; existing VMs/disks are
never touched, LSM runtime assets are reused read-only via
symlinks, and the instance gets its own root `~/.local/share/lsm-NAME`,
VM `lsm-NAME` and ports, carried by `~/lsm-NAME.env`):

```sh
packaging/linux/installer.sh --isolated NAME           # default: user-verify
packaging/linux/installer.sh --isolated NAME --smoke   # verify only; no install
~/.local/bin/lsm-NAME          # reopen this instance's Manager (setup)
source ~/lsm-NAME.env
lsm setup-progress --watch
```

With CMake:

```sh
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-linux
ctest --test-dir build-linux --output-on-failure
```

## What runs on Linux

- XDG paths (`LSM_ROOT`, `XDG_DATA_HOME`, `XDG_CONFIG_HOME`), KVM/GPU/RAM/CPU
  host probe (`lsm doctor`).
- QEMU/KVM command generation and process management, POSIX AF_UNIX QMP
  (status, input, screendump, stop/powerdown, snapshots, USB host devices).
- Manager UI (existing HTML/JS) served by `lsmd` on `127.0.0.1:17421` with
  the apps/VM/setup/settings/update/USB/share/diagnostics API.
- App registry: `.app`/Mach-O inspection, `.dmg`/`.pkg`/archive extraction via
  `7z`/`7zz`/`bsdtar`, XDG `.desktop` entries and MIME handlers.
- Guest bridge TCP protocol dispatch to the rootless compositor, clipboard
  (`wl-copy`/`xclip`/`xsel`, KDE Klipper via `qdbus6`, or native
  X11/Xwayland selection; verified with the real guest in both
  directions) and audio (`pw-cat`/`pacat`).
- Rootless windows through a selectable backend: Auto (native Wayland in
  a Wayland session, X11 otherwise), X11/Xwayland, or native Wayland
  (xdg-shell surfaces + wl_shm + wl_seat, no Xwayland). libX11 and
  libwayland-client are loaded dynamically; no development headers are
  required. Switching applies immediately without stopping the VM.
  Wayland limits: the compositor owns window position, so host-side moves
  are visual only and guest coordinates follow the descriptor stream;
  clipboard uses wl-copy/wl-paste or KDE Klipper. Screen Recording for
  `lsm-guest-agent` is auto-granted during setup / guest-agent install
  (no user toggle) and live rootless frames are verified.
- WebDAV share of `$HOME` for the guest (`~/Linux/home`), token-protected.
  VM Settings → Shared folders adds per-VM Linux folders (read/write or
  read-only) at `~/Linux/<name>`; each VM has its own token and folder
  list, settings persist across restarts, and a guest LaunchAgent
  remounts `~/Linux` at login. Missing folders are shown in VM
  Settings and omitted from the guest until they exist again.
- Provisioning asset discovery and LSM runtime invocation when a Linux
  runtime is installed.

## Runtime assets still required for macOS

This repository does not contain the macOS runtime: the LSM runtime
control, the custom QEMU, prebuilt GPU ROM/kexts,
OpenCore/OVMF images, a provisioned macOS disk, or the guest account/agent.
Without them LSM starts, the Manager and setup plan work, and setup fails
explicitly naming the missing component instead of pretending to install.

Expected layout under the LSM root (`~/.local/share/lsm` by default; an existing `~/.local/share/wsm` root is kept):

```text
cache/cargo/bin/reims-ctl
runtime/reims-ctl/qemu/current/bin/qemu-system-x86_64
runtime/reims-ctl/prebuilt/...
runtime/reims-ctl/vms/lsm-default/{disk.qcow2,opencore.qcow2,OVMF_CODE.fd,OVMF_VARS.fd}
```

Overrides: `LSM_QEMU_BINARY`, `LSM_SYSTEM_DISK`, `LSM_OPENCORE_DISK`,
`LSM_OVMF_CODE`, `LSM_OVMF_VARS`, `LSM_QMP_SOCKET`, `LSM_DISPLAY`
(`none|gtk|sdl|vnc`), `LSM_AUDIO` (`none|pa|pipewire|alsa|sdl`),
`LSM_GPU=0` for a standard-QEMU VGA guest, `LSM_HEADLESS=0`,
`LSM_GUEST_SSH_TARGET`/`LSM_GUEST_SSH_KEY` for SSH app launch fallback.

System packages for a standard QEMU guest on Arch: `qemu-system-x86`,
`edk2-ovmf`. Optional: `wl-clipboard` or `xclip` for clipboard,
`zenity` or `kdialog` for file pickers, `7zip` for `.dmg`/`.pkg` extraction.

## Known limitations

Verified on Arch Linux hardware: fresh install (headless, with
Manager/`lsm setup-progress --watch` progress) to the macOS desktop,
full-desktop display with audio/mouse/keyboard/GPU, Metal **compute**,
guest-agent ISO generation/mount/unmount, rootless live frames with
auto-granted Screen Recording, clipboard in both directions,
auto-login/Dock/powernap suppression after reboot, and
headless-to-desktop restart. Not yet verified / not yet working:

- Rootless input/focus/resize/close through the Linux compositor.
- Installing from the guest-agent ISO inside an imported macOS
  (generation, mount/unmount and guest visibility are verified).
- Metal beyond compute; full app rendering is not claimed.
- Automatic self-update is intentionally unsupported on Arch; update the
  checkout/package and reinstall. Runtime data is preserved.
- Tray icon (StatusNotifier) is not implemented; use the Manager window,
  `.desktop` entries, or `systemctl --user` for the daemon.
- Distributions other than Arch Linux are untested.
- No Wi-Fi/Bluetooth emulation (QEMU has none): the guest network is
  virtio-net Ethernet, so AirDrop/Handoff need a real USB/PCIe radio
  passed through plus a macOS driver for its chip. See
  [WIRELESS.md](WIRELESS.md).

## Linux Subsystem for macOS runtime (QEMU + GPU)

QEMU on Linux is the LSM custom QEMU, x86_64 only; ARM64 QEMU / arm64 macOS guests are out of scope. Build it with:

```sh
packaging/linux/install-lsm-runtime.sh
```

This fetches the upstream graphics-runtime sources (see
THIRD_PARTY_NOTICES.md; checkout override `LSM_RUNTIME_SRC`) and runs
their build script with `XDG_DATA_HOME=$LSM_ROOT/runtime`,
`XDG_CACHE_HOME=$LSM_ROOT/cache` and
`CARGO_INSTALL_ROOT=$LSM_ROOT/cache/cargo`, so the runtime control,
the custom QEMU and the GPU library land in the layout above (the
internal directory/binary names in that layout are upstream's and
unchanged). The upstream installer may ask to install distro
packages (sudo pacman) and Rust (rustup). LSM patches applied on top
include the desktop window title ("Linux Subsystem for macOS") and
the 120 Hz guest refresh allowance.

LSM then drives it directly:

```sh
lsm runtime doctor
lsm runtime create lsm-default --macos tahoe
lsm runtime start lsm-default
lsm runtime show lsm-default
lsm runtime command lsm-default
```

The daemon exposes `/api/runtime/doctor|list|show|command`, and setup
provisioning creates `lsm-default` through the same runtime control.

## OpenCore SMBIOS

Free-form editing and per-model generation for OpenCore
`PlatformInfo>Generic` (`SystemProductName`, `SystemSerialNumber`, `MLB`,
`SystemUUID`, `ROM`, `BoardProduct`). Applies keep a timestamped
`.bak-<epoch>` copy beside the config and verify by re-reading.

```sh
lsm smbios models
lsm smbios generate --model iMac20,1
lsm smbios show  EFI/OC/config.plist
lsm smbios apply EFI/OC/config.plist --model iMac20,1
lsm smbios set   EFI/OC/config.plist --serial C02ABC123PN5 --rom 02:11:22:33:44:55
```

Daemon: `GET /api/smbios/models`, `GET /api/smbios/generate?model=iMac20,1`,
`GET /api/smbios/show?path=...`, `POST /api/smbios/apply` (key=value lines:
`path`, `model`, `seed`, `product`, `serial`, `mlb`, `uuid`, `rom`,
`board_product`). Generated serials/MLBs are format-consistent for the
model, not Apple-registered identifiers.

## Setup screen: storage, import, OpenCore csr options

The Manager setup wizard offers both a fresh install and importing an
existing disk image. On the review screen:

- **Storage location**: "Choose storage location…" opens the Qt
  Manager's native folder dialog; a path can also be typed. Free space,
  writability and existing LSM data are checked before switching, and
  the chosen folder becomes the runtime root immediately (an
  `LSM-Runtime` subfolder is created unless the folder already is an LSM
  root). Existing data in the previous location is kept, never moved or
  deleted. Daemon: `POST /api/setup/storage/validate`,
  `POST /api/setup/storage` (`{"path": ...}`).
- **Import**: choose a raw/img/img.gz/VMDK/VDI/qcow2/VHD/VHDX image,
  inspect it, and set VM name, CPUs, memory, display mode and whether
  the guest-agent ISO is built and mounted for first boot. Progress,
  failure and resume go through the same `/api/setup/progress` as a
  fresh install (`mode: "import"`). Daemon:
  `POST /api/setup/import/inspect`, `POST /api/setup/import`.
- **OpenCore csr options**: SIP enabled (`0x0`, recommended), minimal
  relaxation (`0x2`, unrestricted filesystem only), strong
  root-patched/OCLP relaxation (`0xFFF`), or a custom
  `csr-active-config` value. Boot-args are a separate field and need
  their own confirmation (e.g. `amfi=0x80` for OCLP systems; it is
  never added silently). By default the choice is **temporary**: the
  original csr/boot-args are recorded and restored after a fresh
  install finishes, or after an imported VM's first boot ends. Keeping
  a relaxed value requires explicitly choosing "keep". Options apply
  only to the newly created/imported VM's `opencore.qcow2`; existing
  VMs are never modified. `POST /api/setup/csr/restore` restores early
  while the VM is stopped.

## Importing existing disk images

Hackintosh-era images import without modifying the source: format,
capacity and partition table are inspected read-only, then the image is
copy-converted to qcow2 with `qemu-img convert`.

```sh
lsm disk inspect /path/to/macos.vmdk
lsm disk import  /path/to/macos.vmdk --name system
lsm disk import  /path/to/partition.img --mode wrap-gpt
lsm disk import  /path/to/data.vdi --mode data
```

Supported: raw/img (including bare partition images), VMDK, VDI, qcow2,
VHD/VHDX and anything else `qemu-img` reads. A bare partition image
(APFS/HFS+/FAT/... with no GPT/MBR) is not bootable alone: `--mode auto`
wraps it into a GPT disk (512 MiB ESP + the partition; the ESP is
unformatted because OpenCore boots from LSM's `opencore.qcow2`), or use
`--mode data` to attach it as a data disk. Output goes to
`runtime/reims-ctl/vms/lsm-default/imported/<name>.qcow2` by default and
existing outputs are never overwritten. Daemon:
`GET /api/disk/inspect?path=...`, `POST /api/disk/import` (key=value
lines: `path`, `name`, `mode`, `dest`).

A root-patched Hackintosh system (e.g. OCLP legacy Wi-Fi) may panic on
first boot in LSM's OpenCore: `kernelmanagerd` with "System KC UUID ...
linked against ..., but ... is loaded" (`validateKCUUIDFromPrelinkInfo`),
then, once that is bypassed, `applekeystored` exiting over a
code-signature-invalid `IO80211` framework. Verified on Arch hardware
with a 302 GB APFS partition image: the imported copy reached the macOS
login window after setting, in the import VM's `opencore.qcow2` only,
`csr-active-config=0xFFF` and boot-arg `amfi=0x80` (the source image and
existing VMs were not modified). Deleting
`/Library/KernelCollections/AuxiliaryKernelExtensions.kc` alone did not
fix it; it regenerated identically. These settings weaken SIP/AMFI, so
apply them only to imported systems that need them. Reaching the login
window does not install the guest agent: that still needs one logged-in
session (ISO `install.command` or SSH), auto-login needs the account
password, and neither is bypassed.

## Display modes

Like Parallels' Coherence vs full-screen desktop:

- `window` mode: macOS apps appear as individual rootless windows on the
  Linux desktop (guest bridge + rootless compositor). Each macOS
  window is shared individually with its own ScreenCaptureKit
  desktop-independent window stream; the full-display stream is
  only a fallback for a focused window whose per-window stream
  failed. Live frames verified. The
  window backend (`auto`/`x11`/`wayland`) is chosen in VM Settings or
  `lsm display-backend`, saved as `rootless_backend=` in
  `runtime/config/linux-settings.txt`, preserved across reinstall, and
  applied immediately by recreating host windows on the new backend.
  The macOS traffic-light buttons are drawn by the host (per-window
  capture renders them as a blank pill) and are clickable: red
  closes, yellow minimizes, green maximizes the guest window and
  toggles host fullscreen, scaling the frame aspect-preservingly
  to fill the host monitor even when its logical size exceeds the
  guest display point size (verified on a 3840x2160 monitor at
  scale 1.65, logical 2327x1309, guest display 1848x1019 pt).
  Display scale (`rootless_scale=`, Auto/manual) follows the host monitor DPI per window (wp_fractional_scale + wp_viewport on Wayland, wl_output scale fallback, Xft.dpi on X11), converts input/resize coordinates by the resulting zoom, and is shown with host/effective/guest-density values in VM Settings.
- `desktop` mode: the whole macOS desktop in one window
  (started with its "Linux Subsystem for macOS" display window). Rootless windows are
  never shown in this mode: switching to `desktop` hides existing
  rootless windows immediately (host surfaces destroyed/unmapped,
  tracked guest windows kept), blocks new ones, and tells the guest
  agent to stop screen capture entirely. Switching back to
  `window` re-shows the tracked windows and resumes capture.

```sh
lsm display-mode            # show current mode
lsm display-mode desktop    # or: window
```

The mode is saved in `runtime/config/linux-settings.txt`
(`display_mode=`) and exposed at `GET/POST /api/settings/display-mode`.
Switching while the VM runs is seamless and needs no VM restart:
the VM always starts with its desktop window, Desktop mode shows
that window and hides rootless windows (guest capture stops),
Window mode minimizes the desktop window (skip-taskbar/pager/
switcher) as soon as it maps on VM start or app launch -- before
the guest agent connects -- re-asserts the hide periodically, and
re-shows rootless windows. Guest windows, focus, input and clipboard are preserved
across the switch. Only a VM started headless by an older version
(or fresh install) still needs one restart to gain the desktop
window.

A VM window never steals focus: it appears without taking the
keyboard (created not-focusable, keyboard grab only while
focused, and a KWin script hands activation back when a new VM
window activates itself), periodic work never unminimizes or
activates it, and a settings change alone does not raise it.
Only clicking the window, or pressing macOS Desktop explicitly,
brings it to the front. Each VM window is titled
"Linux Subsystem for macOS - <VM name>", so two running VMs are
told apart (window switching matches by QEMU pid). The
guest resolution follows the window by default (Manager's Guest
display resolution: "Auto (follow window)"): moving or resizing
the window re-lays out for the new screen/DPI and the guest mode
change is told once the size is stable (400 ms), so a drag does
not thrash WindowServer. This is the reims-vgpu window's own
feature -- the device opens its window only under `-display
none`, and `resolution=` is just the size it opens at (the
headless mode); a QEMU GTK/SDL window would only scale the fixed
console image, so the direct launch path gives way to the reims
window in auto mode. Choosing a fixed size in Manager records
`LSM_AUTO_RESOLUTION=0` for that VM and keeps the fixed
opening/headless framebuffer (e.g. 3840x2160 for HiDPI rootless
capture).

## Variable disk size and memory
- Memory/CPUs: Manager settings or `POST /api/settings/resources`
  (`"<cpus> <memory_mib>"`); saved in settings and applied to the
  VM through the LSM runtime control — effective at next start.
- Disk: qcow2 is variable-size. Grow with
  `lsm disk resize <image> <size-gib>` (or `POST /api/disk/resize`
  with `path=`, `size_gib=`). Shrinking is refused unless
  `--allow-shrink` / `allow_shrink=1` is given explicitly.
  After growing, expand the APFS container inside macOS
  (Disk Utility, or `diskutil apfs resizeContainer disk0s2 0`).

## Fresh install: pre-entered settings, desktop at the end

A fresh install asks for your settings first — in LSM Manager's Account
step or with `lsm setup` — and finishes on the macOS desktop. Every value
is freely chosen by you; defaults are only input aids and never overwrite
your choices:

- account name, display name, password
- language (e.g. `ja-JP`), region (e.g. `JP`)
- keyboard input-source ID (e.g. `com.apple.keylayout.Japanese`)
- time zone (IANA name, e.g. `Asia/Tokyo`)

```sh
lsm setup --username taro --display-name "Taro Yamada" \
  --language ja-JP --region JP \
  --keyboard com.apple.keylayout.Japanese --timezone Asia/Tokyo
# password is prompted on the terminal; --password is refused
```

The Account step searches the whole world: 9,342 languages (the full IANA
language-subtag registry, with macOS system languages and regional
variants marked), 250 regions (ISO 3166-1 plus XK), 161 macOS keyboard
layouts / input methods (`com.apple.keylayout.*` /
`com.apple.inputmethod.*`), and 438 IANA time zones. Display names are
separate from the internal values macOS receives; any combination is
allowed, region-based suggestions are offered but never applied on their
own, and a valid custom value is accepted too. A language macOS is not
localized into is kept as the preferred language with English as fallback
(the screen says so), ABC is always enabled next to the chosen keyboard,
and the applied locale is language(+script) with your chosen region.
The catalog is generated reproducibly by
`tools/generate-locale-catalog.mjs` (IANA registry + CLDR supplemental
data + tzdata + ICU display names + the curated macOS input-source list).

Invalid values are rejected before installation starts. LSM then drives
the offline installer, creates the account with your settings, skips
Setup Assistant, enables auto-login, disables sleep/display-off/screen
lock (plus a caffeinate LaunchAgent), enables SSH with an LSM-generated
key, stages the guest agent, syncs the macOS app list/icons (no shortcuts), and verifies a
logged-in Finder desktop over SSH. No Remote Login toggle or SSH
post-setup is needed for a fresh install.

The password is held only in memory and in a mode-0600 payload directory
created immediately before the offline step; the payload is overwritten
and removed after application, and the password never enters argv, logs,
git, ordinary settings, or the persisted install state. `kcpassword`
(root-only, mode 600) exists because macOS auto-login requires it. If
the daemon restarts before the offline step, the password is gone by
design and Manager/CLI ask you to re-enter the settings to resume; the
disk is preserved. The guest-agent build needs `clang` in the guest; if
Command Line Tools are absent it retries at the next login while SSH and
app sync still work.

> Status: this pre-input fresh-install route is verified on Arch
> Linux hardware, running headless with Manager progress (and
> `lsm setup-progress --watch`) to the macOS desktop. Auto-login,
> Dock visibility and powernap suppression after a subsequent reboot
> are verified.


## Installing additional VMs (Tahoe, Golden Gate, legacy macOS)

After the first VM exists, more VMs can be installed beside it from
LSM Manager (VM Settings -> Add VM) or the CLI. Existing VMs are
never overwritten: a taken VM name is refused, a free name is
suggested (`Tahoe`, `Tahoe-2`, ...), free space is checked before
anything starts, and progress is the usual setup progress
(`lsm setup-progress --watch`). Each VM keeps its own install state
(`runtime/config/fresh-install-<vm>.state`) and SSH port.

```sh
lsm vm catalog                 # every known macOS + support level
lsm vm install --os tahoe --username taro
lsm vm install --os goldengate --username taro # experimental, see below
```

API: `GET /api/vm/install/catalog`, `POST /api/vm/install`
(`{"os":"tahoe","vm_name":"Tahoe-2","license_accepted":true,...}`).

Support levels are honest, not aspirational:

| macOS | Level | Notes |
|---|---|---|
| Tahoe 26 | supported | Existing fresh-install route, reims-vgpu + guest agent verified |
| Golden Gate 27 | experimental | Bundled `share/lsm/goldengate-install.sh` standard entry (preflight + missing-input list + VM/disk preparation + progress); assembly inputs from the ARM-Support repo, see below |
| Sequoia 15 .. Big Sur 11 | planned | Apple routes exist (App Store / `softwareupdate --fetch-full-installer`); installer route, reims-vgpu and agent unverified in LSM |
| Catalina 10.15 .. High Sierra 10.13 | planned | App Store route; no ScreenCaptureKit, so the current guest agent/rootless cannot run |
| Sierra 10.12, El Capitan 10.11 | planned | Apple Support direct `.dmg` download; needs a verified OpenCore profile (MacPro5,1-class SMBIOS), software rendering only, legacy guest agent |

Legacy profiles (installer route, OpenCore/SMBIOS/CPU/QEMU/GPU and
the legacy guest-agent design) and the promotion gates that keep
these versions planned are documented in
[LEGACY_MACOS.md](LEGACY_MACOS.md); `lsm vm catalog` prints each
profile and its unmet blocker count.

Golden Gate preparation: the bundled installer script checks its
inputs first and lists every missing piece with its preparation step
(`goldengate-install.sh --check --root <lsm-root>`). It needs a packed
installer image (`$LSM_GG_INSTALLER_IMG` or
`<root>/goldengate/installer.img`; prepared in the
Linux-Subsystem-for-macOS-ARM-Support repo via fetch-inputs, hao-kit
staging in a Tahoe guest, `build-installer-kit.py --recovery-only`,
`pack-installer-image.py --split-oversize`). The assembly boot
driver is bundled (`share/lsm/goldengate-boot-install.py`): it boots
the installer image with the target+work disks in the LSM runtime
QEMU, drives Tahoe Recovery to a Terminal, runs `gg-run.sh`, and
monitors `install.log` (screendump + OCR) until `RESULT rc=0` and
`FIXUP_DONE`. `$LSM_GG_BOOT_CMD` or `<root>/goldengate/boot-install.sh`
override it when set.

Golden Gate takes the same account settings as a Tahoe fresh install
(account name, display name, password, language, region, keyboard,
time zone) in the Manager Add VM panel, the CLI (password prompted,
never an argument), and `POST /api/vm/install`. lsmd writes them to
the usual 0700 offline payload and passes only its path
(`--account-payload`, template `{account_payload}`) to the installer;
the boot driver attaches it read-only as `/Volumes/LSMPAYLOAD`.
Kit protocol 2 (required; see below) runs `lsm-offline-setup.sh`
inside `recovery-install.sh` **before** the target Data volume is
unmounted and logs `ACCOUNT_RC:0` there. If account creation still
fails in the assembly Recovery session, the driver automatically
restarts Recovery and resumes account-only (a fresh Recovery boot
rediscovers the Data volume); assembly is never repeated for an
account failure. The payload is erased as soon as assembly
finishes.

Installer-kit freshness: the packed image carries the assembly
scripts inside it, so an old image silently runs old scripts (the
2026-12-12 image unmounted Data before account creation and failed
with `ACCOUNT_RC:2`). `goldengate-install.sh` checks the sidecar
manifest `<image>.kit.json` (protocol, account-before-unmount,
image size/mtime; never a full-image hash) before creating
anything. A stale kit is rebuilt automatically when
`LSM_GG_KIT_UPDATE_CMD` is set, otherwise the install stops with
the rebuild steps; `LSM_GG_ALLOW_STALE_KIT=1` proceeds anyway
(account creation then uses the Recovery-restart resume). After
packing a new image, record its manifest once:
`goldengate-kit-check.py --installer <image> --write-manifest
--repo <ARM-Support repo>`. Account-only resume is exempt from
the freshness gate. lsmd then boots the new VM once and only calls it ready
after auto-login to the Finder desktop (no Setup Assistant), guest
agent startup, and app sync are verified over SSH; the VM is shut
down cleanly afterwards.
Progress is one normalized 10-stage contract for Tahoe, Golden
Gate, and import (`GET /api/setup/progress`): `stage_index`,
`stage_total`/`stage_count`, `stage_name`, `current_activity`,
`bytes_done`, `bytes_total` (0 when a stage has no honest total),
`started_at`/`started_epoch`, `stage_started_at`, `elapsed_sec`,
`stage_elapsed_sec`, `error`, `resume_hint`, `input_locked`,
`qemu_visible`, `vm_name`, `os_kind`, plus `state`
(`failed`/`ready` are kept until the next job starts, across lsmd
restarts; a job interrupted by an lsmd stop is reported
`failed`, never left `installing`). Percentages are derived only
from measured bytes or the terminal ready state — elapsed-time
and script-guessed percents are discarded. Installers report
`LSM_PROGRESS2 stage=<stage> bytes_done=<n> bytes_total=<n>
input_locked=<0|1> qemu_visible=<0|1> activity=<text>` lines;
the full installer output is kept in `logs/install-<vm>.log`.

During Tahoe and Golden Gate installs the QEMU window is shown
on the desktop with physical input locked out: the Golden Gate
driver attaches no mouse/tablet device and opens Terminal by
keyboard (automation is QMP-only), Tahoe starts visibly instead
of headless, and lsmd's KWin guard bounces keyboard focus away
from the VM window while a job runs. On completion, failure, or
cancellation the lock is released and the VM returns to its
normal `display_mode` (`LSM_GG_PHYSICAL_INPUT=1` opts out for
debugging).

Install speed (measured bottlenecks, 2026-12-14 investigation):
Recovery boot used fixed 35+210+120s sleeps, typing cost
~880ms/character (a new monitor connection per key), assembly
completion was polled every 120s, and account setup every 34s.
Now: condition waits (lit/stable screen or OCR marker, old fixed
waits as deadlines), persistent monitor/QMP with batched key
events (~12ms/character; the ~180-character account command drops
from ~158s to ~2s), 25s assembly poll, 6s account poll. The work
disk stays on the root SSD whenever it has >=175 GiB free (peak
work+target ~160 GiB; NTFS HDD assembly measured ~172min vs
~75min on SSD), the installer overlay lives on the VM filesystem
instead of a tmpfs snapshot, drives use
`cache=writeback,discard=unmap,detect-zeroes=unmap` (NTFS:
locking off, no discard), qcow2 images use 1M clusters with lazy
refcounts, and assembly vCPU/RAM are sized from the host minus
other running VMs (80-thread/64GiB host with Tahoe at 6 vCPU/
12GiB: 16 vCPU/24GiB, was fixed 8/16GiB). Missing
inputs stop the install before any VM is created. The Manager Add VM
panel shows free space up front and requires explicit Apple license
acceptance before Install is enabled.

Planned versions appear in the Manager catalog with their SMBIOS/CPU/
GPU/guest-agent notes and the missing pieces, and are refused with
that explanation instead of failing mid-install. Legacy guests have
no reims-vgpu driver (basic framebuffer/software rendering) and no
ScreenCaptureKit (macOS 12.3+), so rootless windows need a legacy
agent build before those versions can be promoted.

## Imported disks: manual guest integration

Only an imported existing disk image needs the manual pass, because its
account already exists. Passwords are prompted for inside macOS only.

1. In macOS: System Settings > General > Sharing > turn on **Remote Login**.
2. On Linux:

```sh
export LSM_GUEST_SSH_TARGET=<macos-user>@127.0.0.1
export LSM_GUEST_USER=<macos-user>
lsm guest-agent install     # builds/registers lsm-guest-agent (sudo prompt in guest)
lsm guest-session enable    # auto-login + no sleep/display-off/screen-lock
lsm apps-sync               # discover installed apps + icons (creates no shortcuts)
lsm app-shortcut <bundle-id> # place that one app on the Linux desktop
lsm guest-session verify    # logged-in Finder session check
```

`guest-session enable` fails explicitly while FileVault is on, refuses to
replace another account's auto-login without `--replace-existing`,
captures prior non-secret settings, and `lsm guest-session disable`
restores them. Screen Recording for `lsm-guest-agent` is auto-granted
during guest-agent install; the Manager shows a manual fallback only
if auto-grant fails.

App discovery covers `/Applications`, `/System/Applications`
(including Utilities), `~/Applications`, and Finder. Name, bundle ID,
version, and path come from `Info.plist`; icons are rendered inside
macOS through `NSWorkspace` (covering `CFBundleIconFile`,
`CFBundleIconName`, and `Assets.car`, with `sips` as an `.icns`
fallback), transferred as one PNG archive, and cached under
`runtime/apps/icons/`. Manager search/Refresh apps and Linux shortcut
`Icon=` entries use that cache; cached apps remain visible offline.

The same agent can be delivered as an ISO (generation, mount/unmount
and guest visibility verified; installing from it inside an imported
macOS is not yet verified):

```sh
packaging/linux/agent-iso.sh build     # $LSM_ROOT/agent/lsm-guest-agent.iso
packaging/linux/agent-iso.sh mount     # attach to the VM (applies at next start)
packaging/linux/agent-iso.sh status
packaging/linux/agent-iso.sh unmount
```

macOS never auto-runs ISO content: install over SSH (above) or
double-click `install.command` in Finder.

For an imported macOS whose agent is old or whose Accessibility/PostEvent
permission is missing (mouse/keyboard dead in rootless windows), use
**Repair guest integration** in the Manager banner, or:

```sh
lsm guest-agent offline-repair [--user USER]
```

LSM restarts macOS into Recovery once (no macOS password), grants
Accessibility/PostEvent from the agent's existing ScreenCapture TCC
identity (TCC.db backed up first), enables Remote Login with LSM's SSH
key, stages/updates the guest agent, restarts macOS, and syncs the
installed app list + icons. For the Recovery boot it temporarily shows
the OpenCore picker with a 30 s timeout (original ShowPicker/Timeout
restored afterwards, whole-image backup kept) so the Cmd+R hotkey
window cannot be missed, and in Recovery it mounts the sealed System
volume read-only to reach sqlite3/codesign/csreq. The repair also
writes Managed Preferences aimed at the BTM "background activity"
advisory (notificationsettings with bool-false values plus
servicemanagement label rules, system-wide and per-user;
pre-existing files are backed up) and removes the configuration
profile earlier versions staged in
`ConfigurationProfiles/Setup`: on Tahoe a profile containing
`com.apple.servicemanagement` is rejected unless it comes from a
user-approved MDM server, and staging it only left a "downloaded,
not installed" entry in Device Management. LSM therefore never
stages a profile. The remaining suppression route is explicit and
manual: `lsm guest-agent btm-profile [path]` writes a
notifications-only profile (manual install is allowed for that
payload type; macOS asks for the admin password when the user
double-clicks it inside macOS). Note it suppresses BTM advisories
for every app, not only LSM. It never resets a password or adds a sudoers
entry. If FileVault locks the Data volume in Recovery, the repair reports
that and the one manual action left is running `install.command` on the
LSM_AGENT volume (or allowing lsm-guest-agent in Privacy & Security >
Accessibility) after logging in.

Apps-sync, install and launch never create Linux shortcuts. A
macOS app shortcut reaches the Linux desktop only when the user
asks for that one app: Manager right-click → "Create desktop
shortcut", or `lsm app-shortcut <bundle-id>`. Existing shortcuts
are left untouched. Such shortcuts run `lsmlaunch <bundle-id>`:
the daemon wakes the VM
(QMP `cont`/`system_wakeup`, loopback SSH/agent host forwards), verifies a
logged-in Finder session, and only then launches the app.

## SMBIOS in the OpenCore ESP

`opencore.qcow2`'s ESP `EFI/OC/config.plist` can be read and edited
directly (qemu-img + mtools on a converted copy):

```sh
lsm smbios esp-show   ~/.local/share/lsm/runtime/reims-ctl/vms/lsm-default/opencore.qcow2
lsm smbios esp-apply  <opencore.qcow2> --model iMac20,1 [--seed N]
lsm smbios esp-restore <opencore.qcow2> <backup.qcow2>
```

Identifiers are redacted by default (`--show-identifiers` opts in).
Apply/restore take a whole-image timestamped backup, re-read-verify the new
image before replacing the original, and refuse while the VM is running
unless `--allow-running-replace` is given (then it applies at next start).
Daemon: `GET /api/smbios/esp-show`, `POST /api/smbios/esp-apply`
(requires `confirm=apply`).


## Importing a VM created by LSM

The setup wizard's import step accepts either a disk image or a
complete LSM VM: choose **LSM VM folder** and pick a VM
folder (containing `vm.toml`) or an LSM root — when the root contains
several VMs (`runtime/reims-ctl/vms/*`) you choose which one. The
system disk (including an absolute/external `disk =` path in
`vm.toml`), OpenCore image with its SMBIOS identity, OVMF code/NVRAM,
CPU/memory, display mode and agent-ISO mount state are copied into the
current LSM root and registered under the chosen name; absolute paths
in the copied `vm.toml` are rewritten to the copy. A running source
VM, a name conflict, missing files and insufficient free space are
refused before copying, and the source VM is never modified. Imported
VMs get an `lsm-vm.json` metadata file so future versions recognise
the folder directly. CLI/API equivalents:

```sh
lsm vm inspect <vm-folder-or-lsm-root>
lsm vm import <vm-folder-or-lsm-root> [--source-vm NAME] [--name NAME]
# POST /api/setup/import/inspect and /api/setup/import
#   {"source_kind":"vm","source_vm_name":"...","path":"...","vm_name":"..."}
```

## One-line installer

```sh
/bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Long0823-1/Linux-Subsystem-for-macOS/main/install.sh)"
```

`install.sh` shows an install dialog when a GUI is available
(confirmation, install location, progress, failure reason + retry,
completion, Manager launch) and falls back to the terminal with the
reason when it is not. It checks/installs dependencies, fetches or
updates the source, builds, installs, creates the desktop entry and
the LSM desktop shortcut, and opens the Manager. Re-running updates
in place; existing VM data is preserved.
