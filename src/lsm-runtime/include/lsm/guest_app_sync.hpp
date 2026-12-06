#pragma once
#include "lsm/app_registry.hpp"
#include <string>
#include <vector>

namespace lsm::runtime {

// Discover macOS apps in the guest over SSH and mirror them as Linux
// .desktop shortcuts (Exec=lsmlaunch <bundle-id>).
std::string guest_app_list_remote_command();
std::vector<AppBundleInfo> parse_guest_app_list(const std::string& text);
bool sync_guest_apps(AppRegistry& registry, int ssh_port, int& synced,
                     std::string& error);
// Explicit target/key form used by fresh-install provisioning (no env needed).
bool sync_guest_apps(AppRegistry& registry, int ssh_port, const std::string& target,
                     const std::string& key_path, int& synced, std::string& error);

} // namespace lsm::runtime
