# Linux Subsystem for macOS

**Like WSL — but for macOS apps.**

> Forked from [WSM](https://github.com/mxhm11cr/WSM)
> (Windows Subsystem for macOS) by mxhm11cr and contributors.
> This fork retargets WSM to Linux: macOS runs in a QEMU/KVM x86_64
> virtual machine with the Linux Subsystem for macOS graphics runtime,
> and macOS apps are presented on the Linux desktop — as a full macOS
> desktop or individual rootless windows (both verified;
> see Status).

Linux Subsystem for macOS is independent of Apple and Microsoft.
macOS is downloaded directly from Apple during setup and is never
redistributed by this project.

## Status

Early, actively developed. The tested/supported host target is
**Arch Linux x86_64 with KVM** (verified with a Radeon RX 570); other
distributions are untested. Windows is not a target of this repository
(see "Windows policy" below).

Verified on real hardware:

- Fresh install with pre-entered account/locale settings, running
  headless (no macOS window shown) with progress in the Manager and via
  `lsm setup-progress --watch`, finishing on the macOS desktop.
- LSM runtime boot; macOS Tahoe desktop with audio, mouse, keyboard and
  GPU working; Manager/CLI; SMBIOS editing (including directly in the
  OpenCore ESP); disk-image import; variable memory/disk sizing.
- Metal **compute** in the guest.
- Guest-agent ISO generation, mount/unmount (idempotent) and guest
  visibility (`packaging/linux/agent-iso.sh build|mount|status|unmount`).
- Rootless (`window` mode) app windows with live pixels: Screen
  Recording for `lsm-guest-agent` is auto-granted during setup /
  guest-agent install (no user toggle), and Calculator/TextEdit
  windows presented live frames on the Linux desktop.
- Clipboard sharing with the real guest in both directions.
- Installed-app discovery with icons: Manager **Refresh apps** (or
  `lsm apps-sync`) lists apps from `/Applications`,
  `/System/Applications` (including Utilities), `~/Applications`, and
  Finder, with name, bundle ID, version, and path. Icons are rendered
  in macOS (so `CFBundleIconFile`, `CFBundleIconName`, and `Assets.car`
  all work), cached as PNGs on Linux, shown in Mac Apps with search and
  last-fetched time, and used for the per-app desktop shortcut (`Icon=`) when you create one from the launcher.
  Cached apps/icons remain visible while the guest is disconnected.
- Auto-login, Dock visibility and powernap suppression after guest
  reboot; headless-to-desktop restart from Mac Apps.
- Post-install SIP adjustment in VM Settings (or `lsm vm sip
  show|apply|restore <name>`): SIP enabled (`0x0`), minimal relaxation
  (`0x2`), strong OCLP/root-patched relaxation (`0xFFF`), or a custom
  `csr-active-config`, with boot-args edited separately. Temporary
  application restores the original values automatically after the next
  boot ends; permanent application keeps them. A whole-image backup of
  `opencore.qcow2` is kept before every change, Restore returns to the
  original values, changes apply at next start, and applying while the
  VM runs queues the change for the next start. Only the selected VM's
  OpenCore is modified.
- LSM VM import/export: a VM can be exported from VM Settings (or
  `lsm vm export <name> <dest-folder>`) as a portable `<name>.lsm-vm`
  folder — disk copied as-is, never converted, optionally including the
  LSM runtime — and re-imported with the LSM VM folder import. If an
  import destination is missing LSM runtime/QEMU/prebuilt components,
  LSM repairs them automatically (from another LSM root on the machine,
  or by fetching/building them) before VM operations, with progress
  shown in the Manager.

Implemented but **not yet verified / not yet working end-to-end**:

- Rootless input/focus/resize/close through the Linux compositor
  (live frames and clipboard are verified; synthetic input is not).
- Installing from the guest-agent ISO inside an imported macOS
  (ISO generation, mount/unmount and guest visibility are verified;
  the in-guest install pass on an imported disk is not).
- Metal beyond compute (full app rendering is not claimed).

Do not treat unverified items as finished features.

## How it works

- **Host**: Linux x86_64 with KVM (`/dev/kvm`). ARM64 guests are out
  of scope; QEMU is x86_64 only.
- **Graphics**: the Linux Subsystem for macOS graphics runtime —
  a custom QEMU and GPU library, driven through `lsm runtime`.
- **Boot**: OpenCore + OVMF. SMBIOS identity (product name, serial,
  MLB, UUID, ROM) is freely editable and can be auto-generated per
  Mac model.
- **Display modes**: `window` (rootless individual app windows) or
  `desktop` (full macOS desktop), switchable in Manager/CLI. The rootless
  window backend is selectable too: Auto (native Wayland in a Wayland
  session, X11 otherwise), X11/Xwayland, or native Wayland (xdg-shell
  surfaces, no Xwayland). Switching applies immediately without stopping
  the VM. On Wayland the compositor owns window position, so host-side
  moves are visual only; clipboard uses wl-copy/wl-paste or Klipper. Rootless display scale is Auto (host monitor DPI: fractional scale per monitor on Wayland, Xft.dpi on X11) or a manual 100-200% multiplier in VM Settings / `lsm display-scale`, applied immediately and preserved across reinstall; the guest agent captures at the macOS display backing scale, so a HiDPI guest display renders sharp instead of being upscaled. Guest display resolution is selectable in VM Settings (1280x720 to 3840x2160, applied on next VM start, `vm.toml` backed up first); 3840x2160 makes macOS offer a HiDPI "looks like 1920x1080" mode for true Retina-sharp rootless windows. Host IME committed text reaches macOS apps on both backends (Wayland text-input-v3, X11 XIM); preedit is rendered by the host IM.
- **Integration**: Linux `.desktop` shortcuts launch macOS apps; the
  daemon wakes the VM and verifies a logged-in Finder session first.

## Homebrew in the Golden Gate guest

Do **not** use the official Homebrew installer inside a Golden Gate
guest:

```sh
/bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"
# Homebrew on macOS is only supported on Apple Silicon processors!
```

The guest kernel reports x86_64, so the official installer refuses
to run, and a stock install would select the Intel prefix and
x86_64 bottles anyway. ARM64 binaries run in the guest through
HaoExec, so use the bundled script instead, which installs ARM64
Homebrew into `/opt/homebrew` and forces arm64 bottle selection
while Homebrew's own shell/ruby stay native:

```sh
# inside the Golden Gate guest, as the logged-in user (not root)
sh scripts/lsm-homebrew-arm64.sh
eval "$(/opt/homebrew/bin/brew shellenv)"
brew install git jq ripgrep   # arm64_golden_gate bottles
```

Notes:

- Re-running the script is idempotent; if a `brew update`
  overwrites the patched files, re-run it to repair the install.
- Bottles are `arm64_golden_gate`. Source builds still need a
  compiler (Command Line Tools), which the script does not install.

## Install

One line, Homebrew-style. An install dialog opens (confirmation,
install location, progress, failure reason + retry, completion,
Manager launch); without a GUI it explains why and falls back to the
terminal. Re-running updates in place and preserves existing settings and
VM data: storage root, current VM, display mode and window backend, CPU/memory/HDD settings,
SMBIOS, SIP/boot-args state, agent-ISO state, Mac Apps, shortcuts and
Manager/daemon settings are backed up before the update, verified after
it, and restored if anything unexpectedly overwrote them. Settings are
reset only when explicitly requested with `--reset-settings` (a backup is
kept; VM disks are not deleted):

```sh
/bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Long0823-1/Linux-Subsystem-for-macOS/main/install.sh)"
```

### Installation requirements

Host: Linux x86_64 with KVM (`/dev/kvm` accessible to your user), a
Vulkan-capable GPU with a working Vulkan ICD (the LSM graphics runtime renders through
Vulkan), and a graphical session (Wayland/Xwayland or X11) for the
Manager, full-desktop mode and rootless windows. ARM64 is out of scope;
QEMU is x86_64 only.

#### Required software

| Software | Used for |
|---|---|
| `bash`, `sh`, coreutils, `tar`, `gzip` | installer and packaging scripts; `.img.gz` disk import; supplying QEMU host libraries |
| `curl` | one-line installer, macOS/runtime downloads, automatic repair downloads |
| `git` | fetching LSM and LSM runtime sources |
| C++ compiler (`g++` / GCC) | building LSM (`lsm`, `lsmd`, Manager glue) |
| **CMake** | full install including the Manager (without it only an explicit CLI-only fallback build is possible) |
| Qt6 Widgets + Qt6 WebEngine + Qt6 Network (development files) | Manager app and install dialog |
| OpenSSH client (`ssh`, `scp`, `ssh-keygen`) | guest provisioning, guest-agent install, apps-sync, session policy |
| `qemu-img` | disk-image inspect/import/resize, OpenCore ESP (SMBIOS) editing |
| `mtools` (`mcopy`) | reading/writing `config.plist` in the OpenCore ESP |
| `bsdtar` (libarchive) **or** `xorriso` | building the guest-agent ISO (`bsdtar` also extracts `.dmg`/app archives) |
| QEMU host libraries: SPICE server, libslirp, libcacard | the custom LSM QEMU binary links them; on Arch LSM can also supply them user-locally under `<LSM root>/deps` automatically |
| Vulkan loader + GPU ICD (e.g. Mesa RADV/ANV) | LSM GPU rendering |
| `libX11.so.6` (runtime library) | rootless X11/Xwayland backend and X11 clipboard, loaded dynamically |
| `libwayland-client.so.0` (runtime library) | native Wayland rootless backend (xdg-shell), loaded dynamically; only needed for the Wayland/Auto-in-Wayland backend |
| `libXrandr.so.2` (runtime library) | per-monitor geometry/DPI detection in the X11 rootless backend, loaded dynamically; without it X11 falls back to the global Xft.dpi scale |
| `sudo` (or `pkexec` in GUI installs) | only when the installer must install missing dependencies for you |

#### Recommended / optional

| Software | Used for |
|---|---|
| Ninja | faster CMake builds (CMake falls back to another generator) |
| `pkg-config` | Qt6 detection in the install dialog build |
| PipeWire (`pw-cat`) or PulseAudio (`pacat`) | guest audio playback (first found wins) |
| `wl-copy`/`wl-paste` (wl-clipboard), `xclip`, `xsel`, or KDE Klipper via `qdbus6` | clipboard sync fallbacks (native X11 clipboard works without them) |
| `zenity` or `kdialog` | installer dialog fallback when the Qt dialog cannot be built; otherwise the installer uses the terminal |
| `7z`/`7zz` (7-Zip) | extracting app archives when `bsdtar` is absent |
| systemd (user session) | optional `lsmd.service` autostart; LSM also runs without it |
| `sha256sum` (coreutils) | agent-ISO manifest checksums |
| `ydotool` (plus `/dev/uinput` access) or `kdotool` | only for unattended real-seat input verification on Wayland; normal use needs neither — LSM also exposes `POST /api/stream/input-test` which synthesizes input through the same compositor callback path |

#### Fetched / built automatically (not pre-installed by you)

- **Linux Subsystem for macOS runtime**: the runtime control, the
  custom QEMU (`qemu-system-x86_64`), GPU library, prebuilt ROM/kexts
  and ambrosia are built by `packaging/linux/install-lsm-runtime.sh`
  (the upstream build script, which may itself ask to install distro
  packages / Rust via sudo/rustup — Rust/`cargo` is therefore needed
  only for that build, not for LSM itself). If an import destination is
  missing these components, LSM repairs them automatically from another
  LSM root on the machine, or by running that script.
- **macOS installer/recovery image**: downloaded from Apple during
  fresh installation.
- **Guest-side tools** (`codesign`, `csreq`, `sqlite3`, `launchctl`,
  `defaults`, `pmset`, `caffeinate`, …) are part of macOS itself; the
  prebuilt `lsm-guest-agent` ships with LSM, so no Xcode/Command Line
  Tools are needed in the guest.

The one-line installer checks the required tools before building and
offers to install the missing ones. For example, if it reports
`Missing dependencies: cmake`, install CMake and the other requirements
first, or approve the installer's dependency-install step.

Arch Linux:

```sh
sudo pacman -S --needed git curl gcc cmake ninja qt6-base qt6-webengine \
  tar openssh qemu-img mtools libarchive spice libslirp libcacard \
  vulkan-icd-loader libx11 libxrandr wayland
# optional: pipewire wl-clipboard xclip zenity 7zip ydotool
```

Debian / Ubuntu:

```sh
sudo apt-get update
sudo apt-get install -y git curl g++ cmake ninja-build qt6-base-dev \
  qt6-webengine-dev tar openssh-client qemu-utils mtools \
  libarchive-tools libspice-server1 libslirp0 libcacard0 libvulkan1 libx11-6 libxrandr2 libwayland-client0
# optional: pipewire-bin wl-clipboard xclip zenity 7zip ydotool
```

Fedora:

```sh
sudo dnf install -y git curl gcc-c++ cmake ninja-build qt6-qtbase-devel \
  qt6-qtwebengine-devel tar openssh-clients qemu-img mtools bsdtar \
  spice-server libslirp libcacard vulkan-loader libX11 libXrandr libwayland-client
# optional: pipewire-utils wl-clipboard xclip zenity 7zip ydotool
```

## Build and install (Arch Linux, manual)

Prerequisites: Arch Linux x86_64, KVM (`/dev/kvm` accessible), `git`,
`curl`, GCC, CMake, Ninja (recommended), and for the Qt Manager app
`qt6-base` and `qt6-webengine`. CMake is required for the full install;
without it, only an explicit CLI-only fallback build is possible and the
Manager app is not installed.

```sh
packaging/linux/install-lsm-runtime.sh   # LSM runtime + custom QEMU/GPU library
packaging/linux/installer.sh       # build, install, isolated instance, setup
lsm doctor
lsm setup-progress --watch         # background install stage/elapsed progress
```

### Isolated instance (recommended entry point)

`installer.sh` never touches existing VMs/disks. It prepares an
isolated instance — its own LSM root, VM name and ports — reusing
already-built LSM runtime assets read-only via symlinks:

```sh
packaging/linux/installer.sh --isolated NAME           # default: user-verify
packaging/linux/installer.sh --isolated NAME --smoke   # verify only; no install
~/.local/bin/lsm-NAME          # reopen this instance's Manager (setup)
source ~/lsm-NAME.env   # LSM_ROOT / VM name / ports for this instance
lsm setup-progress --watch
```

The instance root is `~/.local/share/lsm-NAME`, the VM is `lsm-NAME`,
and `~/lsm-NAME.env` carries its environment. `--smoke` only checks
the installer entry, daemon health, setup page and pre-start
validation; it does not begin a macOS installation.

### Guest-agent ISO (imported disks)

For an imported existing macOS disk, the guest agent can be delivered
as an ISO (generation, mount/unmount and guest visibility verified;
installing from it inside an imported macOS is not yet verified):

```sh
packaging/linux/agent-iso.sh build     # $LSM_ROOT/agent/lsm-guest-agent.iso
packaging/linux/agent-iso.sh mount     # attach to the VM (next start)
packaging/linux/agent-iso.sh status
packaging/linux/agent-iso.sh unmount
```

macOS never auto-runs ISO content: installation runs over SSH when
LSM already has guest access, or by double-clicking `install.command`
in Finder. Screen Recording for `lsm-guest-agent` is auto-granted
during setup / guest-agent install; if that ever fails, the Manager
shows the manual fallback (System Settings > Privacy & Security >
Screen & System Audio Recording) and detects the grant automatically.

## Windows policy

LSM is Linux-only. This repository ships no Windows installer, no
winget package and no Windows release; for Windows use upstream
[WSM](https://github.com/mxhm11cr/WSM). Shared upstream `WIN32` code
and a legacy Windows CI job remain only as a compile guard for shared
code and are unsupported. Fork attribution and third-party licenses
(including the WebView2 and QEMU/WHPX notices for that legacy code)
are preserved in [NOTICE](NOTICE) and
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## Naming note

User-facing branding is **Linux Subsystem for macOS (LSM)**: the
`lsm`/`lsmd`/`lsmlaunch`/`LsmManager` commands, `LSM_*` environment
variables, `~/.local/share/lsm` and the `lsm-default` VM are primary.
The old `wsm`/`wsmd`/`wsmlaunch`/`WsmManager` names, `WSM_*` variables,
an existing `~/.local/share/wsm` root and an existing `wsm-default` VM
remain as compatibility aliases so existing installations keep working;
they are not shown in the UI.

## Contributing and support

- [CONTRIBUTING.md](CONTRIBUTING.md) — how to contribute; behavioral
  changes require real-environment testing.
- [SUPPORT.md](SUPPORT.md) — getting help and diagnostics.
- [SECURITY.md](SECURITY.md) — private vulnerability reporting.
- Issues: <https://github.com/Long0823-1/Linux-Subsystem-for-macOS/issues>

Upstream WSM (Windows) lives at <https://github.com/mxhm11cr/WSM>;
please report Linux-specific problems here, not upstream.

## License

Apache-2.0. See [LICENSE](LICENSE), [NOTICE](NOTICE) and
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). Original WSM code
and documentation are copyright mxhm11cr and WSM contributors;
third-party components (QEMU and others; see THIRD_PARTY_NOTICES.md) retain their
own licenses.

## Support / 開発支援

開発・保守活動をKo-fiで支援できます。

[Ko-fiで支援する](https://ko-fi.com/long0823)

You can support development and maintenance on Ko-fi.

[Support on Ko-fi](https://ko-fi.com/long0823)
