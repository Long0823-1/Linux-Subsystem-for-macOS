# WSM on Arch Linux

Linux support is on the `feature/arch-linux-port` branch. The Windows build is
kept behind `WIN32` CMake/source conditionals.

## Build and install (user-local)

```sh
packaging/linux/build-user.sh
~/.local/bin/wsm doctor
~/.local/bin/WsmManager
```

`build-user.sh` uses CMake/Ninja when present and falls back to a direct
`g++` build on minimal Arch installs without them. It installs binaries to
`~/.local/bin`, the Manager UI to `~/.local/share/wsm/manager`, a desktop
entry to `~/.local/share/applications/wsm.desktop`, and a user service unit
to `~/.config/systemd/user/wsmd.service` (not enabled automatically).

With CMake:

```sh
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-linux
ctest --test-dir build-linux --output-on-failure
```

## What runs on Linux

- XDG paths (`WSM_ROOT`, `XDG_DATA_HOME`, `XDG_CONFIG_HOME`), KVM/GPU/RAM/CPU
  host probe (`wsm doctor`).
- QEMU/KVM command generation and process management, POSIX AF_UNIX QMP
  (status, input, screendump, stop/powerdown, snapshots, USB host devices).
- Manager UI (existing HTML/JS) served by `wsmd` on `127.0.0.1:17421` with
  the apps/VM/setup/settings/update/USB/share/diagnostics API.
- App registry: `.app`/Mach-O inspection, `.dmg`/`.pkg`/archive extraction via
  `7z`/`7zz`/`bsdtar`, XDG `.desktop` entries and MIME handlers.
- Guest bridge TCP protocol dispatch to the rootless compositor, clipboard
  (`wl-copy`/`xclip`/`xsel`) and audio (`pw-cat`/`pacat`).
- Rootless windows through X11/Xwayland (libX11 is loaded dynamically; no X11
  development headers are required). Native Wayland window management is not
  implemented yet; on KDE Wayland the windows appear through Xwayland.
- WebDAV share of `$HOME` for the guest (`~/Linux/home`), token-protected.
- Provisioning asset discovery and `reims-ctl` invocation when a Linux
  runtime is installed.

## Runtime assets still required for macOS

This repository does not contain the macOS runtime: Linux `reims-ctl` /
`reims-util`, the reims-vgpu custom QEMU, prebuilt GPU ROM/kexts,
OpenCore/OVMF images, a provisioned macOS disk, or the guest account/agent.
Without them WSM starts, the Manager and setup plan work, and setup fails
explicitly naming the missing component instead of pretending to install.

Expected layout under the WSM root (`~/.local/share/wsm` by default):

```text
cache/cargo/bin/reims-ctl
runtime/reims-ctl/qemu/current/bin/qemu-system-x86_64
runtime/reims-ctl/prebuilt/...
runtime/reims-ctl/vms/wsm-default/{disk.qcow2,opencore.qcow2,OVMF_CODE.fd,OVMF_VARS.fd}
```

Overrides: `WSM_QEMU_BINARY`, `WSM_SYSTEM_DISK`, `WSM_OPENCORE_DISK`,
`WSM_OVMF_CODE`, `WSM_OVMF_VARS`, `WSM_QMP_SOCKET`, `WSM_DISPLAY`
(`none|gtk|sdl|vnc`), `WSM_AUDIO` (`none|pa|pipewire|alsa|sdl`),
`WSM_REIMS_VGPU=0` for a standard-QEMU VGA guest, `WSM_HEADLESS=0`,
`WSM_GUEST_SSH_TARGET`/`WSM_GUEST_SSH_KEY` for SSH app launch fallback.

System packages for a standard QEMU guest on Arch: `qemu-system-x86`,
`edk2-ovmf`. Optional: `wl-clipboard` or `xclip` for clipboard,
`zenity` or `kdialog` for file pickers, `7zip` for `.dmg`/`.pkg` extraction.

## Known limitations

- The reims-vgpu runtime is built separately (see below); until
  `install-reims.sh` has run on the host, real macOS app rootless
  rendering is unverified.
- Automatic self-update is intentionally unsupported on Arch; update the
  checkout/package and reinstall. Runtime data is preserved.
- Tray icon (StatusNotifier) is not implemented; use the Manager window,
  `.desktop` entries, or `systemctl --user` for the daemon.

## reims-vgpu runtime (QEMU + GPU)

QEMU on Linux is the reims-vgpu custom QEMU, x86_64 only; ARM64 QEMU / arm64 macOS guests are out of scope. Build it with:

```sh
packaging/linux/install-reims.sh
```

This clones https://github.com/steelbrain/reims-vgpu (to `~/reims-vgpu`,
override `WSM_REIMS_SRC`) and runs its `scripts/install-ctl.sh --yes`
with `XDG_DATA_HOME=$WSM_ROOT/runtime`, `XDG_CACHE_HOME=$WSM_ROOT/cache`
and `CARGO_INSTALL_ROOT=$WSM_ROOT/cache/cargo`, so `reims-ctl`, the custom
QEMU and the GPU library land in the layout above. The upstream installer
may ask to install distro packages (sudo pacman) and Rust (rustup).
Walkthrough: https://reims-vgpu.com/#walkthrough

WSM then drives it directly:

```sh
wsm reims doctor
wsm reims create wsm-default --macos tahoe
wsm reims start wsm-default
wsm reims show wsm-default
wsm reims command wsm-default
```

The daemon exposes `/api/reims/doctor|list|show|command`, and setup
provisioning runs `reims-ctl create wsm-default --macos tahoe ...`.

## OpenCore SMBIOS

Free-form editing and per-model generation for OpenCore
`PlatformInfo>Generic` (`SystemProductName`, `SystemSerialNumber`, `MLB`,
`SystemUUID`, `ROM`, `BoardProduct`). Applies keep a timestamped
`.bak-<epoch>` copy beside the config and verify by re-reading.

```sh
wsm smbios models
wsm smbios generate --model iMac20,1
wsm smbios show  EFI/OC/config.plist
wsm smbios apply EFI/OC/config.plist --model iMac20,1
wsm smbios set   EFI/OC/config.plist --serial C02ABC123PN5 --rom 02:11:22:33:44:55
```

Daemon: `GET /api/smbios/models`, `GET /api/smbios/generate?model=iMac20,1`,
`GET /api/smbios/show?path=...`, `POST /api/smbios/apply` (key=value lines:
`path`, `model`, `seed`, `product`, `serial`, `mlb`, `uuid`, `rom`,
`board_product`). Generated serials/MLBs are format-consistent for the
model, not Apple-registered identifiers.
