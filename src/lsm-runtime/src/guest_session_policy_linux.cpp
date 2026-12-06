#include "lsm/guest_session_policy.hpp"
#include <cstdlib>
#include <filesystem>
#include <unistd.h>

namespace fs = std::filesystem;
namespace lsm::runtime {
namespace {
fs::path exe_dir() {
    char buf[4096]{};
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return fs::current_path();
    return fs::path(std::string(buf, static_cast<size_t>(n))).parent_path();
}
std::string esc(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') o += '\\';
        if (c == '\n') o += "\\n";
        else if (c == '\r') o += "\\r";
        else if (c == '\t') o += "\\t";
        else o += c;
    }
    return o;
}
std::string env_or_empty(const char* name) {
    const char* v = std::getenv(name);
    return v && *v ? v : "";
}
} // namespace

bool valid_guest_session_user(const std::string& user) {
    if (user.empty() || user == "root" || user == "loginwindow" || user == "_mbsetupuser")
        return false;
    for (unsigned char c : user) {
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

std::string find_guest_session_script(const std::string& root) {
    std::vector<fs::path> candidates;
    if (auto p = env_or_empty("LSM_GUEST_SESSION_SCRIPT"); !p.empty()) candidates.emplace_back(p);
    candidates.push_back(exe_dir() / ".." / "share" / "lsm" / "guest" / "lsm-session-policy.sh");
    candidates.push_back(fs::path(root) / "share" / "lsm" / "guest" / "lsm-session-policy.sh");
    candidates.push_back(exe_dir() / ".." / "share" / "wsm" / "guest" / "lsm-session-policy.sh");  // compat
    candidates.push_back(fs::path(root) / "share" / "wsm" / "guest" / "lsm-session-policy.sh");  // compat
    candidates.push_back(fs::path(root) / "guest" / "lsm-session-policy.sh");
    candidates.push_back(fs::path(root) / "src" / "lsm-guest" / "agent" / "lsm-session-policy.sh");
    candidates.push_back(exe_dir() / ".." / ".." / "src" / "lsm-guest" / "agent" / "lsm-session-policy.sh");
    candidates.push_back(fs::current_path() / "src" / "lsm-guest" / "agent" / "lsm-session-policy.sh");
    if (auto home = env_or_empty("HOME"); !home.empty()) {
        candidates.push_back(fs::path(home) / ".local" / "share" / "lsm" / "guest" / "lsm-session-policy.sh");
        candidates.push_back(fs::path(home) / ".local" / "share" / "wsm" / "guest" / "lsm-session-policy.sh");  // compat
    }
    for (auto& p : candidates) {
        std::error_code ec;
        auto n = fs::weakly_canonical(p, ec);
        if (fs::is_regular_file(n, ec)) return n.string();
    }
    return {};
}

GuestSessionHostStatus guest_session_host_status(const std::string& root, int ssh_port) {
    GuestSessionHostStatus s;
    s.script_path = find_guest_session_script(root);
    s.script_present = !s.script_path.empty();
    s.ssh_target = env_or_empty("LSM_GUEST_SSH_TARGET");
    s.ssh_target_configured = !s.ssh_target.empty();
    s.ssh_port = ssh_port > 0 ? ssh_port : 2222;
    s.manual_enable_command = "lsm guest-session enable";
    s.manual_disable_command = "lsm guest-session disable";
    return s;
}

std::string guest_session_status_json(const GuestSessionHostStatus& s,
                                      bool guest_bridge_connected,
                                      long long vm_pid,
                                      const std::string& vm_state) {
    return std::string("{\"ok\":true") +
        ",\"script_present\":" + (s.script_present ? "true" : "false") +
        ",\"script_path\":\"" + esc(s.script_path) + "\"" +
        ",\"remote_script_path\":\"" + esc(s.remote_script_path) + "\"" +
        ",\"ssh_target_configured\":" + (s.ssh_target_configured ? "true" : "false") +
        ",\"ssh_target\":\"" + esc(s.ssh_target) + "\"" +
        ",\"ssh_port\":" + std::to_string(s.ssh_port) +
        ",\"guest_bridge_connected\":" + (guest_bridge_connected ? "true" : "false") +
        ",\"vm_pid\":" + std::to_string(vm_pid) +
        ",\"vm_state\":\"" + esc(vm_state) + "\"" +
        ",\"guest_contacted\":false" +
        ",\"password_via_api\":false" +
        ",\"manual_enable_command\":\"" + esc(s.manual_enable_command) + "\"" +
        ",\"manual_disable_command\":\"" + esc(s.manual_disable_command) + "\"" +
        ",\"note\":\"Enable/disable run interactively inside macOS; the account password is never accepted by this API.\"}";
}

namespace {
std::vector<std::string> ssh_base(const GuestSessionHostStatus& s, bool interactive) {
    std::vector<std::string> a = {"ssh"};
    if (interactive) a.push_back("-tt");
    else {
        a.push_back("-o"); a.push_back("BatchMode=yes");
    }
    a.push_back("-o"); a.push_back("ConnectTimeout=5");
    a.push_back("-p"); a.push_back(std::to_string(s.ssh_port));
    if (auto key = env_or_empty("LSM_GUEST_SSH_KEY"); !key.empty()) {
        a.push_back("-i"); a.push_back(key);
    }
    a.push_back(s.ssh_target);
    return a;
}
} // namespace

std::vector<std::string> guest_session_ssh_argv(const GuestSessionHostStatus& s,
                                                const std::string& command,
                                                const std::string& user,
                                                bool replace_existing,
                                                bool interactive) {
    auto a = ssh_base(s, interactive);
    std::string remote = "sh ~/.local/share/lsm/lsm-session-policy.sh " + command;
    if (!user.empty()) remote += " --user " + user; // validated by caller
    if (replace_existing) remote += " --replace-existing";
    a.push_back(remote);
    return a;
}
std::vector<std::string> guest_session_mkdir_argv(const GuestSessionHostStatus& s) {
    auto a = ssh_base(s, false);
    a.push_back("mkdir -p ~/.local/share/lsm");
    return a;
}
std::vector<std::string> guest_session_scp_argv(const GuestSessionHostStatus& s) {
    std::vector<std::string> a = {"scp", "-o", "BatchMode=yes", "-o", "ConnectTimeout=5",
                                  "-P", std::to_string(s.ssh_port)};
    if (auto key = env_or_empty("LSM_GUEST_SSH_KEY"); !key.empty()) {
        a.push_back("-i"); a.push_back(key);
    }
    a.push_back(s.script_path);
    a.push_back(s.ssh_target + ":.local/share/lsm/lsm-session-policy.sh");
    return a;
}

} // namespace lsm::runtime
