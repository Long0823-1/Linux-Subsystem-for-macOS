# Legacy macOS (Lion .. Sequoia): design to leave "planned"

Status 2026-12-13: profiles are defined in code
(`vm_legacy_profile()` in `src/lsm-runtime/src/vm_install.cpp`) and
shown by `lsm vm catalog` / `GET /api/vm/install/catalog`. **No legacy
release is installable by LSM yet** — every one stays `planned`.
Install + guest-agent frame are demonstrated for Big Sur, Mojave and
El Capitan (below), but there is no LSM automated install route and
no registered-VM rootless/apps-sync run through lsmd yet, so the
promotion gates are not all met. The catalog also lists
Lion 10.7 .. Yosemite 10.10 (planned, paused by user instruction).

## 1. Apple-official installer routes (verified 2026-12-11)

Source: Apple Support 102662, "How to download and install macOS"
(published 2026-09-14), https://support.apple.com/en-us/102662

| macOS | Official route | Direct URL |
|---|---|---|
| El Capitan 10.11 | browser `.dmg` | `http://updates-http.cdn-apple.com/2019/cert/061-41424-20191024-218af9ec-cf50-4516-9011-228c78eda3d2/InstallMacOSX.dmg` |
| Sierra 10.12 | browser `.dmg` | `http://updates-http.cdn-apple.com/2019/cert/061-39476-20191023-48f365f4-0015-4c41-9f44-39d3d2aca067/InstallOS.dmg` |
| High Sierra 10.13 .. Sequoia 15 | Mac App Store links on the same page | none — Apple gates the download on a compatible Mac |
| Tahoe 26 / Golden Gate 27 | Software Update / Terminal | existing LSM routes |

### macrecovery route (adopted 2026-12-11, user-supplied)

OpenCorePkg 1.0.8 `Utilities/macrecovery/macrecovery.py` downloads the
Apple recovery image for Lion..Tahoe directly, given a board-id/MLB
pair from its `recovery_urls.txt`. This removes the App Store
compatible-Mac gate (the former main Mojave blocker) without mirrors:
the image still comes from Apple, and the chunklist is verified by
macrecovery itself. It is an **online installer** — the guest needs
working network inside Recovery during installation, so the legacy NIC
(e1000 up to Catalina) must work there; that is a promotion gate.

| macOS | macrecovery command |
|---|---|
| Lion 10.7 | `python3 ./macrecovery.py -b Mac-C3EC7CD22292981F -m 00000000000F0HM00 download` |
| Mountain Lion 10.8 | `python3 ./macrecovery.py -b Mac-7DF2A3B5E5D671ED -m 00000000000F65100 download` |
| Mavericks 10.9 | `python3 ./macrecovery.py -b Mac-F60DEB81FF30ACF6 -m 00000000000FNN100 download` |
| Yosemite 10.10 | `python3 ./macrecovery.py -b Mac-E43C1C25D4880AD6 -m 00000000000GDVW00 download` |
| El Capitan 10.11 | `python3 ./macrecovery.py -b Mac-FFE5EF870D7BA81A -m 00000000000GQRX00 download` |
| Sierra 10.12 | `python3 ./macrecovery.py -b Mac-77F17D7DA9285301 -m 00000000000J0DX00 download` |
| High Sierra 10.13 | `python3 ./macrecovery.py -b Mac-7BA5B2D9E42DDD94 -m 00000000000J80300 download` |
| Mojave 10.14 | `python3 ./macrecovery.py -b Mac-7BA5B2DFE22DDD8C -m 00000000000KXPG00 download` |
| Catalina 10.15 | `python3 ./macrecovery.py -b Mac-CFF7D910A743CAAF -m 00000000000PHCD00 download` |
| Big Sur 11 | `python3 ./macrecovery.py -b Mac-2BD1B31983FE1663 -m 00000000000000000 download` |
| Monterey 12 | `python3 ./macrecovery.py -b Mac-E43C1C25D4880AD6 -m 00000000000000000 download` |
| Ventura 13 | `python3 ./macrecovery.py -b Mac-B4831CEBD52A0C4C -m 00000000000000000 download` |
| Sonoma 14 | `python3 ./macrecovery.py -b Mac-827FAC58A8FDFA22 -m 00000000000000000 download` |
| Sequoia 15 | `python3 ./macrecovery.py -b Mac-7BA5B2D9E42DDD94 -m 00000000000000000 download` |
| Tahoe 26 | `python3 ./macrecovery.py -b Mac-CFF7D910A743CAAF -m 00000000000000000 -os latest download` |

