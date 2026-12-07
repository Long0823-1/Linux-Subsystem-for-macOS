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
