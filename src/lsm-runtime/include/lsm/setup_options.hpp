#pragma once
// Setup-time options chosen in the setup assistant: the csr-active-config
// profile (optionally temporary, restored after the first boot), extra
// boot-args, and the storage root the LSM runtime lives in.
//
// These are pure backend helpers: parsing/validation, storage inspection
// and preparation, and the temporary-CSR state file. Callers (lsmd /
// provisioner) decide when to apply them; apply_temporary_csr must only
// ever be handed a freshly created VM's OpenCore image, never an existing
// VM the user did not ask to modify.
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace lsm::runtime {

// ---- csr-active-config profile + boot-args -------------------------------

struct CsrOptions {
  std::string profile = "sip";  // sip | minimal | oclp | custom
  uint32_t value = 0;           // resolved csr-active-config value
  bool temporary = true;        // restore the original after first boot
  std::string boot_args;        // extra boot-args; empty = leave unchanged
  bool boot_args_confirmed = false;
};

// Parse the setup request body. Recognised keys (all optional; other keys
// in the body, e.g. fresh-install fields, are ignored):
//   csr_profile         "sip" (0x0) | "minimal" (0x2,
//                       CSR_ALLOW_UNRESTRICTED_FS) | "oclp" (0xFFF) |
//                       "custom"
//   csr_custom          required for "custom": "0x..." string (1-8 hex
//                       digits) or a JSON integer 0..0xFFFFFFFF
//   csr_temporary       bool, default true
//   boot_args           string, <=512 chars, no control characters
//   boot_args_confirmed bool; required true when boot_args is non-empty
// Wrong types / malformed values are errors, never silently defaulted.
bool parse_csr_options_json(const std::string& body, CsrOptions& out,
                            std::string& error);

// JSON describing the chosen profile plus every profile's value (decimal
// and hex), description and danger level, for the setup UI.
std::string csr_options_json(const CsrOptions& options);

// ---- storage root ----------------------------------------------------------

struct StorageInfo {
  std::string path;
  bool exists = false;
  bool writable = false;
  bool has_existing_data = false;  // LSM runtime markers present
  bool has_vm = false;             // a VM disk is present
  uint64_t free_bytes = 0;
  uint64_t total_bytes = 0;
  std::string filesystem_type;  // e.g. "tmpfs", "ext4", "btrfs"
  bool is_tmpfs = false;        // RAM-backed: unsuitable for VM storage
  std::string warning;          // non-fatal warning (e.g. tmpfs)
  std::string error;  // soft problem (e.g. not writable), may be set on success
};

// Inspect a candidate storage path without creating anything. The path
// must be absolute after ~ expansion. Writability is proven by actually
// creating (and removing) a temporary file; for a path that does not
// exist yet the nearest existing ancestor is tested instead and
// exists=false is returned. Returns false only for an invalid path, a
// non-directory, or when no existing ancestor can be inspected.
bool inspect_storage_path(const std::string& path, StorageInfo& out,
                          std::string& error);

// Turn a user-selected folder into an LSM root: the folder itself when it
// already is one (has runtime/), otherwise <selected>/LSM-Runtime.
// Creates the runtime directory layout and symlinks reims assets (qemu,
// prebuilt, installers, ambrosia, reims-ctl binaries, ...) from
// current_root when present there; existing entries are never
// overwritten. info describes the prepared root (writable, free space).
bool prepare_storage_root(const std::string& selected,
                          const std::string& current_root,
                          std::string& new_root, StorageInfo& info,
                          std::string& error);

// Link reims runtime assets (reims-ctl binaries, QEMU, prebuilt GPU
// files, ambrosia and install metadata) from source_root into dest_root.
// Existing destination entries always win. This is used both when the
// storage root changes and when importing a VM from another LSM root:
// importing only the VM folder must not leave the destination unable to
// start it because the runtime components stayed behind.
bool carry_reims_runtime_assets(const std::string& source_root,
                                const std::string& dest_root,
                                std::string& error);

struct RuntimeAssetsStatus {
  bool ready = false;
  std::vector<std::string> missing;
  std::string source_root;  // root assets were carried from, when repaired
  std::string detail;
};

// Required reims components missing from root (empty = ready to start a VM).
std::vector<std::string> missing_reims_runtime_assets(
    const std::string& root);

// Make root able to start VMs: repair dangling/incomplete asset links,
// carry assets from preferred_source or another LSM root found on this
// machine, and as a last resort run the bundled install-reims.sh to
// fetch/build them. Existing destination entries are preserved unless
// they are dangling links. progress receives human-readable stages.
bool ensure_reims_runtime_assets(
    const std::string& dest_root, const std::string& preferred_source,
    const std::function<void(const std::string&)>& progress,
    RuntimeAssetsStatus& status, std::string& error);

std::string storage_info_json(const StorageInfo& info);

// ---- temporary CSR state ---------------------------------------------------
// Persisted at <root>/runtime/config/temporary-csr.conf (key=value) so a
// setup interrupted between applying the relaxed csr value and the first
// boot can still restore the original values on resume.

struct TemporaryCsrState {
  std::string vm_name;
  std::string opencore_qcow2;
  uint32_t original_csr = 0;
  bool original_present = false;  // csr key existed before applying
  uint32_t applied_csr = 0;
  std::string original_boot_args;
  std::string applied_boot_args;
  bool temporary = true;
  bool boot_seen = false;
};

bool save_temporary_csr_state(const std::string& root,
                              const TemporaryCsrState& state,
                              std::string& error);
// False when no (readable) state file exists.
bool load_temporary_csr_state(const std::string& root,
                              TemporaryCsrState& state);
void clear_temporary_csr_state(const std::string& root);

// Record the current csr/boot-args of opencore_qcow2, apply the chosen
// values (skipping writes that would not change anything) and persist
// the state first, so restore works even if applying fails halfway.
// Re-running for the same OpenCore image (setup resume) keeps the
// originally recorded values instead of mistaking the already-relaxed
// values for the originals. New VMs only; see header comment.
bool apply_temporary_csr(const std::string& root, const std::string& vm_name,
                         const std::string& opencore_qcow2,
                         const CsrOptions& options, TemporaryCsrState& state,
                         std::string& error);

// Undo apply_temporary_csr using the persisted state. Assumes the VM is
// stopped (the qcow2 edit refuses while it runs). A non-temporary state
// is simply cleared with restored=false; no state at all is a no-op
// success. On failure the state file is kept so restore can be retried.
bool restore_temporary_csr(const std::string& root, std::string& error,
                           bool& restored);

}  // namespace lsm::runtime