`lsm vm catalog` and `GET /api/vm/install/catalog`
(`macrecovery_command`) print the same command per OS
(`macrecovery_command()` in vm_install.cpp). The downloaded
`com.apple.recovery.boot/BaseSystem.dmg` + `.chunklist` go on a FAT32
GPT image beside the OpenCore ESP, exactly like the Golden Gate
installer image layout. Download/boot verification in LSM is still
pending; legacy releases stay `planned` until the gates below pass.

Both `.dmg` links answered HTTP 200 from Apple's CDN on 2026-12-11
(not downloaded: see "why no test install yet"). The `.dmg` contains a
`.pkg`; running it on a Mac puts `Install OS X El Capitan.app` /
`Install macOS Sierra.app` in `/Applications`.

Rules LSM follows here:

- Only Apple hosts are ever fetched: `updates-http.cdn-apple.com`,
  `updates.cdn-apple.com`, `support.apple.com`, `apps.apple.com`
  (enforced by `apple_official_installer_url()`, exact-host match).
- No mirrors, no third-party images. App Store releases get **no**
  invented URL: `legacy_installer_plan()` refuses them with the reason.
- The macrecovery route above supersedes the former Mojave blocker
  (App Store compatible-Mac gate). sucatalog mirrors remain unused.
- Apple publishes no SHA-256 for these installers. Verification is the
  package signature: `pkgutil --check-signature` / `spctl` inside a
  macOS guest before the image is trusted, plus size sanity.

### From installer to bootable image (to verify)

Two candidate conversions, neither verified in LSM yet:

1. **Modern guest as factory** (preferred): in the existing Tahoe VM,
   expand the `.pkg`, run `createinstallmedia` onto an attached blank
   disk image, detach, boot the legacy VM from that image. Touches the
   running VM only by attaching a scratch disk — schedule it when the
   guest is idle, never during another install.
2. **Offline on Linux**: `7z` can open the `.pkg` (xar) and the UDIF
   `.dmg`; `dmg2img`-class tools convert `InstallESD.dmg` /
   `BaseSystem.dmg` to raw for direct SATA attach. Faster, but UDIF
   chunk types and HFS+ extraction need a proof run.

## 2. Per-OS profile (OpenCore / SMBIOS / CPU / QEMU / GPU / agent)

Common deltas from the modern profile (`vm_manager_linux.cpp`):
legacy guests have no virtio-net driver (AppleVirtIO networking is
Big Sur+), no reims-vgpu driver and no virtio-sound driver. So:
`e1000-82545em` (in-box `AppleIntelE1000e`) up to Catalina,
`virtio-net-pci` from Big Sur, std `VGA,vgamem_mb=64` framebuffer
(the existing non-reims fallback), no audio device initially.
`ich9-ahci` SATA disks, `qemu-xhci`, `isa-applesmc`, OVMF and the
hostfwd SSH/agent ports carry over unchanged. OpenCore:
`SecureBootModel=Disabled`, `Vault=Optional`, `ScanPolicy=0`,
VirtualSMC + Lilu + WhateverGreen, install-time boot-args
`-v keepsyms=1 debug=0x100` (removed after install). SIP stays on;
nothing in the legacy design needs a kext beyond the above.

