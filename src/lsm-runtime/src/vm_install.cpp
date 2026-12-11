#include "lsm/vm_install.hpp"
#include <algorithm>
#include <cctype>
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
// - SMBIOS: each macOS only boots models it supports; iMac20,1 is too
//   new for Mojave and older, MacPro5,1/iMac18,3-class models fit the
//   legacy releases, MacPro7,1/iMac20,1 fit Catalina..Tahoe.
// - CPU: QEMU Skylake-Client-class works 10.11..26 in OSX-KVM-style
//   setups; Mojave+ needs AVX2, Sierra+ SSE4.1.
// - GPU: reims-vgpu guest kexts/Metal plugin target modern macOS
//   (verified on Tahoe and Golden Gate). Legacy releases have no
//   reims-vgpu driver: software rendering / basic framebuffer only.
// - Guest agent: rootless capture uses ScreenCaptureKit (macOS
//   12.3+). Older guests cannot run the current agent; apps-sync and
//   rootless windows would need a legacy agent build.
const std::vector<VmOsInfo> kCatalog = {
    {VmOsKind::ElCapitan, "elcapitan", "OS X El Capitan", "10.11",
     VmOsSupport::Planned, "MacPro5,1", "Skylake-Client (Penryn-class also works)",
     "No reims-vgpu driver; basic framebuffer / software rendering",
     "No ScreenCaptureKit; current guest agent cannot run",
     "Apple Support direct download (InstallMacOSX.dmg)",
     "Installer route exists, but LSM has no verified OpenCore profile, "
     "offline provisioning or legacy guest agent for 10.11 yet."},
    {VmOsKind::Sierra, "sierra", "macOS Sierra", "10.12",
     VmOsSupport::Planned, "MacPro5,1", "Skylake-Client (SSE4.1 required)",
     "No reims-vgpu driver; basic framebuffer / software rendering",
     "No ScreenCaptureKit; current guest agent cannot run",
     "Apple Support direct download (InstallOS.dmg)",
     "Same gaps as El Capitan: OpenCore profile and legacy agent unverified."},
    {VmOsKind::HighSierra, "highsierra", "macOS High Sierra", "10.13",
     VmOsSupport::Planned, "iMac18,3", "Skylake-Client",
     "No reims-vgpu driver; basic framebuffer / software rendering",
     "No ScreenCaptureKit; current guest agent cannot run",
     "Mac App Store (Apple Support link)",
     "QEMU/OpenCore installs are known to work, but LSM provisioning "
     "and the guest agent are not verified for 10.13."},
    {VmOsKind::Mojave, "mojave", "macOS Mojave", "10.14",
     VmOsSupport::Planned, "iMac18,3", "Skylake-Client (AVX2 required)",
     "No reims-vgpu driver; Metal needs a supported GPU passthrough",
     "No ScreenCaptureKit; current guest agent cannot run",
     "Mac App Store (Apple Support link)",
     "32-bit app support ends here, which is why Mojave is wanted; "
     "LSM still needs a verified OpenCore profile and legacy agent."},
    {VmOsKind::Catalina, "catalina", "macOS Catalina", "10.15",
     VmOsSupport::Planned, "MacPro7,1", "Skylake-Client (AVX2 required)",
     "No reims-vgpu driver verified; software rendering expected",
     "No ScreenCaptureKit; current guest agent cannot run",
     "Mac App Store (Apple Support link)",
     "Modern SMBIOS fits, but installer download, provisioning and "
     "agent compatibility are unverified in LSM."},
    {VmOsKind::BigSur, "bigsur", "macOS Big Sur", "11",
     VmOsSupport::Planned, "MacPro7,1", "Skylake-Client",
     "reims-vgpu unverified on 11; software rendering expected",
     "No ScreenCaptureKit (needs 12.3+); agent unverified",
     "Mac App Store / softwareupdate --fetch-full-installer",
     "Closest legacy candidate: needs installer-route and agent checks."},
    {VmOsKind::Monterey, "monterey", "macOS Monterey", "12",
     VmOsSupport::Planned, "MacPro7,1", "Skylake-Client",
     "reims-vgpu unverified on 12",
     "ScreenCaptureKit from 12.3; agent plausible, unverified",
     "Mac App Store / softwareupdate --fetch-full-installer",
     "Needs installer-route, reims-vgpu and agent verification."},
    {VmOsKind::Ventura, "ventura", "macOS Ventura", "13",
     VmOsSupport::Planned, "MacPro7,1", "Skylake-Client (AVX2 required)",
     "reims-vgpu unverified on 13",
     "ScreenCaptureKit available; agent plausible, unverified",
     "Mac App Store / softwareupdate --fetch-full-installer",
     "Needs installer-route, reims-vgpu and agent verification."},
    {VmOsKind::Sonoma, "sonoma", "macOS Sonoma", "14",
     VmOsSupport::Planned, "MacPro7,1", "Skylake-Client",
     "reims-vgpu unverified on 14",
     "ScreenCaptureKit available; agent plausible, unverified",
     "Mac App Store / softwareupdate --fetch-full-installer",
     "Needs installer-route, reims-vgpu and agent verification."},
    {VmOsKind::Sequoia, "sequoia", "macOS Sequoia", "15",
     VmOsSupport::Planned, "MacPro7,1", "Skylake-Client",
     "reims-vgpu unverified on 15",
     "ScreenCaptureKit available; agent plausible, unverified",
     "Mac App Store / softwareupdate --fetch-full-installer",
     "Nearest to Tahoe; first candidate to promote after verification."},
    {VmOsKind::Tahoe, "tahoe", "macOS Tahoe", "26",
     VmOsSupport::Supported, "iMac20,1", "Skylake-Client",
     "reims-vgpu verified (Metal 3)",
     "Guest agent verified (rootless, permissions, apps-sync)",
     "LSM fresh install (Apple offline installer download)",
     ""},
    {VmOsKind::GoldenGate, "goldengate", "macOS Golden Gate", "27",
     VmOsSupport::Experimental, "iMac20,1", "Skylake-Client (ARM apps translated)",
     "reims-vgpu verified (Metal 3)",
     "Guest agent verified on the assembled system",
     "LSM Golden Gate self-installer (separate ARM-Support repo)",
     "Experimental: assembly runs through the configured "
     "goldengate-install command; AirDrop/Handoff do not work."},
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
        case VmOsKind::ElCapitan:
        case VmOsKind::Sierra:
        case VmOsKind::HighSierra:
        case VmOsKind::Mojave: return 60 * gib;
        default: return 100 * gib;
    }
}
VmInstallCheck check_vm_install(VmOsKind kind, const std::string& requested_name,
                                const std::vector<std::string>& existing,
                                uint64_t free_bytes) {
    VmInstallCheck check;
    check.required_bytes = vm_install_required_bytes(kind);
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
        auto gib = [](uint64_t b) { return std::to_string(b / (1024ull * 1024 * 1024)); };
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
std::string goldengate_install_command(const std::string& root,
                                       const std::string& exe_dir,
                                       const std::string& vm_name,
                                       const std::string& disk_path) {
    std::string cmd;
    if (const char* env = std::getenv("LSM_GOLDENGATE_INSTALL_CMD"); env && *env) {
        cmd = env;
    } else {
        std::error_code ec;
        for (const fs::path& candidate :
             {fs::path(root) / "share" / "lsm" / "goldengate-install.sh",
              fs::path(exe_dir) / ".." / "share" / "lsm" / "goldengate-install.sh"}) {
            if (fs::is_regular_file(candidate, ec)) {
                cmd = "sh " + shell_quote(candidate.string()) +
                      " --vm {vm} --root {root} --disk {disk}";
                break;
            }
        }
    }
    if (cmd.empty()) return {};
    replace_all(cmd, "{vm}", shell_quote(vm_name));
    replace_all(cmd, "{root}", shell_quote(root));
    replace_all(cmd, "{disk}", shell_quote(disk_path));
    return cmd;
}

}  // namespace lsm::runtime
