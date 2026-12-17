#include "lsm/fresh_install.hpp"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
namespace lsm::runtime {
namespace {

bool all_of(const std::string& s, const char* extra) {
    if (s.empty()) return false;
    for (unsigned char c : s) {
        if (std::isalnum(c)) continue;
        bool ok = false;
        for (const char* p = extra; *p; ++p) if (c == static_cast<unsigned char>(*p)) ok = true;
        if (!ok) return false;
    }
    return true;
}
bool has_control(const std::string& s) {
    for (unsigned char c : s) if (c < 0x20 || c == 0x7f) return true;
    return false;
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
fs::path exe_dir() {
    char buf[4096]{};
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return fs::current_path();
    return fs::path(std::string(buf, static_cast<size_t>(n))).parent_path();
}
std::string env_or_empty(const char* name) {
    const char* v = std::getenv(name);
    return v && *v ? v : "";
}
bool write_file(const fs::path& p, const std::string& data, int mode) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f << data;
    f.close();
    ::chmod(p.c_str(), static_cast<mode_t>(mode));
    return static_cast<bool>(f);
}
std::string read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
int run_quiet(const std::vector<std::string>& argv) {
    pid_t pid = ::fork();
    if (pid < 0) return 127;
    if (pid == 0) {
        int dn = ::open("/dev/null", O_RDWR);
        if (dn >= 0) { ::dup2(dn, STDIN_FILENO); ::dup2(dn, STDOUT_FILENO); ::dup2(dn, STDERR_FILENO); }
        std::vector<char*> a;
        for (auto& s : argv) a.push_back(const_cast<char*>(s.c_str()));
        a.push_back(nullptr);
        ::execvp(a[0], a.data());
        ::_exit(127);
    }
    int st = 0;
    ::waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}
// Locate a guest asset in the installed share tree or a source checkout.
fs::path find_asset(const std::string& root, const std::string& rel) {
    std::vector<fs::path> bases;
    if (auto p = env_or_empty("LSM_FRESH_INSTALL_ASSET_DIR"); !p.empty()) bases.emplace_back(p);
    bases.push_back(exe_dir() / ".." / "share" / "lsm");
    bases.push_back(exe_dir() / ".." / "share" / "wsm");  // compat
    bases.push_back(fs::path(root) / "share" / "lsm");
    bases.push_back(fs::path(root) / "share" / "wsm");
    if (auto home = env_or_empty("HOME"); !home.empty()) {
        bases.push_back(fs::path(home) / ".local" / "share" / "lsm");
        bases.push_back(fs::path(home) / ".local" / "share" / "wsm");
    }
    bases.push_back(fs::path(root) / "src");
    bases.push_back(exe_dir() / ".." / ".." / "src");
    bases.push_back(fs::current_path() / "src");
    for (auto& b : bases) {
        std::error_code ec;
        auto p = fs::weakly_canonical(b / rel, ec);
        if (fs::is_regular_file(p, ec)) return p;
    }
    return {};
}
void secure_erase_file(const fs::path& p) {
    std::error_code ec;
    auto size = fs::file_size(p, ec);
    if (!ec && size > 0) {
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        std::string zeros(static_cast<size_t>(std::min<uintmax_t>(size, 65536)), '\0');
        for (uintmax_t left = size; left > 0;) {
            auto n = static_cast<size_t>(std::min<uintmax_t>(left, zeros.size()));
            f.write(zeros.data(), static_cast<std::streamsize>(n));
            left -= n;
        }
        f.flush();
    }
    fs::remove(p, ec);
}

}  // namespace

void FreshInstallSettings::wipe_password() {
    std::fill(password.begin(), password.end(), '\0');
    password.clear();
    password.shrink_to_fit();
}

bool validate_fresh_install_settings(const FreshInstallSettings& s, std::string& error) {
    auto fail = [&](const char* msg) { error = msg; return false; };
    if (s.username.size() < 1 || s.username.size() > 31 ||
        !(std::islower(static_cast<unsigned char>(s.username[0])) || s.username[0] == '_') ||
        !all_of(s.username, "_-"))
        return fail("Account name must be 1-31 characters: lowercase letters, digits, '-' or '_', starting with a letter or '_'.");
    for (const char* reserved : {"root", "admin", "daemon", "nobody", "loginwindow", "_mbsetupuser", "setup", "guest"})
        if (s.username == reserved) return fail("That account name is reserved by macOS; choose another.");
    if (s.display_name.empty() || s.display_name.size() > 64 || has_control(s.display_name))
        return fail("Display name must be 1-64 characters without control characters.");
    if (s.password.size() < 4 || s.password.size() > 128 || has_control(s.password))
        return fail("Password must be 4-128 characters without control characters or newlines.");
    // BCP-47-ish: ja, ja-JP, zh-Hans-CN, en-US, pt-BR, ca-ES-valencia, ...
    // Any world language is accepted; unlocalized ones fall back to English
    // in the guest (see lsm-offline-setup.sh), never to a failed install.
    if (s.language.size() < 2 || s.language.size() > 35 || !all_of(s.language, "-") ||
        !std::isalpha(static_cast<unsigned char>(s.language[0])) ||
        s.language.front() == '-' || s.language.back() == '-' ||
        s.language.find("--") != std::string::npos)
        return fail("Language must be a language tag such as ja-JP or en-US.");
    if (s.region.size() != 2 || !std::isupper(static_cast<unsigned char>(s.region[0])) ||
        !std::isupper(static_cast<unsigned char>(s.region[1])))
        return fail("Region must be a two-letter uppercase code such as JP or US.");
    if (s.keyboard.size() < 2 || s.keyboard.size() > 80 || !all_of(s.keyboard, "._-"))
        return fail("Keyboard must be a macOS input-source ID such as com.apple.keylayout.Japanese.");
    if (s.timezone.size() < 3 || s.timezone.size() > 64 || !all_of(s.timezone, "/_+-") ||
        s.timezone.find("..") != std::string::npos || s.timezone.front() == '/')
        return fail("Time zone must be an IANA name such as Asia/Tokyo.");
    std::error_code ec;
    fs::path zone = fs::path("/usr/share/zoneinfo") / s.timezone;
    if (fs::is_directory("/usr/share/zoneinfo", ec) && !fs::is_regular_file(zone, ec))
        return fail("Time zone is not a known IANA name on this host; check the spelling.");
    error.clear();
    return true;
}

namespace {
// Extract "key":"value" with JSON string unescaping. Returns false if absent.
bool json_string(const std::string& body, const std::string& key, std::string& out) {
    std::string needle = "\"" + key + "\"";
    size_t p = body.find(needle);
    if (p == std::string::npos) return false;
    p = body.find(':', p + needle.size());
    if (p == std::string::npos) return false;
    ++p;
    while (p < body.size() && std::isspace(static_cast<unsigned char>(body[p]))) ++p;
    if (p >= body.size() || body[p] != '"') return false;
    ++p;
    out.clear();
    for (; p < body.size(); ++p) {
        char c = body[p];
        if (c == '"') return true;
        if (c == '\\' && p + 1 < body.size()) {
            char e = body[++p];
            switch (e) {
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case '/': out += '/'; break;
                case '\\': out += '\\'; break;
                case '"': out += '"'; break;
                case 'u': {
                    if (p + 4 >= body.size()) return false;
                    unsigned cp = 0;
                    for (int i = 0; i < 4; ++i) {
                        char h = body[++p];
                        cp <<= 4;
                        if (h >= '0' && h <= '9') cp += static_cast<unsigned>(h - '0');
                        else if (h >= 'a' && h <= 'f') cp += static_cast<unsigned>(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') cp += static_cast<unsigned>(h - 'A' + 10);
                        else return false;
                    }
                    if (cp < 0x80) out += static_cast<char>(cp);
                    else if (cp < 0x800) {
                        out += static_cast<char>(0xC0 | (cp >> 6));
                        out += static_cast<char>(0x80 | (cp & 0x3F));
                    } else {
                        out += static_cast<char>(0xE0 | (cp >> 12));
                        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                        out += static_cast<char>(0x80 | (cp & 0x3F));
                    }
                    break;
                }
                default: return false;
            }
        } else out += c;
    }
    return false;
}
}  // namespace

bool parse_fresh_install_settings_json(const std::string& body,
                                       FreshInstallSettings& settings,
                                       std::string& error) {
    FreshInstallSettings s;  // defaults are input aids only; present fields win
    std::string v;
    if (json_string(body, "username", v)) s.username = v;
    if (json_string(body, "display_name", v)) s.display_name = v;
    if (json_string(body, "password", v)) s.password = v;
    if (json_string(body, "language", v) && !v.empty()) s.language = v;
    if (json_string(body, "region", v) && !v.empty()) s.region = v;
    if (json_string(body, "keyboard", v) && !v.empty()) s.keyboard = v;
    if (json_string(body, "timezone", v) && !v.empty()) s.timezone = v;
    if (s.display_name.empty()) s.display_name = s.username;
    if (!validate_fresh_install_settings(s, error)) { s.wipe_password(); return false; }
    settings = s;
    return true;
}

std::string fresh_install_settings_json(const FreshInstallSettings& s) {
    return "{\"username\":\"" + esc(s.username) + "\",\"display_name\":\"" + esc(s.display_name) +
           "\",\"language\":\"" + esc(s.language) + "\",\"region\":\"" + esc(s.region) +
           "\",\"keyboard\":\"" + esc(s.keyboard) + "\",\"timezone\":\"" + esc(s.timezone) + "\"}";
}

std::string fresh_install_state_path(const std::string& root) {
    return (fs::path(root) / "runtime" / "config" / "fresh-install.state").string();
}
std::string fresh_install_state_path(const std::string& root, const std::string& vm_name) {
    // VM names are validated before install; keep the file name safe
    // regardless so a stray name can never escape the config dir.
    std::string safe;
    for (char c : vm_name)
        safe += (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_')
                    ? c : '_';
    if (safe.empty()) return fresh_install_state_path(root);
    return (fs::path(root) / "runtime" / "config" /
            ("fresh-install-" + safe + ".state")).string();
}
std::string fresh_install_ssh_key_path(const std::string& root) {
    return (fs::path(root) / "runtime" / "config" / "guest" / "id_ed25519").string();
}
std::string fresh_install_payload_dir(const std::string& root) {
    return (fs::path(root) / "cache" / "tmp" / "lsm-payload").string();
}

namespace {
bool load_state_file(const std::string& path, FreshInstallState& state) {
    std::ifstream f(path);
    if (!f) return false;
    state = FreshInstallState{};
    std::string line;
    while (std::getline(f, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "origin") state.origin = v;
        else if (k == "phase") state.phase = v;
        else if (k == "username") state.settings.username = v;
        else if (k == "display_name") state.settings.display_name = v;
        else if (k == "language") state.settings.language = v;
        else if (k == "region") state.settings.region = v;
        else if (k == "keyboard") state.settings.keyboard = v;
        else if (k == "timezone") state.settings.timezone = v;
        else if (k == "last_error") state.last_error = v;
        else if (k == "os_kind") state.os_kind = v;
        else if (k == "stage_index") state.stage_index = std::atoi(v.c_str());
        else if (k == "stage_name") state.stage_name = v;
        else if (k == "current_activity") state.current_activity = v;
        else if (k == "resume_hint") state.resume_hint = v;
        else if (k == "started_at") state.started_at = std::atoll(v.c_str());
        else if (k == "stage_started_at") state.stage_started_at = std::atoll(v.c_str());
        else if (k == "screen_recording") state.screen_recording = v;
    }
    state.settings.password.clear();  // never persisted
    return !state.origin.empty();
}
bool save_state_file(const std::string& path, const FreshInstallState& state,
                     std::string& error) {
    // Non-secret fields only. Display name may contain '='; keep it last-line
    // safe by rejecting newlines at validation time.
    auto one_line = [](std::string v) {
        for (char& c : v) if (c == '\n' || c == '\r') c = ' ';
        return v;
    };
    std::ostringstream o;
    o << "origin=" << state.origin << "\nphase=" << state.phase
      << "\nusername=" << state.settings.username
      << "\ndisplay_name=" << state.settings.display_name
      << "\nlanguage=" << state.settings.language
      << "\nregion=" << state.settings.region
      << "\nkeyboard=" << state.settings.keyboard
      << "\ntimezone=" << state.settings.timezone
      << "\nlast_error=" << one_line(state.last_error)
      << "\nos_kind=" << state.os_kind
      << "\nstage_index=" << state.stage_index
      << "\nstage_name=" << one_line(state.stage_name)
      << "\ncurrent_activity=" << one_line(state.current_activity)
      << "\nresume_hint=" << one_line(state.resume_hint)
      << "\nstarted_at=" << state.started_at
      << "\nstage_started_at=" << state.stage_started_at
      << "\nscreen_recording=" << state.screen_recording << "\n";
    if (!write_file(path, o.str(), 0600)) {
        error = "could not write fresh-install state";
        return false;
    }
    return true;
}
}  // namespace

bool load_fresh_install_state(const std::string& root, FreshInstallState& state) {
    return load_state_file(fresh_install_state_path(root), state);
}
bool load_fresh_install_state(const std::string& root, const std::string& vm_name,
                              FreshInstallState& state) {
    if (load_state_file(fresh_install_state_path(root, vm_name), state)) return true;
    // Legacy single-VM installs only have the un-suffixed file.
    return load_state_file(fresh_install_state_path(root), state);
}
bool save_fresh_install_state(const std::string& root, const FreshInstallState& state,
                              std::string& error) {
    return save_state_file(fresh_install_state_path(root), state, error);
}
bool save_fresh_install_state(const std::string& root, const std::string& vm_name,
                              const FreshInstallState& state, std::string& error) {
    return save_state_file(fresh_install_state_path(root, vm_name), state, error);
}

bool load_or_backfill_guest_ssh_config(const std::string& root,
                                       const std::string& vm_name,
                                       GuestSshConfig& out) {
    if (load_guest_ssh_config(root, vm_name, out)) return true;
    // Per-VM state file only — load_fresh_install_state(root, vm)
    // falls back to the legacy single-VM file, which is exactly the
    // cross-VM attribution that must not happen here.
    FreshInstallState state;
    if (!load_state_file(fresh_install_state_path(root, vm_name), state))
        return false;
    const std::string& user = state.settings.username;
    if (state.origin != "fresh" || state.phase != "ready" || user.empty() ||
        user.size() > 64 ||
        user.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") !=
            std::string::npos)
        return false;
    std::string key = fresh_install_ssh_key_path(root);
    std::error_code ec;
    if (!fs::is_regular_file(key, ec)) return false;
    if (!save_guest_ssh_config(root, vm_name, user + "@127.0.0.1", key, user))
        return false;
    return load_guest_ssh_config(root, vm_name, out);
}

bool mark_imported_install(const std::string& root, std::string& error) {
    FreshInstallState state;
    if (load_fresh_install_state(root, state) && state.origin == "fresh" &&
        state.phase != "ready") {
        error = "a fresh install is in progress; not marking it imported";
        return false;
    }
    state.origin = "imported";
    state.phase = "manual";
    return save_fresh_install_state(root, state, error);
}

std::string kcpassword_bytes(const std::string& password) {
    static const unsigned char key[] = {0x7D, 0x89, 0x52, 0x23, 0xD2, 0xBC,
                                        0xDD, 0xEA, 0xA3, 0xB9, 0x1F};
    std::string b = password + '\0';
    while (b.size() % 12) b.push_back('\0');
    for (size_t i = 0; i < b.size(); ++i)
        b[i] = static_cast<char>(static_cast<unsigned char>(b[i]) ^ key[i % sizeof(key)]);
    return b;
}

bool prepare_fresh_install_payload(const std::string& root,
                                   const FreshInstallSettings& settings,
                                   std::string& payload_dir, std::string& error) {
    if (!validate_fresh_install_settings(settings, error)) return false;
    payload_dir = fresh_install_payload_dir(root);
    std::error_code ec;
    fs::remove_all(payload_dir, ec);
    fs::create_directories(payload_dir, ec);
    ::chmod(payload_dir.c_str(), 0700);

    // Host SSH key: made once, private half never leaves this machine.
    fs::path key = fresh_install_ssh_key_path(root);
    fs::create_directories(key.parent_path(), ec);
    ::chmod(key.parent_path().c_str(), 0700);
    if (!fs::exists(key) || !fs::exists(key.string() + ".pub")) {
        if (run_quiet({"ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-C",
                       "lsm-runtime", "-f", key.string()}) != 0) {
            error = "ssh-keygen is not available to create the LSM guest key";
            return false;
        }
    }
    ::chmod(key.c_str(), 0600);

    struct Asset { const char* rel; const char* name; bool required; };
    const Asset assets[] = {
        {"guest/lsm-offline-setup.sh", "lsm-offline-setup.sh", true},
        {"guest/lsm-offline-repair.sh", "lsm-offline-repair.sh", false},
        {"lsm-guest/provision/lsm-offline-repair.sh", "lsm-offline-repair.sh", false},
        {"lsm-guest/provision/lsm-offline-setup.sh", "lsm-offline-setup.sh", false},
        {"guest/lsm-session-policy.sh", "lsm-session-policy.sh", false},
        {"lsm-guest/agent/lsm-session-policy.sh", "lsm-session-policy.sh", false},
        {"guest/lsm-tcc-grant.sh", "lsm-tcc-grant.sh", false},
        {"lsm-guest/agent/lsm-tcc-grant.sh", "lsm-tcc-grant.sh", false},
        {"guest-agent/Info.plist", "Info.plist", false},
        {"lsm-guest-agent/Info.plist", "Info.plist", false},
        {"guest-agent/lsm.png", "lsm.png", false},
        {"manager/lsm.png", "lsm.png", false},
        {"guest-agent/lsm_guest_agent.m", "lsm_guest_agent.m", false},
        {"lsm-guest-agent/lsm_guest_agent.m", "lsm_guest_agent.m", false},
        {"guest-agent/com.lsm.guestagent.plist", "com.lsm.guestagent.plist", false},
        {"lsm-guest-agent/com.lsm.guestagent.plist", "com.lsm.guestagent.plist", false},
        {"guest-agent/install-in-guest-linux.sh", "install-in-guest-linux.sh", false},
        {"lsm-guest-agent/install-in-guest-linux.sh", "install-in-guest-linux.sh", false},
        {"guest-agent/lsm-guest-agent", "lsm-guest-agent", false},
        {"lsm-guest-agent/prebuilt/lsm-guest-agent", "lsm-guest-agent", false},
        {"guest-agent/lsm-guest-agent-legacy", "lsm-guest-agent-legacy", false},
        {"lsm-guest-agent/prebuilt/lsm-guest-agent-legacy", "lsm-guest-agent-legacy", false},
        {"guest/lsm-arm64-fixer.sh", "lsm-arm64-fixer.sh", false},
        {"lsm-guest/arm64/lsm-arm64-fixer.sh", "lsm-arm64-fixer.sh", false},
        {"guest-agent/lsm-arm64-launcher", "lsm-arm64-launcher", false},
        {"lsm-guest/arm64/prebuilt/lsm-arm64-launcher", "lsm-arm64-launcher", false},
        {"guest/lsm-arm64-preparer.py", "lsm-arm64-preparer.py", false},
        {"lsm-guest/arm64/lsm-arm64-preparer.py", "lsm-arm64-preparer.py", false},
        {"guest/lsm-arm64-watcher.py", "lsm-arm64-watcher.py", false},
        {"lsm-guest/arm64/lsm-arm64-watcher.py", "lsm-arm64-watcher.py", false},
        {"guest/lsm_arm64_common.py", "lsm_arm64_common.py", false},
        {"lsm-guest/arm64/lsm_arm64_common.py", "lsm_arm64_common.py", false},
        {"guest/install-arm64-preparer.sh", "install-arm64-preparer.sh", false},
        {"lsm-guest/arm64/install-arm64-preparer.sh", "install-arm64-preparer.sh", false},
        {"guest-agent/hao-embed-toolchain.tar.gz", "hao-embed-toolchain.tar.gz", false},
        {"lsm-guest/arm64/prebuilt/hao-embed-toolchain.tar.gz", "hao-embed-toolchain.tar.gz", false},
    };
    bool have_offline = false;
    for (auto& a : assets) {
        fs::path dst = fs::path(payload_dir) / a.name;
        if (fs::exists(dst)) continue;
        fs::path src = find_asset(root, a.rel);
        if (src.empty()) continue;
        if (fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec)) {
            ::chmod(dst.c_str(), 0755);
            if (std::string(a.name) == "lsm-offline-setup.sh") have_offline = true;
        }
    }
    if (!have_offline) {
        error = "lsm-offline-setup.sh was not found; reinstall LSM";
        erase_fresh_install_payload(root);
        return false;
    }

    std::ostringstream settings_out;
    settings_out << "username=" << settings.username
                 << "\ndisplay_name=" << settings.display_name
                 << "\nlanguage=" << settings.language
                 << "\nregion=" << settings.region
                 << "\nkeyboard=" << settings.keyboard
                 << "\ntimezone=" << settings.timezone << "\n";
    bool ok = write_file(fs::path(payload_dir) / "settings", settings_out.str(), 0600) &&
              write_file(fs::path(payload_dir) / "password", settings.password, 0600) &&
              write_file(fs::path(payload_dir) / "kcpassword",
                         kcpassword_bytes(settings.password), 0600) &&
              write_file(fs::path(payload_dir) / "authorized_keys",
                         read_file(key.string() + ".pub"), 0644);
    if (!ok) {
        error = "could not write the offline payload";
        erase_fresh_install_payload(root);
        return false;
    }
    return true;
}

void erase_fresh_install_payload(const std::string& root) {
    fs::path dir = fresh_install_payload_dir(root);
    for (const char* name : {"password", "kcpassword", "settings", "authorized_keys",
                             "lsm-offline-setup.sh", "lsm-session-policy.sh",
                             "lsm_guest_agent.m", "com.lsm.guestagent.plist",
                             "install-in-guest-linux.sh", "lsm-guest-agent",
                             "lsm-guest-agent-legacy", "lsm-arm64-fixer.sh",
                             "lsm-arm64-launcher", "lsm-arm64-preparer.py",
                             "lsm-arm64-watcher.py", "lsm_arm64_common.py",
                             "install-arm64-preparer.sh",
                             "hao-embed-toolchain.tar.gz",
                             "lsm-tcc-grant.sh", "Info.plist", "lsm.png"})
        secure_erase_file(dir / name);
    std::error_code ec;
    fs::remove_all(dir, ec);
}

}  // namespace lsm::runtime