| OS | SMBIOS | QEMU CPU | FS | OpenCore extras | GPU | Agent |
|---|---|---|---|---|---|---|
| El Capitan 10.11 | **iMac15,1** (verified; MacPro5,1 was a design guess) | **Skylake-Client** (verified; Penryn guess superseded) | HFS+ only | HfsPlus/OpenHfsPlus driver mandatory; **EHCI** verified | std VGA, software rendering | legacy, frame verified |
| Sierra 10.12 | MacPro5,1 | Skylake-Client-noTSX-IBRS (current string; SSE4.1+) | HFS+ only | HfsPlus/OpenHfsPlus mandatory | std VGA | legacy |
| High Sierra 10.13 | iMac18,3 | Skylake-Client | APFS | OpenHfsPlus for the installer volume | std VGA | legacy |
| Mojave 10.14 | **iMac19,1** (verified; iMac18,3 guess superseded) | Skylake-Client (AVX2 required, model provides it) | APFS | OpenHfsPlus; **EHCI** (xHCI input dead) | std VGA, **no Metal** — software rendering, some apps refuse; `vmware-svga` + VMware Tools driver is an experiment, not default | legacy, frame verified |
| Catalina 10.15 | **iMac19,1** (verified) | Skylake-Client (AVX2) | APFS | **EHCI** (xHCI input dead) | std VGA | legacy, unverified (first ScreenCapture TCC generation) |
| Big Sur 11 | **iMac20,1** (verified) | Skylake-Client | APFS sealed | — | std VGA; no reims-vgpu driver | legacy, frame verified after TCC grant |
| Monterey 12 / Ventura 13 | **iMac20,1** (verified) | Skylake-Client (Ventura+ AVX2) | APFS sealed | — | std VGA; no reims-vgpu driver | legacy; Ventura descriptor/apps verified, frame=0 until TCC grant |
| Sonoma 14 / Sequoia 15 | **iMac20,1** (verified) | Skylake-Client | APFS sealed | — | std VGA; no reims-vgpu driver | modern (minOS 14), linkage unverified |

FakeCPUID (`Kernel > Emulate > Cpuid1Data/Mask`): not needed for the
CPU models above. It becomes required only if a host-passthrough CPU
newer than the guest supports is exposed — LSM does not do that.

RAM/disk defaults: reuse the catalog budget (60 GiB free for
10.11–10.14, 100 GiB above); 4 GiB RAM / 4 vCPU is enough for
10.11–10.14, keep the modern 5 GiB / 6 vCPU above that.

## 3. Guest agent flavors (implemented 2026-12-13, linkage verification in progress)

One source (`src/lsm-guest-agent/lsm_guest_agent.m`), one wire
protocol, two binaries — the agent does differ by OS generation, but
only at the capture/permission layer, so OS-per-binary builds are not
needed:

| Flavor | Binary | minOS | Guests | Capture | Permissions |
|---|---|---|---|---|---|
| modern | `lsm-guest-agent` | 14.0 | Sonoma 14 .. Golden Gate 27 | ScreenCaptureKit streams | Screen Recording + Accessibility + PostEvent TCC preflight |
| legacy | `lsm-guest-agent-legacy` (`-DLSM_LEGACY_AGENT=1`) | 10.11 | El Capitan 10.11 .. Ventura 13 | `CGWindowListCreateImage` polling (no ScreenCaptureKit/CoreMedia/CoreVideo link) | no ScreenCapture TCC before 10.15 (reported granted); on 10.15..13 the `CGPreflight*` calls are resolved with `dlsym` at runtime (a fixed "granted" hid Ventura's denied grant, frames=0); event posting keyed on Accessibility trust |

Compatibility deltas compiled into the legacy flavor: `NSTask`
launchPath/launch (pre-10.13), `NSWorkspace launchApplicationAtURL`
(pre-10.15), no `CGPreflight*` calls (10.15+). Everything else —
window enumeration (`CGWindowListCopyWindowInfo`), AX raise/move/
close, CGEvent input, pasteboard, app launch, LZ4 band encoding
(`libcompression`, 10.11+) — is shared code. Both binaries are
x86_64; CPU floor is the guest profile's Skylake-Client (AVX2 from
Mojave), so no per-OS CPU variants.

