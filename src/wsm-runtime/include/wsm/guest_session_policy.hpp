#pragma once
#include <string>
#include <vector>

namespace wsm::runtime {

// Host-side integration for src/wsm-guest/agent/wsm-session-policy.sh.
// The guest script owns auto-login/sleep/screen-lock changes. Passwords are
// prompted for only inside macOS (interactive SSH terminal); they are never
// accepted by the daemon API, argv, environment, settings, or logs here.
struct GuestSessionHostStatus {
    bool script_present = false;
    std::string script_path;
    bool ssh_target_configured = false;
    std::string ssh_target;
    int ssh_port = 2222;
    std::string remote_script_path = "~/.local/share/wsm/wsm-session-policy.sh";
    std::string manual_enable_command;
    std::string manual_disable_command;
};

std::string find_guest_session_script(const std::string& root);
GuestSessionHostStatus guest_session_host_status(const std::string& root, int ssh_port);
std::string guest_session_status_json(const GuestSessionHostStatus& status,
                                      bool guest_bridge_connected,
                                      long long vm_pid,
                                      const std::string& vm_state);
bool valid_guest_session_user(const std::string& user);

// SSH argv builders. Enable/disable intentionally allocate a terminal so
// sudo/account-password prompts stay in the guest session.
std::vector<std::string> guest_session_ssh_argv(const GuestSessionHostStatus& status,
                                                const std::string& command,
                                                const std::string& user,
                                                bool replace_existing,
                                                bool interactive);
std::vector<std::string> guest_session_mkdir_argv(const GuestSessionHostStatus& status);
std::vector<std::string> guest_session_scp_argv(const GuestSessionHostStatus& status);

} // namespace wsm::runtime
