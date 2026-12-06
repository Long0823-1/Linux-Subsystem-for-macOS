#pragma once
#include "wsm/app_registry.hpp"
#include <string>
#include <vector>

namespace wsm::runtime {

// Discover macOS apps in the guest over SSH and mirror them as Linux
// .desktop shortcuts (Exec=wsmlaunch <bundle-id>).
std::string guest_app_list_remote_command();
std::vector<AppBundleInfo> parse_guest_app_list(const std::string& text);
bool sync_guest_apps(AppRegistry& registry, int ssh_port, int& synced,
                     std::string& error);

} // namespace wsm::runtime