Selection: `install-in-guest-linux.sh` picks by `sw_vers` major
(<14 legacy, >=14 modern) for both prebuilt and source builds;
offline setup/repair pick by the target SystemVersion. Both binaries
ride the agent ISO, the fresh-install payload and the repair payload,
so agent/ISO/payload stay in sync. `scripts/lsm-agent-probe.py`
verifies linkage directly against the agent TCP protocol (stats,
descriptors, frames, launch, text input) for guests LSM cannot yet
drive end-to-end.

Not covered: Lion..Yosemite (10.7-10.10) would need a third flavor
(minOS 10.7, no libcompression) and are paused by user instruction.

### Rebuilding the prebuilt agents (sync rule)

Source and prebuilt binaries commit together: never commit an
`lsm_guest_agent.m` change without both rebuilt prebuilts, the
version bump (`LSM_AGENT_VERSION`, `Info.plist`,
`install-in-guest-linux.sh`, `version.hpp`) and the payload sync.
Build on a macOS guest (Tahoe) with Command Line Tools, or take
both binaries from the CI `guest-agent` job artifact
(`lsm-guest-agent-prebuilt`, built `clang -arch x86_64` on a
macOS runner) when no guest with CLT is available:

    cd src/lsm-guest-agent && make        # both flavors
    otool -l lsm-guest-agent | grep -A2 LC_BUILD_VERSION   # minos 14.0
    otool -l lsm-guest-agent-legacy | grep -A2 LC_BUILD_VERSION  # minos 10.11
    cp lsm-guest-agent lsm-guest-agent-legacy prebuilt/

Then on the Arch host, sync every consumer from the repo copies:
`packaging/linux/build-user.sh` (share/lsm/guest-agent),
`packaging/linux/agent-iso.sh build` (ISO + manifest; stale ISO
rebuilds on mount), and the fresh-install / repair payloads, which
copy from `share/lsm/guest-agent` or `src/lsm-guest-agent/prebuilt`
at job time (`fresh_install_linux.cpp`, `provisioner_linux.cpp`).
Verify with `scripts/lsm-agent-probe.py` against a legacy guest:
stats must report the new `agent_version`, and on 10.15..13 a denied
Screen Recording grant must read `screen_recording=denied`.

## 4. LSM registration of a legacy VM (code ready, run unverified)

A legacy VM folder (`runtime/reims-ctl/vms/<name>/` with `vm.toml`,
`disk.qcow2`, `opencore.qcow2`, `OVMF_CODE.fd`, `OVMF_VARS.fd`)
registers like any other VM; adding `os = "<catalog id>"` (e.g.
`os = "mojave"`) to `vm.toml` makes lsmd apply the verified legacy
hardware profile when building the QEMU command: e1000 NIC before
Big Sur, EHCI where xHCI input is dead, std VGA instead of
reims-vgpu, no audio. Without the `os` key the modern profile
(virtio-net/xHCI/reims) applies and a pre-Big Sur guest has no
network at all. Ports are the usual hostfwd pair (agent 4445, SSH
22; host side from `LSM_AGENT_PORT`/`LSM_SSH_PORT`), and the guest
bridge/rootless windows belong to the current VM
(`bridge_vm_name`), so rootless and apps-sync follow the normal
current-VM switch. Unverified: an actual registered legacy VM
driven rootless/apps-sync through lsmd, and the QEMU EHCI device
name (`ich9-usb-ehci1`) on the bundled QEMU build.

## 5. Promotion gates (planned -> experimental)

`legacy_promotion_blockers()` returns these; all must be shown on an
isolated VM (existing VMs untouched, capacity checked first) before
the catalog support level is raised in a deliberate commit:

1. Installer acquired from Apple only; package signature verified.
2. OpenCore profile boots the installer (picker + verbose log kept).
3. Install completes to a fresh disk; first boot reaches the desktop.
4. Network + SSH reachable through the hostfwd ports.
5. Guest integration verified (legacy agent, or current agent ≥12.3).
6. Reboot persistence and existing-VM isolation re-checked.

