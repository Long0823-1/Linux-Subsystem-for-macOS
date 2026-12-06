# Linux Subsystem for macOS

**Like WSL — but for macOS apps.**

> Forked from [WSM](https://github.com/mxhm11cr/WSM)
> (Windows Subsystem for macOS) by mxhm11cr and contributors.
> This fork retargets WSM to Linux: macOS runs in a QEMU/KVM x86_64
> virtual machine with [reims-vgpu](https://github.com/steelbrain/reims-vgpu),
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
- reims-vgpu boot; macOS Tahoe desktop with audio, mouse, keyboard and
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
- Auto-login, Dock visibility and powernap suppression after guest
  reboot; headless-to-desktop restart from Mac Apps.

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
- **Graphics**: [reims-vgpu](https://reims-vgpu.com/) custom QEMU and
  GPU library, driven through `reims-ctl`.
- **Boot**: OpenCore + OVMF. SMBIOS identity (product name, serial,
  MLB, UUID, ROM) is freely editable and can be auto-generated per
  Mac model.
- **Display modes**: `window` (rootless individual app windows) or
  `desktop` (full macOS desktop), both verified and switchable in
  Manager/CLI.
- **Integration**: Linux `.desktop` shortcuts launch macOS apps; the
  daemon wakes the VM and verifies a logged-in Finder session first.

## Fresh install

Enter your settings first — account name, display name, password,
language, region, keyboard and time zone are all freely chosen
(defaults are only input aids) — and installation runs headless (no
macOS window; watch the Manager progress bar/stages or
`lsm setup-progress --watch`) and finishes on the macOS desktop, with
sleep/display-off/screen-lock prevention, SSH key access, guest-agent
staging and Linux app shortcuts. Auto-login after a later reboot is
verified. Invalid values are rejected before installation starts.
The password is held only transiently and erased after setup is
applied; it is never stored in settings, logs or argv.

```sh
lsm setup --username taro --display-name "Taro Yamada" \
  --language ja-JP --region JP \
  --keyboard com.apple.keylayout.Japanese --timezone Asia/Tokyo
```

Or use the Account step in the Manager setup wizard.

Imported existing disk images (raw `.img` including partition-only
images, VMDK, VDI, qcow2, VHD/VHDX) are copy-converted without
modifying the source; only imported disks need the manual
guest-integration pass afterwards. A complete VM created by LSM can
also be imported — pick its VM folder, or an LSM root containing
several VMs and choose one; disk, OpenCore/SMBIOS, OVMF/NVRAM and
settings are copied and the source VM is never modified
(`lsm vm inspect|import <folder>`). See [docs/LINUX.md](docs/LINUX.md).

## Install

One line, Homebrew-style. An install dialog opens (confirmation,
install location, progress, failure reason + retry, completion,
Manager launch); without a GUI it explains why and falls back to the
terminal. Re-running updates in place and preserves existing VM data:

```sh
/bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Long0823-1/Linux-Subsystem-for-macOS/main/install.sh)"
```

### Installation requirements

- Linux x86_64 with KVM available (`/dev/kvm` accessible to your user)
- `bash`, `curl`, and `git`
- A C++ compiler (`g++` / GCC)
- **CMake** (required for the full install, including the Manager)
- Ninja (recommended; CMake can use another generator when Ninja is absent)
- Qt6 Widgets and Qt6 WebEngine development files for the Manager and
  install dialog. Without a GUI dialog backend (Qt6 Widgets, `zenity`,
  or `kdialog`), the installer falls back to the terminal.
- `sudo` access if missing dependencies must be installed automatically

The one-line installer checks these tools before building. For example,
if it reports `Missing dependencies: cmake`, install CMake and the other
requirements first, or approve the installer's dependency-install step.

Arch Linux:

```sh
sudo pacman -S --needed git curl gcc cmake ninja qt6-base qt6-webengine
```

Debian / Ubuntu:

```sh
sudo apt-get update
sudo apt-get install -y git curl g++ cmake ninja-build qt6-base-dev libqt6webenginewidgets6-dev
```

Fedora:

```sh
sudo dnf install -y git curl gcc-c++ cmake ninja-build qt6-qtbase-devel qt6-qtwebengine-devel
```

## Build and install (Arch Linux, manual)

Prerequisites: Arch Linux x86_64, KVM (`/dev/kvm` accessible), `git`,
`curl`, GCC, CMake, Ninja (recommended), and for the Qt Manager app
`qt6-base` and `qt6-webengine`. CMake is required for the full install;
without it, only an explicit CLI-only fallback build is possible and the
Manager app is not installed.

```sh
packaging/linux/install-reims.sh   # reims-ctl + custom QEMU/GPU library
packaging/linux/installer.sh       # build, install, isolated instance, setup
lsm doctor
lsm setup-progress --watch         # background install stage/elapsed progress
```

### Isolated instance (recommended entry point)

`installer.sh` never touches existing VMs/disks. It prepares an
isolated instance — its own LSM root, VM name and ports — reusing
already-built reims-vgpu runtime assets read-only via symlinks:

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
third-party components (QEMU, reims-vgpu, and others) retain their
own licenses.
