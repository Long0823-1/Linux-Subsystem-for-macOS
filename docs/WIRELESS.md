# Wi-Fi, Bluetooth, AirDrop and Handoff

Short answer: **QEMU cannot emulate a Wi-Fi or Bluetooth radio, so LSM
cannot invent one.** The guest's network is `virtio-net-pci` Ethernet
(user-mode NAT with host forwards for the guest agent and SSH). macOS
treats that as wired Ethernet: internet, App Store and iCloud work,
but there is no Wi-Fi menu, no Bluetooth, and therefore no AirDrop,
Handoff, Universal Clipboard, Continuity Camera or Apple Watch unlock.
Those features need real radios *and* drivers macOS accepts; Ethernet
alone never satisfies them, even on the same LAN as the iPhone.

## Why emulation is not an option

- **Bluetooth:** QEMU's bluetooth subsystem, including the
  `usb-bt-dongle` HCI device, was removed in QEMU 5.0 (2020) without
  replacement; it had been unmaintained and crashing for years. The
  QEMU LSM ships (11.1.90) has no `bt-*` device at all — verified with
  `-device help`. Upstream's own advice was: pass through a dedicated
  USB Bluetooth dongle.
- **Wi-Fi:** no 802.11 device exists in mainline QEMU (`virtio-net`,
  `e1000`, `vmxnet3`, `usb-net` are all Ethernet). Writing one that
  macOS would drive means emulating a specific Apple-supported chip
  (Broadcom BCM94360-family register/DMA/firmware interface) well
  enough for Apple's closed driver, including AWDL peer-to-peer
  operation. That is a research project, not a setting.
- **Bridging the host's Wi-Fi** (`-netdev bridge/tap/passt`) only
  changes which Ethernet segment the guest sits on. The guest still
  sees Ethernet, not Wi-Fi, so it does not unlock AirDrop/Handoff.
  (It would also need root-owned bridge configuration, and the
  agent/SSH host forwards only exist in user mode.)

## What LSM does support: USB passthrough

Manager → Settings → **USB devices** lists every non-hub host USB
device (storage, HID, audio, cameras, Apple devices, Bluetooth HCI
adapters at device or interface level, Wi-Fi adapters with an
`ieee80211` interface, …) and can connect a selected one to the
guest with QEMU `usb-host` (`device_add`/`device_del` on `xhci.0`).
The selection is remembered by vendor:product plus serial number
(or physical port path when the device has no meaningful serial)
in `runtime/config/usb-passthrough.txt`, and LSM re-attaches it
when macOS starts or the device is replugged; Disconnect returns
it to Linux and forgets the selection. `lsm usb list|attach|detach`
does the same from the CLI. Listing is read-only; nothing is taken
from the host until you press Connect, and while connected the
Linux host cannot use that device — do not pass through the
keyboard/mouse or network adapter you are using.

On a stock Arch install `/dev/bus/usb/...` is root-owned, so QEMU
cannot open the device. **Allow USB access…** in the Manager (or
`lsm usb grant-permission`) installs
`/etc/udev/rules.d/70-lsm-usb-passthrough.rules` granting the
logged-in seat user an ACL (`TAG+="uaccess"`) for exactly the
selected vendor:product pairs, after one password prompt. It is
never installed silently.

Whether macOS can then *use* the adapter depends entirely on its
chip:

| Adapter | macOS driver | AirDrop/Handoff |
|---|---|---|
| Broadcom USB Bluetooth (BCM20702 etc.) | Native-ish; non-Apple dongles may need `BrcmPatchRAM3`+`BrcmFirmwareData`+`BlueToolFixup` (Lilu) | No — still needs AWDL Wi-Fi |
| CSR8510 USB Bluetooth | Native, no kext | No — same |
| Intel Bluetooth (AX200/210 combo) | `IntelBluetoothFirmware`+`IntelBTPatcher`+`BlueToolFixup` | Only with matching Intel Wi-Fi (below) |
| Realtek RTL8761BU USB Bluetooth | Community `RTLBluetoothFirmware`+`BlueToolFixup` (Tahoe-tested by its author, TP-Link UB500 `2357:0604`; other IDs need an Info.plist edit) | No — same |
| Other Realtek/MediaTek USB Bluetooth | None known | No |
| USB Wi-Fi (Realtek/MediaTek/…) | macOS ships **no** USB Wi-Fi driver; old Realtek vendor kexts cover only old chips, present as Ethernet with a vendor app, need root patching on Tahoe, and never do AWDL | No |
| PCIe Broadcom BCM94360/943602 (Fenvi T919 etc.) via VFIO | Removed from macOS in Sonoma; Tahoe needs OCLP(-CustoMac) Modern Wireless root patches (or companion kext + VT-d) | **Yes** — the reference route |
| PCIe Intel AX210/211/BE200 via VFIO | Community `AirportItlwm` Tahoe forks + Intel Bluetooth kexts above | Experimental AWDL AirDrop in current forks (slow, boot-args, version-sensitive) |
| PCIe Realtek RTL8852BE/CE, RTL8922 via VFIO | Community `AirPort_RTW89` (+ `BroadTek` for the Bluetooth side); USB versions explicitly unsupported | Reported working on some cards, preview quality |

PCIe passthrough additionally needs IOMMU/VT-d enabled on the host
(`intel_iommu=on`, non-empty `/sys/kernel/iommu_groups`), the card in
its own IOMMU group, and `vfio-pci` binding — the host loses the card
permanently while bound. LSM does not currently expose VFIO settings;
this is a manual QEMU/OpenCore project, not a toggle.

## AirDrop/Handoff requirements, all of them

1. Bluetooth the guest can drive (discovery/signalling).
2. Wi-Fi the guest can drive **with AWDL** (`awdl0` peer-to-peer on
   channels 6/44/149). A Wi-Fi driver without AWDL gives internet,
   not AirDrop.
3. Same Apple Account signed in on the guest and the iPhone/iPad
   (Handoff/Universal Clipboard; AirDrop to others also works with
   "Everyone for 10 Minutes").
4. Handoff enabled on both, devices near each other, guest awake.
5. Continuity services running in the guest. Note LSM's runtime trim
   profile (`src/lsm-guest/agent/lsm-trim.sh`) disables `sharingd`,
   `rapportd`, `wifip2pd` and `WiFiAgent` for performance; a guest
   with real radios must re-enable those before Continuity can work.
6. A plausible SMBIOS identity (LSM already generates one) — necessary
   for iCloud services, but not sufficient without 1–2.

iPhone Mirroring additionally needs Apple's Secure Enclave and is not
available on any Hackintosh/VM.

## Alternatives that work today, without radios

- **Shared folder / WebDAV** (`~/Linux` in the guest) for moving files
  between Linux and macOS.
- **LocalSend** (or similar) between the iPhone and the guest over the
  LAN: the guest's Ethernet reaches the LAN through NAT for outbound
  connections; discovery may need the iPhone to connect by address.
- **Host-side AirDrop (Linux):** the `owly`/OWL AWDL implementations
  run on the Linux host itself and have been tested on exactly the
  Realtek RTL8852BU USB adapter (`35bc:0108`) in exclusive mode. That
  gives the *host* AirDrop, not the guest, and exclusive mode takes
  the host's Wi-Fi away while active — LSM does not install or run it.

## Reference host (Arch, measured 2026-12-09)

- Wi-Fi: Realtek RTL8852BU **USB** (`35bc:0108`, `rtw89_8852bu`) —
  no macOS driver exists for it; passing it through would show an
  unknown USB device in macOS and disconnect the host's Wi-Fi.
- Bluetooth: Realtek RTL8761-family **USB** (`2c0a:8761`, HCI class
  `e0/01/01`) — listed by LSM now; macOS would need
  `RTLBluetoothFirmware` (ID not in its default match list) +
  `BlueToolFixup`, and even then no AirDrop without AWDL Wi-Fi.
- Ethernet: Intel I219-LM (host). No PCIe Wi-Fi card; IOMMU groups
  are empty (VT-d not enabled), so VFIO is not currently possible.

Conclusion for this machine: AirDrop/Handoff inside the guest are not
achievable with the installed hardware. The realistic upgrade path is
a PCIe card from the table above (Broadcom for reliability, Intel
AX210 for the community-driver route) + VT-d + VFIO + the matching
kexts/root patches, accepting that the host loses that card.
