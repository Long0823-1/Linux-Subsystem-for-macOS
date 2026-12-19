#include "lsm/vm_install.hpp"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>

namespace fs = std::filesystem;
namespace lsm::runtime {
namespace {
std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return s;
}
bool valid_name(const std::string& name) {
    if (name.empty() || name.size() > 63) return false;
    if (name.front() == '-' || name.front() == '.') return false;
    if (name.find("..") != std::string::npos) return false;
    return name.find_first_not_of(
               "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") ==
           std::string::npos;
}
std::string shell_quote(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    return out + "'";
}
void replace_all(std::string& text, const std::string& from, const std::string& to) {
    size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
}

// Compatibility facts behind the catalog (checked 2026-12-11):
// - Apple official routes: App Store links cover High Sierra..Sequoia;
//   Sierra/El Capitan/Yosemite are direct .dmg downloads from Apple
//   Support (support.apple.com/en-us/102662). Tahoe/Golden Gate come
//   via Software Update / Terminal / Recovery.
// - SMBIOS: verified profiles (isolated VMs 2026-12-12/13):
//   iMac20,1 Big Sur..Sequoia, iMac19,1 Catalina/Mojave, iMac15,1
//   El Capitan. Earlier MacPro7,1/iMac18,3/MacPro5,1 table values
//   were design guesses and are superseded for those releases.
// - CPU: QEMU Skylake-Client-class works 10.11..26 in OSX-KVM-style
//   setups; Mojave+ needs AVX2, Sierra+ SSE4.1.
// - GPU: reims-vgpu guest kexts/Metal plugin target modern macOS
//   (Tahoe verified; Golden Gate compute verification remains pending). Legacy releases have no
//   reims-vgpu driver: software rendering / basic framebuffer only.
// - Guest agent: two flavors, same protocol. Modern (minOS 14) uses
//   ScreenCaptureKit streams; legacy (minOS 10.11, one binary for
//   10.11..13.x) captures via CGWindowListCreateImage polling. The
//   installer picks by guest OS major version.
const std::vector<VmOsInfo> kCatalog = {
    {VmOsKind::Lion, "lion", "OS X Lion", "10.7",
     VmOsSupport::Planned, "MacPro5,1", "Penryn-class",
     "No reims-vgpu driver; basic framebuffer / software rendering",
     "No guest agent yet (legacy flavor starts at 10.11)",
     "OpenCorePkg macrecovery.py recovery image (online installer)",
     "Recovery download route exists; OpenCore profile, provisioning "
     "and legacy guest agent unverified in LSM."},
    {VmOsKind::MountainLion, "mountainlion", "OS X Mountain Lion", "10.8",
     VmOsSupport::Planned, "MacPro5,1", "Penryn-class",
     "No reims-vgpu driver; basic framebuffer / software rendering",
     "No guest agent yet (legacy flavor starts at 10.11)",
     "OpenCorePkg macrecovery.py recovery image (online installer)",
     "Same gaps as Lion."},
    {VmOsKind::Mavericks, "mavericks", "OS X Mavericks", "10.9",
     VmOsSupport::Planned, "MacPro5,1", "Penryn-class",
     "No reims-vgpu driver; basic framebuffer / software rendering",
     "No guest agent yet (legacy flavor starts at 10.11)",
     "OpenCorePkg macrecovery.py recovery image (online installer)",
     "Same gaps as Lion."},
    {VmOsKind::Yosemite, "yosemite", "OS X Yosemite", "10.10",
     VmOsSupport::Planned, "MacPro5,1", "Penryn/Skylake-class",
     "No reims-vgpu driver; basic framebuffer / software rendering",
     "No guest agent yet (legacy flavor starts at 10.11)",
     "OpenCorePkg macrecovery.py recovery image (online installer)",
     "Same gaps as Lion."},
    {VmOsKind::ElCapitan, "elcapitan", "OS X El Capitan", "10.11",
     VmOsSupport::Planned, "iMac15,1", "Skylake-Client",
     "No reims-vgpu driver; std VGA / software rendering (verified)",
     "Legacy guest agent verified 2026-12-13: stats/descriptor/frame/"
     "launch + reboot persistence on 10.11.6",
     "Apple Support InstallMacOSX.dmg (verified); macrecovery.py also available",
     "Install + agent frame verified on an isolated VM (iMac15,1/"
     "Skylake/EHCI/e1000). Still planned: no LSM install route yet, "
     "rootless/apps-sync via lsmd and Accessibility input unverified."},
    {VmOsKind::Sierra, "sierra", "macOS Sierra", "10.12",
     VmOsSupport::Planned, "MacPro5,1", "Skylake-Client (SSE4.1 required)",
     "No reims-vgpu driver; basic framebuffer / software rendering",
     "Legacy guest agent (minOS 10.11, CG capture); linkage unverified",
     "macrecovery.py recovery image; Apple Support InstallOS.dmg also available",
     "Recovery GUI not reached 2026-12-12 (gIOScreenLockState 3); "
     "official InstallOS.dmg acquired, install not completed."},
    {VmOsKind::HighSierra, "highsierra", "macOS High Sierra", "10.13",
     VmOsSupport::Planned, "iMac18,3", "Skylake-Client",
     "No reims-vgpu driver; basic framebuffer / software rendering",
     "Legacy guest agent (minOS 10.11, CG capture); linkage unverified",
     "macrecovery.py recovery image (online installer)",
     "Recovery GUI reached 2026-12-12 but install incomplete "
     "(recovery catalog timeout; createinstallmedia payload error 701)."},
    {VmOsKind::Mojave, "mojave", "macOS Mojave", "10.14",
     VmOsSupport::Planned, "iMac19,1", "Skylake-Client (AVX2 required)",
     "No reims-vgpu driver; std VGA / software rendering, no Metal (verified)",
     "Legacy guest agent verified 2026-12-13: stats/descriptor/frame/"
     "launch + reboot persistence on 10.14.4",
     "macrecovery.py recovery image (online installer, verified)",
     "Install + agent frame verified on an isolated VM (iMac19,1/"
     "EHCI/e1000); 32-bit apps work here. Still planned: no LSM "
     "install route yet, rootless/apps-sync via lsmd and "
     "Accessibility input unverified."},
    {VmOsKind::Catalina, "catalina", "macOS Catalina", "10.15",
     VmOsSupport::Planned, "iMac19,1", "Skylake-Client (AVX2 required)",
     "No reims-vgpu driver; std VGA / software rendering (verified)",
     "Legacy guest agent unverified on 10.15 (first ScreenCapture TCC "
     "generation; grant path untested)",
     "macrecovery.py recovery image (online installer, verified)",
     "Install to desktop + SSH + cold-restart SSH verified "
     "2026-12-12 (iMac19,1/EHCI/e1000). Agent linkage and LSM "
     "registration still unverified."},
    {VmOsKind::BigSur, "bigsur", "macOS Big Sur", "11",
     VmOsSupport::Planned, "iMac20,1", "Skylake-Client",
     "No reims-vgpu driver; std VGA / software rendering (verified)",
     "Legacy guest agent verified 2026-12-13: frame after Screen "
     "Recording TCC grant, reboot persistence on 11.7.11",
     "macrecovery.py recovery image (online installer, verified)",
     "Install + agent frame verified on an isolated VM (iMac20,1/"
     "virtio-net). Still planned: no LSM install route yet, "
     "rootless/apps-sync via lsmd and input injection unverified."},
    {VmOsKind::Monterey, "monterey", "macOS Monterey", "12",
     VmOsSupport::Planned, "iMac20,1", "Skylake-Client",
     "No reims-vgpu driver; std VGA / software rendering (verified)",
     "Legacy guest agent unverified on 12 (install verified, agent "
     "linkage pending)",
     "macrecovery.py recovery image (online installer, verified)",
     "Install to desktop + SSH + reboot SSH verified 2026-12-12 "
     "(iMac20,1/virtio-net). Agent linkage and LSM registration "
     "still unverified."},
    {VmOsKind::Ventura, "ventura", "macOS Ventura", "13",
     VmOsSupport::Planned, "iMac20,1", "Skylake-Client (AVX2 required)",
     "No reims-vgpu driver; std VGA / software rendering (verified)",
     "Legacy guest agent partial 2026-12-13: stats/descriptor/apps "
     "verified, frame=0 until Screen Recording TCC is granted",
     "macrecovery.py recovery image (online installer, verified)",
     "Install + SSH verified 2026-12-12 (iMac20,1/virtio-net). "
     "Frame after TCC grant, reboot persistence and LSM "
     "registration still unverified."},
    {VmOsKind::Sonoma, "sonoma", "macOS Sonoma", "14",
     VmOsSupport::Planned, "iMac20,1", "Skylake-Client",
     "No reims-vgpu driver; std VGA / software rendering (verified)",
     "Modern guest agent (minOS 14, ScreenCaptureKit); linkage unverified",
     "macrecovery.py recovery image (online installer, verified)",
     "Install to desktop + SSH + reboot SSH verified 2026-12-12 "
     "(iMac20,1/virtio-net). Agent linkage and LSM registration "
     "still unverified."},
    {VmOsKind::Sequoia, "sequoia", "macOS Sequoia", "15",
     VmOsSupport::Planned, "iMac20,1", "Skylake-Client",
     "No reims-vgpu driver; std VGA / software rendering (verified)",
     "Modern guest agent (minOS 14, ScreenCaptureKit); linkage unverified",
     "macrecovery.py recovery image (online installer, verified)",
     "Install to desktop verified 2026-12-12 (iMac20,1/virtio-net); "
     "SSH banner, agent linkage and LSM registration unverified."},
    {VmOsKind::Tahoe, "tahoe", "macOS Tahoe", "26",
     VmOsSupport::Supported, "iMac20,1", "Skylake-Client",
     "reims-vgpu verified (Metal 3)",
     "Guest agent verified (rootless, permissions, apps-sync)",
     "LSM fresh install (Apple offline installer download)",
     ""},
    {VmOsKind::GoldenGate, "goldengate", "macOS Golden Gate", "27",
     VmOsSupport::Experimental, "iMac20,1", "Skylake-Client (ARM apps translated)",
     "reims-vgpu device presentation verified; Metal compute unverified",
     "Guest agent verified on the assembled system",
     "LSM Golden Gate self-installer (separate ARM-Support repo)",
     "Experimental: assembly runs through the configured "
     "goldengate-install command; AirDrop/Handoff do not work."},
};
// Legacy profiles (designed 2026-12-11, docs/LEGACY_MACOS.md).
// Installer URLs are the exact links on Apple Support 102662
// ("How to download and install macOS", published 2026-09-14);
// both .dmg links answered HTTP 200 on 2026-12-11. App Store
// releases (10.13..15) intentionally have no URL here: Apple gates
// them on a compatible Mac, and LSM does not use mirrors or the
// undocumented sucatalog/osrecovery endpoints.
// QEMU deltas vs the modern profile (vm_manager_linux.cpp): legacy
// guests have no virtio-net driver (AppleVirtIO is Big Sur+), no
// reims-vgpu driver and no virtio-sound driver, so they get
// e1000-82545em (in-box AppleIntelE1000e), the existing std-VGA
// framebuffer fallback and no audio device. SATA (ich9-ahci) and
// qemu-xhci carry over unchanged.
const char* kSkylakeCpu =
    "Skylake-Client-noTSX-IBRS,kvm=on,vendor=GenuineIntel,+invtsc,"
    "vmware-cpuid-freq=on,+ssse3,+sse4.2,+popcnt,+avx,+aes,+xsave,"
    "+xsaveopt,check";
const char* kLegacyAgent =
    "legacy guest agent (minOS 10.11 binary, same protocol): "
    "CGWindowListCreateImage polling capture, AX input, "
    "apps-sync via SSH/NSWorkspace";
const std::vector<LegacyProfile> kLegacyProfiles = {
    {VmOsKind::Lion, LegacyInstallerRoute::MacRecovery, "", "",
     "Penryn,kvm=on,vendor=GenuineIntel,+invtsc,vmware-cpuid-freq=on,"
     "+ssse3,+sse4.2,+popcnt,+aes,+xsave,check",
     "none with Penryn", "e1000-82545em", "VGA,vgamem_mb=64",
     "ich9-usb-ehci (10.7 has no xHCI driver)", "HFS+ only",
     "HfsPlus/OpenHfsPlus + OpenRuntime; SecureBootModel Disabled; "
     "Vault Optional; ScanPolicy 0; VirtualSMC+Lilu+WhateverGreen",
     "-v keepsyms=1 debug=0x100 (install only)", kLegacyAgent},
    {VmOsKind::MountainLion, LegacyInstallerRoute::MacRecovery, "", "",
     "Penryn,kvm=on,vendor=GenuineIntel,+invtsc,vmware-cpuid-freq=on,"
     "+ssse3,+sse4.2,+popcnt,+aes,+xsave,check",
     "none with Penryn", "e1000-82545em", "VGA,vgamem_mb=64",
     "ich9-usb-ehci (10.8 xHCI support is partial)", "HFS+ only",
     "HfsPlus/OpenHfsPlus + OpenRuntime; SecureBootModel Disabled; "
     "Vault Optional; ScanPolicy 0; VirtualSMC+Lilu+WhateverGreen",
     "-v keepsyms=1 debug=0x100 (install only)", kLegacyAgent},
    {VmOsKind::Mavericks, LegacyInstallerRoute::MacRecovery, "", "",
     "Penryn,kvm=on,vendor=GenuineIntel,+invtsc,vmware-cpuid-freq=on,"
     "+ssse3,+sse4.2,+popcnt,+aes,+xsave,check",
     "none with Penryn", "e1000-82545em", "VGA,vgamem_mb=64",
     "qemu-xhci", "HFS+ only",
     "HfsPlus/OpenHfsPlus + OpenRuntime; SecureBootModel Disabled; "
     "Vault Optional; ScanPolicy 0; VirtualSMC+Lilu+WhateverGreen",
     "-v keepsyms=1 debug=0x100 (install only)", kLegacyAgent},
    {VmOsKind::Yosemite, LegacyInstallerRoute::MacRecovery, "", "",
     "Penryn,kvm=on,vendor=GenuineIntel,+invtsc,vmware-cpuid-freq=on,"
     "+ssse3,+sse4.2,+popcnt,+aes,+xsave,check",
     "none with Penryn", "e1000-82545em", "VGA,vgamem_mb=64",
     "qemu-xhci", "HFS+ only",
     "HfsPlus/OpenHfsPlus + OpenRuntime; SecureBootModel Disabled; "
     "Vault Optional; ScanPolicy 0; VirtualSMC+Lilu+WhateverGreen",
     "-v keepsyms=1 debug=0x100 (install only)", kLegacyAgent},
    {VmOsKind::ElCapitan, LegacyInstallerRoute::DirectDmg,
     "http://updates-http.cdn-apple.com/2019/cert/"
     "061-41424-20191024-218af9ec-cf50-4516-9011-228c78eda3d2/"
     "InstallMacOSX.dmg",
     "InstallMacOSX.dmg",
     // Verified 2026-12-13: iMac15,1 + Skylake-Client + EHCI +
     // e1000 installs, boots and runs the legacy agent. The earlier
     // MacPro5,1/Penryn design guess is superseded.
     kSkylakeCpu,
     "none (verified with Skylake-Client)",
     "e1000-82545em", "VGA,vgamem_mb=64",
     "ich9-usb-ehci (verified; xHCI input untested on 10.11)",
     "HFS+ only (no APFS before 10.13)",
     "HfsPlus/OpenHfsPlus + OpenRuntime drivers; SecureBootModel "
     "Disabled; Vault Optional; ScanPolicy 0; VirtualSMC+Lilu+"
     "WhateverGreen; no reims-vgpu kext",
     "-v keepsyms=1 debug=0x100 (install only)",
     kLegacyAgent},
    {VmOsKind::Sierra, LegacyInstallerRoute::DirectDmg,
     "http://updates-http.cdn-apple.com/2019/cert/"
     "061-39476-20191023-48f365f4-0015-4c41-9f44-39d3d2aca067/"
     "InstallOS.dmg",
     "InstallOS.dmg", kSkylakeCpu,
     "none (10.12 supports Skylake natively)",
     "e1000-82545em", "VGA,vgamem_mb=64", "qemu-xhci",
     "HFS+ only (no APFS before 10.13)",
     "HfsPlus/OpenHfsPlus + OpenRuntime; SecureBootModel Disabled; "
     "Vault Optional; ScanPolicy 0; VirtualSMC+Lilu+WhateverGreen",
     "-v keepsyms=1 debug=0x100 (install only)",
     kLegacyAgent},
    {VmOsKind::HighSierra, LegacyInstallerRoute::AppStore, "", "",
     kSkylakeCpu, "none (iMac18,3 is Kaby Lake; Skylake is close)",
     "e1000-82545em", "VGA,vgamem_mb=64", "qemu-xhci",
     "APFS (HFS+ still installable)",
     "OpenHfsPlus + OpenRuntime; SecureBootModel Disabled; Vault "
     "Optional; VirtualSMC+Lilu+WhateverGreen",
     "-v keepsyms=1 debug=0x100 (install only)",
     kLegacyAgent},
    {VmOsKind::Mojave, LegacyInstallerRoute::AppStore, "", "",
     kSkylakeCpu, "none (AVX2 comes from the Skylake model)",
     "e1000-82545em", "VGA,vgamem_mb=64 (no Metal: software "
     "rendering; vmware-svga is an experiment, not the default)",
     "ich9-usb-ehci (verified; xHCI input dead on 10.14)",
     "APFS",
     "OpenHfsPlus + OpenRuntime; SecureBootModel Disabled; Vault "
     "Optional; VirtualSMC+Lilu+WhateverGreen; iMac19,1 verified "
     "2026-12-13 (avoids -no_compat_check)",
     "-v keepsyms=1 debug=0x100 (install only)",
     kLegacyAgent},
    {VmOsKind::Catalina, LegacyInstallerRoute::AppStore, "", "",
     kSkylakeCpu, "none",
     "e1000-82545em", "VGA,vgamem_mb=64",
     "ich9-usb-ehci (verified; xHCI input dead on 10.15)", "APFS",
     "OpenRuntime; SecureBootModel Disabled; Vault Optional; "
     "VirtualSMC+Lilu+WhateverGreen; iMac19,1 verified 2026-12-12",
     "-v keepsyms=1 debug=0x100 (install only)",
     kLegacyAgent},
    {VmOsKind::BigSur, LegacyInstallerRoute::AppStore, "", "",
     kSkylakeCpu, "none",
     "virtio-net-pci", "VGA,vgamem_mb=64 (reims-vgpu unverified)",
     "qemu-xhci", "APFS (sealed system volume)",
     "OpenRuntime; SecureBootModel Disabled until reims-vgpu is "
     "verified; VirtualSMC+Lilu+WhateverGreen",
     "-v keepsyms=1 debug=0x100 (install only)",
     kLegacyAgent},
    {VmOsKind::Monterey, LegacyInstallerRoute::AppStore, "", "",
     kSkylakeCpu, "none",
     "virtio-net-pci", "VGA,vgamem_mb=64 (reims-vgpu unverified)",
     "qemu-xhci", "APFS (sealed system volume)",
     "OpenRuntime; SecureBootModel Disabled until verified; "
     "VirtualSMC+Lilu+WhateverGreen",
     "-v keepsyms=1 debug=0x100 (install only)",
     kLegacyAgent},
    {VmOsKind::Ventura, LegacyInstallerRoute::AppStore, "", "",
     kSkylakeCpu, "none (AVX2 required, Skylake provides it)",
     "virtio-net-pci", "VGA,vgamem_mb=64 (reims-vgpu unverified)",
     "qemu-xhci", "APFS (sealed system volume)",
     "OpenRuntime; SecureBootModel Disabled until verified; "
     "VirtualSMC+Lilu+WhateverGreen",
     "-v keepsyms=1 debug=0x100 (install only)",
     kLegacyAgent},
    {VmOsKind::Sonoma, LegacyInstallerRoute::AppStore, "", "",
     kSkylakeCpu, "none",
     "virtio-net-pci", "VGA,vgamem_mb=64 (reims-vgpu unverified)",
     "qemu-xhci", "APFS (sealed system volume)",
     "OpenRuntime; SecureBootModel Disabled until verified; "
     "VirtualSMC+Lilu+WhateverGreen",
     "-v keepsyms=1 debug=0x100 (install only)",
     kLegacyAgent},
    {VmOsKind::Sequoia, LegacyInstallerRoute::AppStore, "", "",
     kSkylakeCpu, "none",
     "virtio-net-pci", "VGA,vgamem_mb=64 (reims-vgpu unverified)",
     "qemu-xhci", "APFS (sealed system volume)",
     "OpenRuntime; SecureBootModel Disabled until verified; "
     "VirtualSMC+Lilu+WhateverGreen",
     "-v keepsyms=1 debug=0x100 (install only)",
     kLegacyAgent},
};
}  // namespace

