#pragma once
// Import a complete VM created by LSM / reims-ctl: either one VM folder
// (containing vm.toml) or an LSM root containing several VMs. The source
// is only read; the VM is copied into the current LSM root and registered
// under a chosen name. Absolute paths inside vm.toml (system disk,
// installer) are followed during inspection and rewritten to the copy.
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace lsm::runtime {

struct VmImportCandidate {
  std::string name;          // name recorded in vm.toml / folder name
  std::string path;          // VM folder
  std::string source_root;   // LSM root that owns path, when recognisable
  std::string profile;
  int cpus = 0;
  int memory_mib = 0;
  int ssh_port = 0;
  std::string display_mode;  // window|desktop|"" when not recorded
  std::string disk_path;     // resolved system disk (may be outside path)
  std::string disk_format;
  uint64_t disk_file_bytes = 0;
  uint64_t disk_virtual_bytes = 0;
  bool has_opencore = false;
  bool has_firmware_code = false;
  bool has_firmware_vars = false;
  bool agent_iso_mounted = false;
  bool running = false;
  uint64_t total_bytes = 0;  // allocated bytes of files actually copied
  uint64_t excluded_bytes = 0;  // apparent bytes of intermediates not copied
  int excluded_files = 0;
  std::vector<std::string> files;     // VM-folder files carried over
  std::vector<std::string> warnings;  // external refs, skipped links, ...
  std::string error;                  // non-empty: not importable
};

// Inspect a VM folder or an LSM root. A root may yield several
// candidates; a folder with vm.toml yields exactly one. Returns false
// only when the path is neither. Individual broken VMs are returned as
// candidates with error set so the UI can show why they cannot be used.
bool vm_import_inspect(const std::string& path,
                       std::vector<VmImportCandidate>& out,
                       std::string& error);
std::string vm_import_candidates_json(
    const std::vector<VmImportCandidate>& candidates);

struct VmImportOptions {
  std::string dest_name;     // required, valid VM name, must not exist
  int cpus = 0;              // 0 = keep the source value
  int memory_mib = 0;        // 0 = keep
  int ssh_port = 0;          // 0 = keep; callers pass the current port
  std::string display_mode;  // "" = keep
  std::function<void(const std::string&)> progress;
};

struct VmImportResult {
  VmImportCandidate source;
  std::string dest_dir;
  std::string note;
};

struct VmExportOptions {
  bool include_runtime = true;
};

struct VmExportInfo {
  std::string name;
  std::string source_dir;
  std::string dest_parent;
  std::string dest_dir;  // <dest_parent>/<name>.lsm-vm
  uint64_t required_bytes = 0;
  uint64_t free_bytes = 0;
  bool include_runtime = true;
  bool running = false;
  std::vector<std::string> warnings;
  std::string error;
};

struct VmExportResult {
  std::string name;
  std::string dest_dir;
  uint64_t copied_bytes = 0;
  std::vector<std::string> warnings;
};

// Copy candidate into <dest_root>/runtime/reims-ctl/vms/<dest_name>.
// Refuses a running source, an existing destination, insufficient free
// space, and source/destination overlap. The copy is built in a
// temporary sibling directory and renamed into place only after the
// copied disk/OpenCore/firmware and rewritten vm.toml verify; failures
// remove the temporary copy. The source VM is never modified.
bool vm_import_copy(const VmImportCandidate& candidate,
                    const std::string& dest_root,
                    const VmImportOptions& options, VmImportResult& out,
                    std::string& error);

struct VmDeleteInfo {
  std::string name;
  std::string path;
  uint64_t total_bytes = 0;  // allocated bytes inside the VM folder
  bool running = false;
  std::vector<std::string> warnings;  // external files that are preserved
  std::string error;
};

// Inspect one VM in <root>/runtime/reims-ctl/vms for deletion. Only the
// VM folder itself is ever removed: symlink targets and files referenced
// from outside the folder (for example an external system disk) are
// preserved and reported as warnings.
bool vm_delete_inspect(const std::string& root, const std::string& name,
                       VmDeleteInfo& out, std::string& error);

// Delete one stopped VM. confirm_name must exactly match name. The folder
// is first renamed to a hidden sibling, then removed without following
// symlinks; on failure it is renamed back when possible.
bool vm_delete(const std::string& root, const std::string& name,
               const std::string& confirm_name, VmDeleteInfo& out,
               std::string& error);

// Export one stopped VM as a portable LSM root folder
// (<dest_parent>/<name>.lsm-vm) that the LSM VM-folder import accepts.
// The disk is copied as-is, never converted; the source is not modified.
bool vm_export_inspect(const std::string& root, const std::string& name,
                       const std::string& dest_parent, bool include_runtime,
                       VmExportInfo& out, std::string& error);
bool vm_export_copy(const std::string& root, const std::string& name,
                    const std::string& dest_parent,
                    const VmExportOptions& options,
                    const std::function<void(const std::string&)>& progress,
                    VmExportResult& out, std::string& error);

// Write lsm-vm.json metadata into a VM folder so future LSM versions
// (and the import inspect above) can recognise it without guessing.
// Existing vm.toml-based folders keep working unchanged.
bool vm_write_metadata(const std::string& vm_dir, const std::string& origin,
                       std::string& error,
                       const std::string& source_root = "");

}  // namespace lsm::runtime
