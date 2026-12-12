#pragma once
#include "lsm/paths.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace lsm::runtime {

enum class BinaryArch {
    Unknown,
    X86_64,
    Arm64,
    Universal,
};

struct AppBundleInfo {
    std::string id;                // CFBundleIdentifier or derived slug
    std::string name;              // CFBundleDisplayName / CFBundleName
    std::string version;           // CFBundleShortVersionString
    std::string min_macos;         // LSMinimumSystemVersion
    std::string bundle_path;       // Path to .app or Mach-O binary
    std::string executable_path;   // Resolved Contents/MacOS/<exec>
    std::string icon_path;         // Host-cached PNG, or a local .icns/.png/Assets.car
    std::string icon_source;       // CFBundleIconFile, CFBundleIconName, Assets.car, guest, generic
    std::string source;            // guest, builtin, local
    std::string last_synced_at;    // UTC ISO-8601, empty until guest sync
    BinaryArch arch = BinaryArch::Unknown;
    bool requires_arm64_translation = false;
};

// Parses Mach-O thin (MH_MAGIC_64) and fat (FAT_MAGIC / FAT_CIGAM) headers
BinaryArch inspect_macho_architecture(const std::string& file_path);
std::string arch_to_string(BinaryArch a);

// Inspects a macOS .app bundle (Info.plist + Mach-O binary) or standalone Mach-O executable
bool inspect_macos_app(const std::string& path, AppBundleInfo& out, std::string& err);

// Per-VM app library: <root>/runtime/config/apps/<vm>.json, icons in
// <root>/runtime/config/apps/<vm>/icons. The legacy single library
// (<root>/runtime/config/apps.json) belonged to whichever VM was
// current before per-VM libraries existed; migrate_legacy_app_registry
// copies it (and its icons) to that owner VM once and records the
// owner, so other VMs never inherit another VM's apps.
std::string app_registry_path(const std::string& root, const std::string& vm_name);
std::string legacy_app_registry_owner(const std::string& root);
bool migrate_legacy_app_registry(const std::string& root, const std::string& owner_vm);

// Per-VM guest SSH settings: <root>/runtime/config/guest-ssh-<vm>.conf,
// always carrying vm=<vm>. The legacy unscoped guest-ssh.conf is only
// honoured when its vm= field names the requested VM. It is never
// assigned by "current VM" or by the legacy app-library owner: that
// inference attributed a deleted GoldenGate's user/key to Tahoe
// (2026-12-13) and Refresh apps tried to log in with the wrong VM's
// settings. Saving a VM's settings quarantines an unscoped or
// other-VM legacy file so old binaries cannot resurrect it either.
struct GuestSshConfig {
    std::string vm;
    std::string target;
    std::string key;
    std::string user;
};
bool load_guest_ssh_config(const std::string& root, const std::string& vm_name,
                           GuestSshConfig& out);
bool save_guest_ssh_config(const std::string& root, const std::string& vm_name,
                           const std::string& target, const std::string& key,
                           const std::string& user);
bool remove_guest_ssh_config(const std::string& root, const std::string& vm_name);

class AppRegistry {
public:
    explicit AppRegistry(std::string storage_file = lsm::core::resolve_lsm_root() + "/runtime/config/apps.json");

    bool load();
    bool save() const;

    bool register_app(const std::string& path, AppBundleInfo& out, std::string& err);
    bool remove_app(const std::string& id);
    void upsert(const AppBundleInfo& info);   // add or replace by id (call save() after)
    std::vector<AppBundleInfo> list() const;
    bool find(const std::string& id, AppBundleInfo& out) const;
    std::string to_json() const;
    const std::string& storage_file() const { return storage_file_; }
    std::string icon_cache_dir() const;

private:
    std::string storage_file_;
    std::vector<AppBundleInfo> apps_;
};

} // namespace lsm::runtime
