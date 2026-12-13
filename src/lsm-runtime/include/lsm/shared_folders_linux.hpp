#pragma once
#include <string>
#include <vector>

namespace lsm::runtime {

// One Linux folder exposed to one macOS VM over the LSM WebDAV share.
// The guest sees it at ~/Linux/<name>. Configuration is stored per VM
// (runtime/config/shared-folders-<vm>.conf) so switching VMs never
// mixes another VM's folders into the share.
struct SharedFolder {
  std::string id;        // stable slug, unique within the VM
  std::string name;      // guest-visible folder name under ~/Linux
  std::string host_path; // absolute Linux path
  bool read_only = false;
  bool exists = false;   // filled in on load/list, not persisted
};

std::string shared_folders_config_path(const std::string& root,
                                       const std::string& vm_name);
std::vector<SharedFolder> load_shared_folders(const std::string& root,
                                              const std::string& vm_name);
bool save_shared_folders(const std::string& root, const std::string& vm_name,
                         const std::vector<SharedFolder>& folders,
                         std::string& error);

// Validates and normalises a user-chosen folder. Rejects relative
// paths, missing/non-directory paths, the filesystem root, and LSM's
// own VM disk folders (sharing a running VM's disk folder back into
// the guest would let macOS corrupt it).
bool validate_shared_folder_path(const std::string& root,
                                 const std::string& path,
                                 std::string& canonical, std::string& error);

// Adds (or updates read_only for) a folder; assigns a unique guest
// name derived from the basename. Returns false with error set.
bool add_shared_folder(std::vector<SharedFolder>& folders,
                       const std::string& root, const std::string& path,
                       bool read_only, SharedFolder& added,
                       std::string& error);
bool remove_shared_folder(std::vector<SharedFolder>& folders,
                          const std::string& id);

// Percent-encoding helpers for the config file (paths may contain
// spaces, tabs, '=' or non-ASCII).
std::string shared_folder_encode(const std::string& value);
std::string shared_folder_decode(const std::string& value);
std::string shared_folders_serialize(const std::vector<SharedFolder>& folders);
std::vector<SharedFolder> shared_folders_parse(const std::string& text);

// Guest-side shell script (run over SSH in the macOS guest) that
// installs/refreshes the login LaunchAgent mounting the WebDAV share
// at ~/Linux and mounts it now. An empty url removes the agent and
// unmounts. The URL carries the per-VM token; it is written only to
// the guest user's own LaunchAgent/script (mode 600).
std::string shared_folder_guest_script(const std::string& guest_url);

} // namespace lsm::runtime
