#pragma once
#include <filesystem>
#include <system_error>

namespace lsm::runtime {
// Legacy installations use reims-ctl's shared registry. New installations get a registry
// under their own root, persisted by the directory so it survives the VM being created.
inline bool should_isolate_reims_registry(const std::filesystem::path& root) {
    std::error_code ec;
    const auto registry = root / "runtime" / "config" / "reims-ctl";
    if (std::filesystem::is_directory(registry, ec)) return true;
    ec.clear();
    return !std::filesystem::exists(root / "runtime" / "reims-ctl" / "vms" / "wsm-default" / "vm.toml", ec) && !ec;
}
}
