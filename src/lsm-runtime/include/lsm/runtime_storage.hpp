#pragma once
#include <filesystem>
#include <string>

namespace lsm::runtime {
// Select storage before any VM or download exists. Existing data is never moved or deleted.
bool select_runtime_storage(const std::filesystem::path& root,
                            const std::filesystem::path& destination, std::string& error);
std::filesystem::path runtime_storage_path(const std::filesystem::path& root);
}
