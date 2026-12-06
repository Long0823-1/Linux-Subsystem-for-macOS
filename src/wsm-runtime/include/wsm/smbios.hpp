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

namespace wsm::runtime {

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

}  // namespace wsm::runtime