const std::vector<VmOsInfo>& vm_os_catalog() { return kCatalog; }
const VmOsInfo& vm_os_info(VmOsKind kind) {
    for (const auto& info : kCatalog)
        if (info.kind == kind) return info;
    return kCatalog.back();
}
bool parse_vm_os_kind(const std::string& text, VmOsKind& kind) {
    std::string t;
    for (char c : lower(text))
        if (c != '-' && c != '_' && c != ' ') t += c;
    for (const auto& info : kCatalog)
        if (t == info.id) { kind = info.kind; return true; }
    return false;
}
const char* vm_os_kind_id(VmOsKind kind) { return vm_os_info(kind).id; }
const char* vm_os_kind_label(VmOsKind kind) { return vm_os_info(kind).label; }
const char* vm_os_support_id(VmOsSupport support) {
    switch (support) {
        case VmOsSupport::Supported: return "supported";
        case VmOsSupport::Experimental: return "experimental";
        case VmOsSupport::Planned: return "planned";
    }
    return "planned";
}
std::string vm_os_default_name(VmOsKind kind) {
    switch (kind) {
        case VmOsKind::Lion: return "Lion";
        case VmOsKind::MountainLion: return "MountainLion";
        case VmOsKind::Mavericks: return "Mavericks";
        case VmOsKind::Yosemite: return "Yosemite";
        case VmOsKind::ElCapitan: return "ElCapitan";
        case VmOsKind::Sierra: return "Sierra";
        case VmOsKind::HighSierra: return "HighSierra";
        case VmOsKind::Mojave: return "Mojave";
        case VmOsKind::Catalina: return "Catalina";
        case VmOsKind::BigSur: return "BigSur";
        case VmOsKind::Monterey: return "Monterey";
        case VmOsKind::Ventura: return "Ventura";
        case VmOsKind::Sonoma: return "Sonoma";
        case VmOsKind::Sequoia: return "Sequoia";
        case VmOsKind::Tahoe: return "Tahoe";
        case VmOsKind::GoldenGate: return "GoldenGate";
    }
    return "macOS";
}
std::string unique_vm_name(const std::string& base,
                           const std::vector<std::string>& existing) {
    auto taken = [&](const std::string& n) {
        return std::find(existing.begin(), existing.end(), n) != existing.end();
    };
    if (!taken(base)) return base;
    for (int i = 2; i < 10000; ++i) {
        std::string candidate = base + "-" + std::to_string(i);
        if (!taken(candidate)) return candidate;
    }
    return base + "-10000";
}
uint64_t vm_install_required_bytes(VmOsKind kind) {
    const uint64_t gib = 1024ull * 1024 * 1024;
    switch (kind) {
        // Golden Gate assembly peak measured on Arch 2026-12-11 was
        // kit 73G + installer image 73G + target 42G before cleanup.
        case VmOsKind::GoldenGate: return 160 * gib;
        case VmOsKind::Tahoe: return 140 * gib;  // matches Provisioner::plan
        // Legacy installers are far smaller; budget disk + installer.
        case VmOsKind::Lion:
        case VmOsKind::MountainLion:
        case VmOsKind::Mavericks:
        case VmOsKind::Yosemite:
        case VmOsKind::ElCapitan:
        case VmOsKind::Sierra:
        case VmOsKind::HighSierra:
        case VmOsKind::Mojave: return 60 * gib;
        default: return 100 * gib;
    }
}
namespace {
const uint64_t kGiB = 1024ull * 1024 * 1024;
bool goldengate_installer_present(const std::string& root) {
    std::error_code ec;
    if (const char* env = std::getenv("LSM_GG_INSTALLER_IMG");
        env && *env && fs::is_regular_file(env, ec))
        return true;
    for (const char* name : {"installer.img", "installer-fresh.img"})
        if (fs::is_regular_file(fs::path(root) / "goldengate" / name, ec))
            return true;
    return false;
}
bool goldengate_secondary_available() {
    std::error_code ec;
    auto space = fs::space("/mnt/ntfs-sda1", ec);
    return !ec && space.available > 200 * kGiB;
}
}  // namespace
std::string goldengate_disk_path(const std::string& root,
                                 const std::string& vm_name,
                                 uint64_t root_free_bytes) {
    if (const char* env = std::getenv("LSM_GG_VM_DIR"); env && *env)
        return (fs::path(env) / vm_name / "disk.qcow2").string();
    if (root_free_bytes < 60 * kGiB && goldengate_secondary_available())
        return (fs::path("/mnt/ntfs-sda1/lsm-vms") / vm_name /
                "disk.qcow2").string();
    return (fs::path(root) / "runtime" / "reims-ctl" / "vms" / vm_name /
            "disk.qcow2").string();
}
uint64_t goldengate_required_bytes(const std::string& root,
                                   uint64_t root_free_bytes) {
    if (!goldengate_installer_present(root))
        return vm_install_required_bytes(VmOsKind::GoldenGate);
    // VM folder on the secondary mount: almost nothing lands on root.
    if (root_free_bytes < 60 * kGiB && goldengate_secondary_available())
        return 2 * kGiB;
    // Work-disk placement must match goldengate-install.sh: explicit
    // LSM_GG_WORK_DIR always wins; otherwise the script offloads to
    // /mnt/ntfs-sda1 when the VM folder filesystem has <175 GiB free
    // (SSD-first: peak work+target is ~160 GiB)
    // and that mount has >200 GiB free.
    bool offload = false;
    if (const char* env = std::getenv("LSM_GG_WORK_DIR"); env && *env)
        offload = true;
    else if (root_free_bytes < 175 * kGiB)
        offload = goldengate_secondary_available();
    if (!offload) return vm_install_required_bytes(VmOsKind::GoldenGate);
    // Only the assembled target (~45 GiB) + opencore lands on root.
    return 60 * kGiB;
}
VmInstallCheck check_vm_install(VmOsKind kind, const std::string& requested_name,
                                const std::vector<std::string>& existing,
                                uint64_t free_bytes,
                                uint64_t required_override) {
    VmInstallCheck check;
    check.required_bytes = required_override
                               ? required_override
                               : vm_install_required_bytes(kind);
    const VmOsInfo& info = vm_os_info(kind);
    if (info.support == VmOsSupport::Planned) {
        check.error = std::string(info.label) + " (" + info.version +
                      ") cannot be installed by LSM yet. " + info.note +
                      " Official route: " + info.route + ".";
        return check;
    }
    std::string name = requested_name;
    if (name.empty()) {
        name = unique_vm_name(vm_os_default_name(kind), existing);
    } else {
        if (!valid_name(name)) {
            check.error = "VM name may use letters, digits, '.', '-' and '_' (max 63).";
            return check;
        }
        if (std::find(existing.begin(), existing.end(), name) != existing.end()) {
            check.error = "VM '" + name + "' already exists and was not modified; "
                          "choose another VM name.";
            return check;
        }
    }
    if (free_bytes < check.required_bytes) {
        auto gib = [](uint64_t b) {
            char buf[32];
            std::snprintf(buf, sizeof buf, "%.1f",
                          b / (1024.0 * 1024.0 * 1024.0));
            return std::string(buf);
        };
        check.error = std::string("Not enough free space to install ") + info.label +
                      ": needs about " + gib(check.required_bytes) +
                      " GiB free, only " + gib(free_bytes) +
                      " GiB available. Existing VMs were not modified.";
        return check;
    }
    check.ok = true;
    check.vm_name = name;
    return check;
}
const LegacyProfile* vm_legacy_profile(VmOsKind kind) {
    for (const auto& profile : kLegacyProfiles)
        if (profile.kind == kind) return &profile;
    return nullptr;
}
bool apple_official_installer_url(const std::string& url) {
    // Exact Apple hosts only; a lookalike subdomain must not pass.
    static const char* kHosts[] = {
        "updates-http.cdn-apple.com", "updates.cdn-apple.com",
        "support.apple.com", "apps.apple.com",
    };
    std::string rest = url;
    for (const char* scheme : {"https://", "http://"})
        if (rest.rfind(scheme, 0) == 0) { rest = rest.substr(std::string(scheme).size()); break; }
    if (rest == url) return false;  // no http(s) scheme
    std::string host = rest.substr(0, rest.find_first_of("/:?#"));
    for (const char* allowed : kHosts)
        if (host == allowed) return true;
    return false;
}
LegacyInstallerPlan legacy_installer_plan(VmOsKind kind,
                                          const std::string& dest_dir) {
    LegacyInstallerPlan plan;
    const LegacyProfile* profile = vm_legacy_profile(kind);
    if (!profile) {
        plan.error = std::string(vm_os_info(kind).label) +
                     " is not a legacy/planned release.";
        return plan;
    }
    if (profile->installer_route != LegacyInstallerRoute::DirectDmg) {
        plan.error = std::string(vm_os_info(kind).label) +
                     " is only offered by Apple through the Mac App "
                     "Store to a compatible Mac (Apple Support 102662); "
                     "LSM has no direct-download plan for it and does "
                     "not use mirrors.";
        return plan;
    }
    if (!apple_official_installer_url(profile->installer_url)) {
        plan.error = "Refusing non-Apple installer URL for " +
                     std::string(vm_os_info(kind).label) + ".";
        return plan;
    }
    plan.ok = true;
    plan.url = profile->installer_url;
    plan.destination =
        (fs::path(dest_dir) / profile->installer_file).string();
    return plan;
}
std::vector<std::string> legacy_promotion_blockers(VmOsKind kind) {
    const LegacyProfile* profile = vm_legacy_profile(kind);
    if (!profile) return {};
    if (vm_os_info(kind).support != VmOsSupport::Planned) return {};
    // Every gate must be demonstrated on an isolated VM (existing VMs
    // untouched) before the catalog level is raised. See
    // docs/LEGACY_MACOS.md for the checklist behind each line.
    // Releases with demonstrated gates list only what remains
    // (isolated-VM evidence 2026-12-12/13); the rest list all gates.
    switch (kind) {
        case VmOsKind::BigSur:
        case VmOsKind::Mojave:
        case VmOsKind::ElCapitan:
            // Installer, OpenCore boot, install to desktop, network +
            // SSH, legacy agent frame/launch and reboot persistence
            // are demonstrated. Promotion still needs the LSM-side
            // path: there is no automated install route, and a
            // registered VM (vm.toml os profile) has not yet been
            // driven rootless/apps-sync through lsmd.
            return {
                "LSM automated install route (manual Apple route verified)",
                "LSM registration + rootless/apps-sync via lsmd (agent "
                "frame verified standalone)",
                "Accessibility grant + input injection via lsmd",
            };
        case VmOsKind::Ventura:
            return {
                "legacy agent frame after Screen Recording TCC grant "
                "(descriptor/apps verified, frame=0 while denied)",
                "reboot persistence of SSH + agent",
                "LSM automated install route and registration/rootless "
                "via lsmd",
            };
        case VmOsKind::Catalina:
        case VmOsKind::Monterey:
        case VmOsKind::Sonoma:
        case VmOsKind::Sequoia:
            return {
                "guest agent linkage (stats/descriptor/frame/launch)",
                "LSM automated install route and registration/rootless "
                "via lsmd",
            };
        default:
            break;
    }
    std::vector<std::string> blockers;
    if (profile->installer_route == LegacyInstallerRoute::MacRecovery ||
        !macrecovery_command(kind).empty())
        blockers.push_back(
            "recovery image downloaded via OpenCorePkg macrecovery.py "
            "and chunklist verified; guest network works in Recovery "
            "(online installer)");
    else if (profile->installer_route == LegacyInstallerRoute::DirectDmg)
        blockers.push_back(
            "installer .dmg downloaded from Apple CDN and package "
            "signature verified (pkgutil --check-signature in a guest)");
    else
        blockers.push_back(
            "installer obtained via Apple App Store route on a "
            "compatible Mac/guest and transferred as a "
            "createinstallmedia image");
    blockers.push_back("OpenCore profile boots the installer (picker + verbose log)");
    blockers.push_back("install completes to a fresh disk; first boot reaches desktop");
    blockers.push_back("network + SSH (Remote Login) reachable through hostfwd");
    blockers.push_back(std::string("guest integration verified: ") + profile->agent_mode);
    blockers.push_back("reboot persistence and existing-VM isolation re-checked");
    return blockers;
}

