#pragma once
// Additional-VM installation: LSM can install another macOS VM beside
// the existing ones. The user picks the OS kind; existing VMs are
// never overwritten. The catalog lists every macOS LSM knows about
// with an honest support level -- versions whose installer route,
// OpenCore/SMBIOS profile, GPU path or guest agent are not verified
// yet are shown as planned/unsupported, never as installable.
#include <cstdint>
#include <string>
#include <vector>

namespace lsm::runtime {

enum class VmOsKind {
    Lion,        // 10.7
    MountainLion,// 10.8
    Mavericks,   // 10.9
    Yosemite,    // 10.10
    ElCapitan,   // 10.11
    Sierra,      // 10.12
    HighSierra,  // 10.13
    Mojave,      // 10.14
    Catalina,    // 10.15
    BigSur,      // 11
    Monterey,    // 12
    Ventura,     // 13
    Sonoma,      // 14
    Sequoia,     // 15
    Tahoe,       // 26
    GoldenGate,  // 27 (experimental self-installer)
};

// Supported: installable from LSM today.
// Experimental: installable, route exists but not fully verified.
// Planned: catalogued with a known route; LSM cannot install it yet.
enum class VmOsSupport { Supported, Experimental, Planned };

struct VmOsInfo {
    VmOsKind kind;
    const char* id;           // "tahoe", "goldengate", "mojave", ...
    const char* label;        // "macOS Tahoe"
    const char* version;      // "26", "10.14", ...
    VmOsSupport support;
    const char* smbios;       // recommended SystemProductName
    const char* cpu;          // QEMU CPU model note
    const char* gpu;          // GPU path note (reims-vgpu / software)
    const char* guest_agent;  // guest-agent / rootless note
    const char* route;        // Apple-official installer route
    const char* note;         // why planned / caveats
};

const std::vector<VmOsInfo>& vm_os_catalog();
const VmOsInfo& vm_os_info(VmOsKind kind);

// Accepts ids and common spellings ("golden-gate", "el-capitan",
// "high-sierra", case-insensitive). Returns false for anything else.
bool parse_vm_os_kind(const std::string& text, VmOsKind& kind);
const char* vm_os_kind_id(VmOsKind kind);
const char* vm_os_kind_label(VmOsKind kind);
const char* vm_os_support_id(VmOsSupport support);

// Default VM name for a new install of this OS kind.
std::string vm_os_default_name(VmOsKind kind);

// First free name: base, base-2, base-3, ... avoiding every existing
// name (exact match). Always returns a name not in `existing`.
std::string unique_vm_name(const std::string& base,
                           const std::vector<std::string>& existing);

// Free bytes that must be available before starting an install.
uint64_t vm_install_required_bytes(VmOsKind kind);

// Effective Golden Gate requirement on the LSM root filesystem. The
// generic 160 GiB covers preparing kit+installer image and keeping
// the ~160G-virtual work disk on the root. When the installer image
// is already prepared under <root>/goldengate (or LSM_GG_INSTALLER_IMG)
// and goldengate-install.sh will place the work disk on a large
// secondary mount (LSM_GG_WORK_DIR, or /mnt/ntfs-sda1 with >200 GiB
// free while the root has <200 GiB free), only the assembled target
// disk (~45 GiB measured) lands on the root, so 60 GiB suffices.
uint64_t goldengate_required_bytes(const std::string& root,
                                   uint64_t root_free_bytes);

// Where the new Golden Gate VM's disk.qcow2 will be created. Normally
// <root>/runtime/reims-ctl/vms/<vm>/disk.qcow2. When the root
// filesystem cannot hold the assembled target (<60 GiB free) but a
// large secondary mount (/mnt/ntfs-sda1, >200 GiB free) exists, the
// VM folder goes to /mnt/ntfs-sda1/lsm-vms/<vm>/ instead and
// goldengate-install.sh links it back into the root vms folder.
// LSM_GG_VM_DIR overrides the VM folder parent directory.
std::string goldengate_disk_path(const std::string& root,
                                 const std::string& vm_name,
                                 uint64_t root_free_bytes);

struct VmInstallCheck {
    bool ok = false;
    std::string vm_name;      // resolved (unique) name when ok
    uint64_t required_bytes = 0;
    std::string error;        // human-readable reason when !ok
};

// Validate an additional-VM install request. `requested_name` may be
// empty (a unique default is chosen). An explicitly requested name
// that already exists is refused -- existing VMs are never reused or
// overwritten. Planned OS kinds are refused with the reason. Capacity
// is checked against `free_bytes`.
// `required_override` (when non-zero) replaces the generic
// vm_install_required_bytes(kind) capacity requirement, e.g. the
// effective Golden Gate figure from goldengate_required_bytes().
VmInstallCheck check_vm_install(VmOsKind kind, const std::string& requested_name,
                                const std::vector<std::string>& existing,
                                uint64_t free_bytes,
                                uint64_t required_override = 0);

// Legacy (planned) macOS profile: everything LSM needs to promote a
// planned release to experimental, in one auditable place. Defining a
// profile does NOT make the OS installable; check_vm_install still
// refuses planned kinds until every promotion blocker below is cleared
// on real hardware and the catalog support level is raised deliberately.
// Design rationale: docs/LEGACY_MACOS.md.
enum class LegacyInstallerRoute {
    MacRecovery, // OpenCorePkg macrecovery.py -> Apple recovery image
                 // (Lion..Tahoe; online installer, needs guest network)
    DirectDmg,   // Apple Support .dmg on Apple's CDN (10.11/10.12)
    AppStore,    // Mac App Store link from Apple Support (10.13..15)
    None,        // supported/experimental kinds have no legacy profile
};

struct LegacyProfile {
    VmOsKind kind;
    LegacyInstallerRoute installer_route;
    const char* installer_url;    // direct Apple CDN URL, "" if App Store
    const char* installer_file;   // expected file name, "" if App Store
    const char* qemu_cpu;         // -cpu model string for this guest
    const char* fake_cpuid;       // OpenCore Kernel>Emulate note
    const char* nic_device;       // QEMU -device for networking
    const char* gpu_device;       // QEMU -device (never reims-vgpu)
    const char* usb_device;       // QEMU -device for USB
    const char* disk_filesystem;  // HFS+ / APFS expectation
    const char* opencore;         // drivers/quirks/SecureBootModel notes
    const char* boot_args;        // install-time boot-args
    const char* agent_mode;       // legacy guest-agent transport/capture
};

// Profile for planned kinds; nullptr for Tahoe/Golden Gate.
const LegacyProfile* vm_legacy_profile(VmOsKind kind);

// True only for Apple-owned hosts LSM may fetch an installer from.
// Anything else (mirrors, file hosts) is refused by design.
bool apple_official_installer_url(const std::string& url);

struct LegacyInstallerPlan {
    bool ok = false;
    std::string url;          // direct download URL when ok
    std::string destination;  // <dest_dir>/<installer_file>
    std::string error;        // why no direct plan (e.g. App Store only)
};

// Direct-download plan for a legacy installer. App Store releases have
// no direct plan: Apple only offers them to a compatible Mac, so LSM
// must not invent a mirror URL for them.
LegacyInstallerPlan legacy_installer_plan(VmOsKind kind,
                                          const std::string& dest_dir);

// macrecovery.py download command for this kind (OpenCorePkg 1.0.8
// Utilities/macrecovery/recovery_urls.txt values, user-supplied
// 2026-12-11). Empty for Golden Gate (no Apple recovery image).
// The recovery image is an online installer: the guest needs network
// during installation. Tahoe uses "-os latest".
std::string macrecovery_command(VmOsKind kind);

// Unmet conditions that keep this kind planned. Empty only once the
// kind has been verified end to end and promoted in the catalog.
std::vector<std::string> legacy_promotion_blockers(VmOsKind kind);

// Golden Gate host-side installer command discovery. The Golden Gate
// assembly itself lives in the separate ARM-Support repository; LSM
// launches it through a command template so the kit/installer layout
// can evolve without an LSM rebuild. Placeholders: {vm} {root} {disk}
// {account_payload}. The account payload is a 0700 directory holding the
// user-chosen fresh-install settings/password for the offline setup;
// only its path travels on the command line, never the password.
// Resolution order:
//   1. $LSM_GOLDENGATE_INSTALL_CMD (template)
//   2. <root>/share/lsm/goldengate-install.sh (executable script)
//   3. <exe_dir>/../share/lsm/goldengate-install.sh
// Returns the resolved command line, or empty when none is configured.
std::string goldengate_install_command(const std::string& root,
                                       const std::string& exe_dir,
                                       const std::string& vm_name,
                                       const std::string& disk_path,
                                       const std::string& account_payload = {});

}  // namespace lsm::runtime
