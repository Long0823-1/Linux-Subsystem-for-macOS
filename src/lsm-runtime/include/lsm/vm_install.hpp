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
VmInstallCheck check_vm_install(VmOsKind kind, const std::string& requested_name,
                                const std::vector<std::string>& existing,
                                uint64_t free_bytes);

// Golden Gate host-side installer command discovery. The Golden Gate
// assembly itself lives in the separate ARM-Support repository; LSM
// launches it through a command template so the kit/installer layout
// can evolve without an LSM rebuild. Placeholders: {vm} {root} {disk}.
// Resolution order:
//   1. $LSM_GOLDENGATE_INSTALL_CMD (template)
//   2. <root>/share/lsm/goldengate-install.sh (executable script)
//   3. <exe_dir>/../share/lsm/goldengate-install.sh
// Returns the resolved command line, or empty when none is configured.
std::string goldengate_install_command(const std::string& root,
                                       const std::string& exe_dir,
                                       const std::string& vm_name,
                                       const std::string& disk_path);

}  // namespace lsm::runtime