## Why no test install yet (2026-12-11)

The Arch host is mid fresh-GoldenGate install with ~132 GiB free;
downloading ~6 GiB installers and booting an isolated legacy VM is
feasible capacity-wise but would compete for CPU/IO and risk
confusing the in-flight install's state. The profile/code work above
is the safe subset. Next step when the host is idle: download the El
Capitan `.dmg` (Apple CDN), verify its signature in the Tahoe guest,
build the installer image by route 1, and run gates 2–6.


## macrecovery vendoring + first download verification (2026-12-11)

`macrecovery.py`/`boards.json` are vendored unmodified from
OpenCorePkg 1.0.8 DEBUG (`third_party/macrecovery/`, BSD-3-Clause,
zip SHA-256 in `README.lsm.md`) and installed to
`share/lsm/macrecovery/`.

Verified on Arch (user network): El Capitan board
`Mac-FFE5EF870D7BA81A` / MLB `00000000000GQRX00` download completed,
`RecoveryImage.dmg` 455.5 MB, chunklist verification passed.
The same request from a datacenter IP returned HTTP 403 from
`osrecovery.apple.com`; run macrecovery from the user's network.

Work order (user instruction 2026-12-11): (1) fresh Golden Gate LSM
integration, (2) test-VM/remnant/sda1 cleanup, (4) Golden Gate
additional-VM assembly verification, (3) legacy all-OS verification
(Lion..Sequoia + Tahoe download/Recovery boot/isolated install with
per-OS result table). Legacy stays `planned` until step (3).

## Verification progress (2026-12-12)

Recovery downloads: all 15 releases Lion..Tahoe downloaded on Arch via
the vendored macrecovery (board/MLB table above), every one rc=0 with
chunklist verification passed (442M Lion .. 917M Tahoe). Verification
order is newest first, skipping Tahoe (already working):
Sequoia -> Sonoma -> Ventura -> Monterey -> Big Sur -> Catalina ->
Mojave -> High Sierra -> Sierra -> El Capitan -> Yosemite ->
Mavericks -> Mountain Lion -> Lion. Work area is on the SSD
(`~/lsm-legacy-verify` on the Arch host), QEMU window shown on the
Arch desktop, screenshot evidence per OS.

Guest agent: the modern/legacy flavors of section 3 now exist
(modern minos 14.0, legacy minos 10.11, verified by otool on the
Tahoe build guest 2026-12-13). Per-OS linkage verification is in
progress newest-first; rows below record install results only.

