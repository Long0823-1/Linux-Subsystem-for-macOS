#pragma once
// OpenCore SMBIOS identity: free-form editing plus per-model generation.
//
// Values are format-compatible with OpenCore's PlatformInfo>Generic keys
// (SystemProductName, SystemSerialNumber, MLB, SystemUUID, ROM). Generated
// serials/MLBs are structurally consistent for the chosen model; they are
// not Apple-registered identifiers.
#include <cstdint>
#include <string>
#include <vector>

namespace lsm::runtime {

struct SmbiosIdentity {
  std::string system_product_name;   // e.g. iMac20,1
  std::string system_serial_number;  // 11-12 chars, uppercase alnum
  std::string mlb;                   // board serial, 13 or 17 chars
  std::string system_uuid;           // canonical UUID text
  std::string rom;                   // 12 hex digits (6 bytes)
  std::string board_product;         // optional, e.g. Mac-XXXXXXXXXXXXXXXX
};

struct SmbiosModel {
  const char* product;
  const char* description;
  const char* serial_code;  // 4-char model code used as serial suffix
};

const std::vector<SmbiosModel>& smbios_models();
const SmbiosModel* smbios_find_model(const std::string& product);

// seed 0 = random. Deterministic for a nonzero seed (tests/reproducibility).
bool smbios_generate(const std::string& product, uint64_t seed,
                     SmbiosIdentity& out, std::string& error);
bool smbios_validate(const SmbiosIdentity& id, std::string& error);
std::string smbios_to_json(const SmbiosIdentity& id);
std::string smbios_models_json();

// Read PlatformInfo>Generic from an OpenCore config.plist (XML plist).
bool smbios_read_config(const std::string& config_path, SmbiosIdentity& out,
                        std::string& error);
// Apply to a config.plist: validates, writes a timestamped .bak copy beside
// it, atomically replaces, then re-reads and verifies. Empty fields in `id`
// leave the existing value untouched. backup_path receives the .bak path.
bool smbios_apply_config(const std::string& config_path,
                         const SmbiosIdentity& id, std::string& backup_path,
                         std::string& error);


// Direct OpenCore ESP access inside opencore.qcow2 (EFI/OC/config.plist).
// Uses qemu-img + mtools on a converted copy; the original image is only
// replaced after a whole-image backup and a re-read verification of the new
// image. Apply/restore refuse while a sibling qemu.pid is alive unless
// allow_running_replace is set (the running QEMU keeps the old inode; the
// new image applies at next start). Identifiers are never printed by these
// functions.
bool smbios_read_opencore_qcow2(const std::string& qcow2_path,
                                SmbiosIdentity& out, std::string& error);
bool smbios_apply_opencore_qcow2(const std::string& qcow2_path,
                                 const SmbiosIdentity& id,
                                 std::string& backup_path, std::string& error,
                                 bool allow_running_replace = false);
bool smbios_restore_opencore_qcow2(const std::string& qcow2_path,
                                   const std::string& backup_qcow2_path,
                                   std::string& pre_restore_backup_path,
                                   std::string& error,
                                   bool allow_running_replace = false);
std::string smbios_redacted_json(const SmbiosIdentity& id);

// csr-active-config (NVRAM>Add>7C436110-AB2A-4BBB-A880-FE41995C9F82) in an
// OpenCore config.plist / opencore.qcow2. LSM temporarily sets 0x02
// (CSR_ALLOW_UNRESTRICTED_FS only) for one boot so the Screen Recording
// TCC row can be written, then restores the original value. Set ensures
// the NVRAM>Delete entry exists so OpenCore enforces the Add value over
// any stale NVRAM variable. Same backup+verify discipline as SMBIOS;
// identifiers in the config are never printed or logged.
bool opencore_config_read_csr(const std::string& config_path,
                              uint32_t& value_out, bool& present_out,
                              std::string& error);
bool opencore_config_set_csr(const std::string& config_path, uint32_t value,
                             std::string& backup_path, std::string& error);
bool opencore_read_csr_qcow2(const std::string& qcow2_path,
                             uint32_t& value_out, bool& present_out,
                             std::string& error);
bool opencore_set_csr_qcow2(const std::string& qcow2_path, uint32_t value,
                            std::string& backup_path, std::string& error,
                            bool allow_running_replace = false);

// boot-args (NVRAM>Add>7C436110-AB2A-4BBB-A880-FE41995C9F82, <string>) in
// an OpenCore config.plist / opencore.qcow2. Same discipline as csr:
// Delete entry ensured, backup + re-read verification, SMBIOS identity
// proven unchanged. Setting an empty string writes an empty <string>
// (present_out then reads back true with an empty value); control
// characters are rejected.
bool opencore_config_read_boot_args(const std::string& config_path,
                                    std::string& value_out,
                                    bool& present_out, std::string& error);
bool opencore_config_set_boot_args(const std::string& config_path,
                                   const std::string& value,
                                   std::string& backup_path,
                                   std::string& error);
bool opencore_read_boot_args_qcow2(const std::string& qcow2_path,
                                   std::string& value_out, bool& present_out,
                                   std::string& error);
bool opencore_set_boot_args_qcow2(const std::string& qcow2_path,
                                  const std::string& value,
                                  std::string& backup_path,
                                  std::string& error,
                                  bool allow_running_replace = false);

// Misc>Boot picker visibility (ShowPicker <true/>/<false/> + Timeout
// <integer>). Offline repair temporarily shows the picker with a long
// timeout: with ShowPicker=false and Timeout=5 the Cmd+R hotkey window
// is over before the host's QMP key hold reliably lands (measured on
// Tahoe 2026-12-07: repeated attempts booted the normal desktop), so
// Recovery was unreachable. Same backup+verify discipline; the caller
// restores the original values after the repair boot.
bool opencore_config_read_picker(const std::string& config_path,
                                 bool& show_out, int& timeout_out,
                                 std::string& error);
bool opencore_config_set_picker(const std::string& config_path, bool show,
                                int timeout, std::string& backup_path,
                                std::string& error);
bool opencore_read_picker_qcow2(const std::string& qcow2_path,
                                bool& show_out, int& timeout_out,
                                std::string& error);
bool opencore_set_picker_qcow2(const std::string& qcow2_path, bool show,
                               int timeout, std::string& backup_path,
                               std::string& error,
                               bool allow_running_replace = false);

// The repair-temporary picker value is ShowPicker=true + Timeout=0:
// the picker waits forever and macOS never auto-boots. Before setting
// it, offline repair persists the original values in a state file so
// an interrupted repair (daemon restart, host reboot) can still
// restore them; without this, a later repair saw true/0 already in
// place, treated it as the user's original setting, and never
// restored it (Tahoe, 2026-12-08: normal starts stuck at the picker).
bool opencore_picker_is_temporary(bool show, int timeout);
std::string opencore_picker_state_path(const std::string& root,
                                       const std::string& vm);
bool opencore_picker_state_save(const std::string& state_path, bool show,
                                int timeout, std::string& error);
// False when absent or invalid (caller falls back to false/5).
bool opencore_picker_state_load(const std::string& state_path, bool& show,
                                int& timeout);
void opencore_picker_state_clear(const std::string& state_path);
// Normal-start guard: if the VM's OpenCore picker is left at the
// repair-temporary true/0, restore the persisted original (or the
// auto-boot default ShowPicker=false/Timeout=5) and clear the state
// file. No-op when the picker already auto-boots. Must not run while
// offline repair is in progress (it needs the picker shown).
bool opencore_ensure_autoboot(const std::string& root, const std::string& vm,
                              std::string& detail, std::string& error);

}  // namespace lsm::runtime
