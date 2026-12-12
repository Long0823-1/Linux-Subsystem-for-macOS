#pragma once
#include <string>

namespace lsm::runtime {

// Extracts the highest-resolution PNG chunk (ic10/ic09/ic08/ic07) from an Apple .icns file
// and writes a valid Windows .ico file (PNG-in-ICO format supported since Windows Vista).
bool convert_icns_to_ico(const std::string& icns_path, const std::string& ico_out_path);

// Adds an installed Mac app to the Start menu (top level) and the Desktop with its own icon and
// taskbar identity. The shortcuts run lsmlaunch.exe <bundle_id>, which wakes the runtime if needed.
bool create_app_start_menu_shortcut(const std::string& app_name,
                                    const std::string& bundle_id,
                                    const std::string& ico_path,
                                    std::string& out_lnk_path);

// Registers HKCU\Software\Classes file associations for .dmg, .pkg, and .app
// so double-clicking them in Windows Explorer invokes `lsm.exe open "%1"` (no admin required).
// Explicit per-app desktop shortcut (Manager context menu / CLI).
// Apps-sync and app launch never create shortcuts; this is only
// called on the user's individual request for one app.
bool create_app_desktop_shortcut(const std::string& app_name,
                                 const std::string& bundle_id,
                                 const std::string& icon_path,
                                 std::string& out_path,
                                 const std::string& vm_name = "");

// Removes the Start menu and Desktop shortcuts of an app. With a VM
// name, only that VM's shortcut (plus the pre-per-VM legacy file).
void remove_app_shortcuts(const std::string& app_name, const std::string& bundle_id,
                          const std::string& vm_name = "");

// Removes generated Mac-app .desktop shortcuts (identified by
// X-LSM-Bundle-ID) from the applications and Desktop folders. The LSM
// Manager shortcut is preserved. Returns how many files were removed.
int remove_generated_app_shortcuts();

bool register_windows_shell_associations(const std::string& lsm_exe_path, std::string& err);

// Creates (idempotently) the "Linux Subsystem for macOS" shortcut on the
// user's Linux desktop, opening the Manager. An isolated instance embeds
// its own root/VM/ports in the shortcut. An existing foreign file with the
// same name is never overwritten; a numbered name is used instead.
bool create_manager_desktop_shortcut(std::string& out_path, std::string& err);

} // namespace lsm::runtime