| macOS | DL | Recovery boot | Install | Failure / notes |
|---|---|---|---|---|
| Sequoia 15.8.3 | OK 844M | OK (GUI) | **OK, desktop** | iMac20,1 identity-coherent profile, Skylake-Client, virtio-net, std VGA, isa-applesmc, Lilu/VirtualSMC/AICPM disabled, SecureBootModel=Disabled. "Syncing extracted data" pause ~16 min then reboot and install completed; Finder/Dock/Terminal verified 2026-12-12. SSH banner unverified. |
| Sonoma 14.8.9 | OK 753M | OK (GUI) | **OK, desktop + SSH + reboot SSH** | Same Sequoia profile. Sync pause ~13 min, self-recovered. Idle ~15 min sleep freeze observed; set sleep/display sleep off. |
| Ventura 13.7.8 | OK 674M | OK (GUI) | **OK, desktop + SSH + reboot SSH** | Same profile. Sync pause ~11 min. Idle sleep freeze observed. |
| Monterey 12.7.6 | OK 624M | OK (GUI) | **OK, desktop + SSH + reboot SSH** | Same profile. Sync pause ~9 min. |
| Big Sur 11.7.11 | OK 638M | OK (GUI) | **OK, desktop + SSH + cold-restart SSH** | iMac20,1, virtio-net. Siri voice download stalled Setup Assistant; reboot reached login. |
| Catalina 10.15.7 | OK 476M | OK (GUI, e1000) | **OK, desktop + SSH + cold-restart SSH** | iMac19,1; EHCI USB required (XHCI input dead). |
| Mojave 10.14.4 | OK 459M | OK (GUI, e1000) | **OK, desktop + SSH + cold-restart SSH** | iMac19,1, EHCI USB; Recovery installer version, 10.14.6 update not applied. |
| High Sierra 10.13 | OK 464M | OK (GUI, e1000) | FAIL so far | Recovery server unreachable (catalog timeout, Code 300). Full 10.13.6 components assembled + createinstallmedia media made, but startosinstall/GUI both fail OSInstallerSetup error 701 (payload dmg not located). |
| Sierra 10.12 | OK 460M | FAIL | not completed | iMac17,1/Skylake, MacBookPro9,2/IvyBridge, quirks/kext/vmware-svga variants all stop at gIOScreenLockState 3; no Recovery GUI. Official InstallOS.dmg acquired, install not started. |
| El Capitan 10.11.6 | OK 456M | OK (GUI) | **OK, desktop + Terminal** | Official InstallMacOSX.dmg, OSInstall.mpkg to JHFS+ target, exit 0; en0 DHCP + ping OK. SSH banner unverified. |
| Yosemite 10.10 | OK 484M | FAIL, stopped by user instruction | not run | LoadImage failed / picker reboot loop. DmgLoading Any/Disabled, OpenPartitionDxe, FixupAppleEfiImages, GPT HFS repack, Skylake/Haswell/Penryn all failed to reach Recovery GUI; boot.efi direct exec reboots. Verification paused 2026-12-12, do not restart until instructed. |
| Mavericks 10.9 | OK 471M | FAIL, stopped | not run | GPT-repacked APM Recovery (iMac14,2/Haswell/EHCI) reaches kernelcache + root device uuid then stops; slide=0 gives StartImage failed - Aborted. Paused by user instruction 2026-12-12. |
| Mountain Lion 10.8 | OK 437M | FAIL, not retried | not run | Penryn BdsDxe freeze / kernelcache read error 0x2. Paused with loop-class OSes. |
| Lion 10.7 | OK 442M | FAIL, not retried | not run | Same as Mountain Lion. Paused. |

Installs above were isolated verification VMs on the Arch SSD with the
QEMU window shown; verification targets were deleted after recording
(except paused/failing remnants).

### Guest-agent linkage (2026-12-13, agent 0.3.32; Monterey re-verified on 0.3.33)

Reinstalled isolated VMs, legacy flavor unless noted, probe =
`scripts/lsm-agent-probe.py` (stats/descriptor/frame/launch):

| macOS | Agent | Frame | Reboot | Remaining |
|---|---|---|---|---|
| Big Sur 11.7.11 | legacy | **OK** after Screen Recording TCC grant (frames=0 before) | OK, probe rc=0 again | LSM registration/rootless/apps-sync, input injection |
| Mojave 10.14.4 | legacy | **OK** (no ScreenCapture TCC on 10.14) | OK | LSM registration/rootless/apps-sync, Accessibility input (denied) |
| El Capitan 10.11.6 | legacy (minOS floor runs) | **OK** | OK | LSM registration/rootless/apps-sync, Accessibility input |
| Ventura 13.7.8 | legacy | **OK** after TCC grant (frames=0 denied before; stats wrongly said granted under 0.3.32) | OK | LSM registration/rootless/apps-sync |
| Catalina 10.15 | legacy | unverified (install interrupted by Arch outage) | unverified | agent linkage incl. first-generation TCC |
| Monterey 12.7.6 | legacy | **OK** after TCC grant; 0.3.33 dlsym preflight verified: grant row deleted -> `screen_recording=denied`, frames=0; re-grant -> granted, frame OK | OK | LSM registration/rootless/apps-sync |
| Sonoma 14 / Sequoia 15 | modern | unverified | unverified | agent linkage |

`legacy_promotion_blockers()` now lists only the remaining items
per release. All legacy releases stay `planned`: promotion also
needs the LSM automated install route and a registered-VM
rootless/apps-sync run, neither demonstrated yet.
