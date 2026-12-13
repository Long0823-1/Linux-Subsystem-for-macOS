#pragma once
// Recover the graphical-session environment for processes that were
// started outside it (SSH, a detached daemon, a systemd user service).
//
// This matters for pkexec in particular: without DISPLAY it does not
// ask the desktop polkit agent at all and falls back to a textual
// agent on /dev/tty, which a daemon does not have ("Error creating
// textual authentication agent: Error opening current controlling
// terminal").  The values are rediscovered from the per-user runtime
// directory and the X11 socket directory, and stale values (left over
// from a previous login, e.g. an xauth file that no longer exists)
// are replaced rather than trusted.
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <string>
#include <unistd.h>
#include <vector>

namespace lsm::runtime {

inline bool graphical_env_exists(const std::filesystem::path& p) {
    std::error_code ec;
    return !p.empty() && std::filesystem::exists(p, ec);
}

// Local X11 display number from a DISPLAY value (":0", ":0.0",
// "unix:0"); -1 for remote/abstract/unparseable values, which are
// left alone.
inline int graphical_display_number(const std::string& display) {
    auto colon = display.rfind(':');
    if (colon == std::string::npos) return -1;
    std::string host = display.substr(0, colon);
    if (!host.empty() && host != "unix" && host != "localhost") return -1;
    std::string rest = display.substr(colon + 1);
    if (rest.empty()) return -1;
    size_t i = 0;
    while (i < rest.size() && rest[i] >= '0' && rest[i] <= '9') ++i;
    if (i == 0) return -1;
    if (i < rest.size() && rest[i] != '.') return -1;
    try { return std::stoi(rest.substr(0, i)); } catch (...) { return -1; }
}

inline bool graphical_dbus_address_live(const std::string& address) {
    const std::string key = "unix:path=";
    auto p = address.find(key);
    if (p == std::string::npos) return !address.empty(); // abstract etc: trust it
    std::string path = address.substr(p + key.size());
    auto comma = path.find(',');
    if (comma != std::string::npos) path = path.substr(0, comma);
    return graphical_env_exists(path);
}

// Compute the environment updates needed to reach the graphical
// session.  `current` is the process environment (only the keys
// above are consulted); directories are parameters for testing.
inline std::map<std::string, std::string> graphical_session_env_updates(
        const std::map<std::string, std::string>& current,
        const std::filesystem::path& runtime_dir,
        const std::filesystem::path& x11_socket_dir,
        const std::filesystem::path& home_dir) {
    namespace fs = std::filesystem;
    std::map<std::string, std::string> out;
    auto get = [&](const char* k) {
        auto it = current.find(k);
        return it == current.end() ? std::string() : it->second;
    };
    if (!graphical_env_exists(runtime_dir)) return out;

    if (!graphical_env_exists(get("XDG_RUNTIME_DIR")))
        out["XDG_RUNTIME_DIR"] = runtime_dir.string();

    fs::path bus = runtime_dir / "bus";
    if (graphical_env_exists(bus) && !graphical_dbus_address_live(get("DBUS_SESSION_BUS_ADDRESS")))
        out["DBUS_SESSION_BUS_ADDRESS"] = "unix:path=" + bus.string();

    std::string display = get("DISPLAY");
    int number = graphical_display_number(display);
    bool display_live = !display.empty() &&
        (number < 0 || graphical_env_exists(x11_socket_dir / ("X" + std::to_string(number))));
    if (!display_live) {
        std::vector<int> numbers;
        std::error_code ec;
        for (auto& e : fs::directory_iterator(x11_socket_dir, ec)) {
            std::string n = e.path().filename().string();
            if (n.size() > 1 && n[0] == 'X' &&
                n.find_first_not_of("0123456789", 1) == std::string::npos) {
                try { numbers.push_back(std::stoi(n.substr(1))); } catch (...) {}
            }
        }
        if (!numbers.empty()) {
            std::sort(numbers.begin(), numbers.end());
            out["DISPLAY"] = ":" + std::to_string(numbers.front());
        }
    }

    std::string wayland = get("WAYLAND_DISPLAY");
    fs::path wayland_path = wayland.empty() ? fs::path()
        : (fs::path(wayland).is_absolute() ? fs::path(wayland) : runtime_dir / wayland);
    if (!graphical_env_exists(wayland_path)) {
        std::vector<std::string> sockets;
        std::error_code ec;
        for (auto& e : fs::directory_iterator(runtime_dir, ec)) {
            std::string n = e.path().filename().string();
            if (n.rfind("wayland-", 0) == 0 && n.find(".lock") == std::string::npos)
                sockets.push_back(n);
        }
        if (!sockets.empty()) {
            std::sort(sockets.begin(), sockets.end());
            out["WAYLAND_DISPLAY"] = sockets.front();
        }
    }

    if (!graphical_env_exists(get("XAUTHORITY"))) {
        fs::path newest;
        fs::file_time_type newest_time{};
        std::error_code ec;
        for (auto& e : fs::directory_iterator(runtime_dir, ec)) {
            std::string n = e.path().filename().string();
            if (n.rfind("xauth_", 0) != 0) continue;
            std::error_code tec;
            auto t = fs::last_write_time(e.path(), tec);
            if (!tec && (newest.empty() || t > newest_time)) {
                newest = e.path();
                newest_time = t;
            }
        }
        if (newest.empty() && graphical_env_exists(home_dir / ".Xauthority"))
            newest = home_dir / ".Xauthority";
        if (!newest.empty()) out["XAUTHORITY"] = newest.string();
    }
    return out;
}

// Apply the recovery to this process environment.  Safe to call
// repeatedly (e.g. right before pkexec, long after daemon start and
// possibly after a re-login changed the xauth file).
inline void recover_graphical_session_env() {
    static const char* keys[] = {"XDG_RUNTIME_DIR", "DBUS_SESSION_BUS_ADDRESS",
                                 "DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY"};
    std::map<std::string, std::string> current;
    for (auto* k : keys) if (const char* v = std::getenv(k)) current[k] = v;
    std::filesystem::path runtime = "/run/user/" + std::to_string(::getuid());
    const char* home = std::getenv("HOME");
    auto updates = graphical_session_env_updates(
        current, runtime, "/tmp/.X11-unix", home ? home : "");
    for (auto& [k, v] : updates) ::setenv(k.c_str(), v.c_str(), 1);
}


// Graphical sudo askpass program, if one is installed.  Used when
// pkexec cannot reach the desktop polkit agent from a detached
// process (see usb_permission_argv_candidates).
inline std::string find_graphical_askpass() {
    if (const char* env = std::getenv("SUDO_ASKPASS");
        env && ::access(env, X_OK) == 0) return env;
    static const char* candidates[] = {
        "/usr/bin/ksshaskpass", "/usr/bin/ssh-askpass",
        "/usr/lib/ssh/ssh-askpass", "/usr/libexec/ssh-askpass",
        "/usr/bin/lxqt-openssh-askpass", "/usr/bin/gnome-ssh-askpass",
        "/usr/bin/x11-ssh-askpass",
    };
    for (auto* c : candidates) if (::access(c, X_OK) == 0) return c;
    return {};
}

} // namespace lsm::runtime
