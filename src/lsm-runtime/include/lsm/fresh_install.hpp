#pragma once
#include "lsm/app_registry.hpp"
#include <cstdint>
#include <string>

namespace lsm::runtime {

// User-chosen settings for a fresh macOS install. Defaults in the UI/CLI are
// only input aids; every field here is whatever the user entered. The
// password is transient: it is held in memory until the offline payload is
// written, the payload copy is erased after application, and it is never
// written to state, settings, argv, or logs.
struct FreshInstallSettings {
    std::string username;
    std::string display_name;
    std::string password;  // transient, wipe after use
    std::string language = "ja-JP";
    std::string region = "JP";
    std::string keyboard = "com.apple.keylayout.Japanese";
    std::string timezone = "Asia/Tokyo";
    void wipe_password();
};

bool validate_fresh_install_settings(const FreshInstallSettings& s, std::string& error);
// Minimal JSON string-field extraction for the local setup API body.
bool parse_fresh_install_settings_json(const std::string& body,
                                       FreshInstallSettings& settings,
                                       std::string& error);
std::string fresh_install_settings_json(const FreshInstallSettings& s);  // no password

struct FreshInstallState {
    std::string origin;  // "fresh", "imported", or empty (unknown/existing)
    std::string phase;   // prepared|installing|offline|first-boot|ready|failed|needs-password
    FreshInstallSettings settings;  // password always empty when loaded
    std::string last_error;
    // Last install-job progress, persisted so a failed job keeps its
    // stage/error/resume guidance across an lsmd restart (phase must
    // never be left at "installing" after a failure). Epoch seconds.
    std::string os_kind;           // "tahoe" | "goldengate" | ""
    int stage_index = 0;           // 1..10 normalized, 0 = unknown
    std::string stage_name;
    std::string current_activity;
    std::string resume_hint;
    int64_t started_at = 0;
    int64_t stage_started_at = 0;
    // Screen Recording provisioning outcome: "granted" (auto-grant
    // verified), "needs_user" (Manager manual-toggle fallback), or empty.
    std::string screen_recording;
};

std::string fresh_install_state_path(const std::string& root);
bool load_fresh_install_state(const std::string& root, FreshInstallState& state);
bool save_fresh_install_state(const std::string& root, const FreshInstallState& state,
                              std::string& error);
// Per-VM state (additional-VM installs must not clobber another VM's
// install state). Loading a VM with no per-VM file falls back to the
// legacy single-VM state file so existing installs keep working.
std::string fresh_install_state_path(const std::string& root, const std::string& vm_name);
bool load_fresh_install_state(const std::string& root, const std::string& vm_name,
                              FreshInstallState& state);
bool save_fresh_install_state(const std::string& root, const std::string& vm_name,
                              const FreshInstallState& state, std::string& error);
bool mark_imported_install(const std::string& root, std::string& error);

std::string fresh_install_ssh_key_path(const std::string& root);
// Load this VM's scoped guest SSH settings, backfilling them from
// this VM's own per-VM fresh-install state when an older GoldenGate
// finish never wrote guest-ssh-<vm>.conf. The legacy unscoped state
// and guest-ssh.conf are never used: they can belong to another VM.
bool load_or_backfill_guest_ssh_config(const std::string& root,
                                       const std::string& vm_name,
                                       GuestSshConfig& out);
std::string fresh_install_payload_dir(const std::string& root);
// Creates/reuses the host SSH key and writes the offline payload (settings,
// password, kcpassword, public key, guest scripts). Call only immediately
// before the Recovery offline step so the plaintext password copy exists for
// the shortest possible time. erase_fresh_install_payload() must follow.
bool prepare_fresh_install_payload(const std::string& root,
                                   const FreshInstallSettings& settings,
                                   std::string& payload_dir, std::string& error);
void erase_fresh_install_payload(const std::string& root);
std::string kcpassword_bytes(const std::string& password);

}  // namespace lsm::runtime
