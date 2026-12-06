# Linux Subsystem for macOS

**Like WSL — but for macOS apps.**

> Forked from [WSM](https://github.com/mxhm11cr/WSM)
> (Windows Subsystem for macOS) by mxhm11cr and contributors.
> This fork retargets WSM to Linux: macOS runs in a QEMU/KVM x86_64
> virtual machine with [reims-vgpu](https://github.com/steelbrain/reims-vgpu),
> and macOS apps are presented on the Linux desktop — as individual
> rootless windows or as a full macOS desktop.

Linux Subsystem for macOS is independent of Apple and Microsoft.
macOS is downloaded directly from Apple during setup and is never
redistributed by this project.

## Status

Early, actively developed. Verified on Arch Linux (x86_64, KVM,
Radeon RX 570): reims-vgpu boot, macOS Tahoe reaching the desktop with
audio, mouse, keyboard and GPU working, Manager/CLI, SMBIOS editing
(including directly in the OpenCore ESP), disk-image import, variable
memory/disk sizing, and window/desktop display modes.

Implemented but **not yet verified end-to-end on real hardware**:

- Fresh install with pre-entered account/locale settings finishing on
  the auto-logged-in desktop (covered by unit and mock tests).
- Rootless display of real macOS apps, clipboard with the real guest,
  and the Metal API surface.
- Guest-agent build on a fresh guest without Command Line Tools.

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
  `desktop` (full macOS desktop), switchable in Manager/CLI.
- **Integration**: Linux `.desktop` shortcuts launch macOS apps; the
  daemon wakes the VM and verifies a logged-in Finder session first.

## Fresh install

Enter your settings first — account name, display name, password,
language, region, keyboard and time zone are all freely chosen
(defaults are only input aids) — and installation finishes on the
macOS desktop with auto-login, sleep/display-off/screen-lock
prevention, SSH key access, guest-agent staging and Linux app
shortcuts. Invalid values are rejected before installation starts.
The password is held only transiently and erased after setup is
applied; it is never stored in settings, logs or argv.

```sh
wsm setup --username taro --display-name "Taro Yamada" \
  --language ja-JP --region JP \
  --keyboard com.apple.keylayout.Japanese --timezone Asia/Tokyo
```

Or use the Account step in the Manager setup wizard.

Imported existing disk images (raw `.img` including partition-only
images, VMDK, VDI, qcow2, VHD/VHDX) are copy-converted without
modifying the source; only imported disks need the manual
guest-integration pass afterwards. See [docs/LINUX.md](docs/LINUX.md).

## Build and install (Arch Linux)

```sh
packaging/linux/install-reims.sh   # reims-ctl + custom QEMU/GPU library
packaging/linux/build-user.sh      # build + install to ~/.local
wsm doctor
wsm manager --setup
```

CMake is used when available; a direct g++ build is the fallback for
minimal installs.

## Naming note

User-facing branding is **Linux Subsystem for macOS**. Internal
identifiers (`wsm`, `wsmd`, `~/.local/share/wsm`, bundle IDs, guest
paths) intentionally keep their WSM names for compatibility with
existing installations and the upstream codebase.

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