// board-id/MLB pairs from OpenCorePkg 1.0.8
// Utilities/macrecovery/recovery_urls.txt (user-supplied 2026-12-11;
// cross-checked against Dortania's mac-install-recovery list).
// macrecovery.py downloads the recovery image straight from Apple;
// it is an online installer, so the guest needs network in Recovery.
std::string macrecovery_command(VmOsKind kind) {
    struct Entry { VmOsKind kind; const char* board; const char* mlb; bool latest; };
    static const Entry kEntries[] = {
        {VmOsKind::Lion, "Mac-C3EC7CD22292981F", "00000000000F0HM00", false},
        {VmOsKind::MountainLion, "Mac-7DF2A3B5E5D671ED", "00000000000F65100", false},
        {VmOsKind::Mavericks, "Mac-F60DEB81FF30ACF6", "00000000000FNN100", false},
        {VmOsKind::Yosemite, "Mac-E43C1C25D4880AD6", "00000000000GDVW00", false},
        {VmOsKind::ElCapitan, "Mac-FFE5EF870D7BA81A", "00000000000GQRX00", false},
        {VmOsKind::Sierra, "Mac-77F17D7DA9285301", "00000000000J0DX00", false},
        {VmOsKind::HighSierra, "Mac-7BA5B2D9E42DDD94", "00000000000J80300", false},
        {VmOsKind::Mojave, "Mac-7BA5B2DFE22DDD8C", "00000000000KXPG00", false},
        {VmOsKind::Catalina, "Mac-CFF7D910A743CAAF", "00000000000PHCD00", false},
        {VmOsKind::BigSur, "Mac-2BD1B31983FE1663", "00000000000000000", false},
        {VmOsKind::Monterey, "Mac-E43C1C25D4880AD6", "00000000000000000", false},
        {VmOsKind::Ventura, "Mac-B4831CEBD52A0C4C", "00000000000000000", false},
        {VmOsKind::Sonoma, "Mac-827FAC58A8FDFA22", "00000000000000000", false},
        {VmOsKind::Sequoia, "Mac-7BA5B2D9E42DDD94", "00000000000000000", false},
        {VmOsKind::Tahoe, "Mac-CFF7D910A743CAAF", "00000000000000000", true},
    };
    for (const auto& e : kEntries) {
        if (e.kind != kind) continue;
        return std::string("python3 share/lsm/macrecovery/macrecovery.py -b ") + e.board +
               " -m " + e.mlb + (e.latest ? " -os latest" : "") + " download";
    }
    return {};
}
std::string goldengate_install_command(const std::string& root,
                                       const std::string& exe_dir,
                                       const std::string& vm_name,
                                       const std::string& disk_path,
                                       const std::string& account_payload) {
    std::string cmd;
    if (const char* env = std::getenv("LSM_GOLDENGATE_INSTALL_CMD"); env && *env) {
        cmd = env;
    } else {
        std::error_code ec;
        for (const fs::path& candidate :
             {fs::path(root) / "share" / "lsm" / "goldengate-install.sh",
              fs::path(exe_dir) / ".." / "share" / "lsm" / "goldengate-install.sh",
              // Source-tree runs (dev/test): the bundled standard script.
              fs::path(exe_dir) / ".." / ".." / "packaging" / "linux" /
                  "goldengate-install.sh"}) {
            if (fs::is_regular_file(candidate, ec)) {
                cmd = "sh " + shell_quote(candidate.string()) +
                      " --vm {vm} --root {root} --disk {disk}" +
                      (account_payload.empty()
                           ? ""
                           : " --account-payload {account_payload}");
                break;
            }
        }
    }
    if (cmd.empty()) return {};
    replace_all(cmd, "{vm}", shell_quote(vm_name));
    replace_all(cmd, "{root}", shell_quote(root));
    replace_all(cmd, "{disk}", shell_quote(disk_path));
    replace_all(cmd, "{account_payload}", shell_quote(account_payload));
    return cmd;
}

}  // namespace lsm::runtime
