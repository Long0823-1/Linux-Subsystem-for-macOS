#pragma once
#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#include <filesystem>
#include <fstream>
#include <string>

namespace lsm::core {

// Portable, machine-agnostic LSM path resolver.
// Priority:
//   1. %LSM_ROOT% environment variable (if set)
//   2. %LOCALAPPDATA%\LSM\root.txt (user-selected storage folder in LSM Manager)
//   3. Directory containing the executable if it contains a `runtime` or `ui` sibling
//   4. %LOCALAPPDATA%\LSM (universal default on any Windows 10/11 PC)
inline std::string resolve_lsm_root() {
    namespace fs = std::filesystem;

    // 1. Environment variable override
    char env_buf[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableA("LSM_ROOT", env_buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        return std::string(env_buf, n);
    }

    // 2. Persistent user-chosen storage path (%LOCALAPPDATA%\LSM\root.txt)
    char local_app[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathA(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local_app))) {
        fs::path cfg = fs::path(local_app) / "LSM" / "root.txt";
        if (fs::exists(cfg)) {
            std::ifstream f(cfg);
            std::string line;
            if (std::getline(f, line) && !line.empty()) {
                while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) line.pop_back();
                if (!line.empty()) return line;
            }
        }
    }

    // 3. Portable layout relative to exe (e.g. <root>\bin\lsmd.exe or <root>\build\native\bin\lsmd.exe)
    char exe_buf[MAX_PATH] = {};
    if (GetModuleFileNameA(nullptr, exe_buf, MAX_PATH) > 0) {
        fs::path p = fs::path(exe_buf).parent_path();
        for (int up = 0; up < 4; ++up) {
            if (fs::exists(p / "src" / "lsm-manager") || fs::exists(p / "ui")) {
                return p.string();
            }
            if (!p.has_parent_path() || p == p.parent_path()) break;
            p = p.parent_path();
        }
    }

    // 4. Universal fallback: %LOCALAPPDATA%\LSM
    if (local_app[0] != '\0') {
        return (fs::path(local_app) / "LSM").string();
    }
    return "C:\\LSM";
}

inline bool save_lsm_root(const std::string& new_root) {
    namespace fs = std::filesystem;
    char local_app[MAX_PATH] = {};
    if (FAILED(SHGetFolderPathA(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local_app))) return false;
    fs::path dir = fs::path(local_app) / "LSM";
    std::error_code ec;
    fs::create_directories(dir, ec);
    std::ofstream f(dir / "root.txt", std::ios::trunc);
    if (!f) return false;
    f << new_root << "\n";
    return true;
}

// Auto-tunes guest vCPUs & RAM dynamically for ANY host PC (8 GB / 16 GB / 32 GB / 64 GB+)
inline void compute_recommended_guest_resources(uint32_t& out_vcpus, uint32_t& out_ram_mb) {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    uint32_t threads = si.dwNumberOfProcessors;
    out_vcpus = (threads >= 12) ? 6 : (threads >= 8 ? 4 : (threads >= 4 ? 2 : 2));

    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    uint64_t total_mb = 8192;
    if (GlobalMemoryStatusEx(&ms)) {
        total_mb = ms.ullTotalPhys / (1024ULL * 1024ULL);
    }
    // Use ~33% of host RAM, clamped to [4096 MB, 12288 MB] so Windows never swap-thrashes
    uint64_t target = (total_mb / 3ULL / 1024ULL) * 1024ULL;
    if (target < 4096) target = 4096;
    if (target > 12288) target = 12288;
    out_ram_mb = static_cast<uint32_t>(target);
}

} // namespace lsm::core

#else
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <limits.h>
#include <sys/vfs.h>

namespace lsm::core {
inline std::string linux_home_dir() {
    if (const char* h = std::getenv("HOME"); h && *h) return h;
    return "/tmp";
}
inline std::string linux_xdg_dir(const char* env_name, const char* fallback_suffix) {
    if (const char* v = std::getenv(env_name); v && *v) return v;
    return (std::filesystem::path(linux_home_dir()) / fallback_suffix).string();
}
// LSM_* environment names are primary; WSM_* remain as compatibility
// aliases so existing installs/scripts keep working.
inline const char* env_alias(const char* lsm_name, const char* legacy_name) {
    if (const char* v = std::getenv(lsm_name); v && *v) return v;
    return std::getenv(legacy_name);
}
// Isolation overrides for running a second LSM instance (verification,
// development) beside the default one without touching its VM or ports.
// Invalid values fall back to the defaults rather than reaching reims-ctl.
inline std::string default_vm_name() {
    namespace fs = std::filesystem;
    // Preserve an existing pre-rename VM; new installs use lsm-default.
    for (const char* root_name : {"lsm", "wsm"}) {  // wsm: pre-rename root (compat)
        fs::path vms = fs::path(linux_xdg_dir("XDG_DATA_HOME", ".local/share")) /
                       root_name / "runtime" / "reims-ctl" / "vms";
        std::error_code ec;
        if (fs::exists(vms / "lsm-default" / "disk.qcow2", ec)) return "lsm-default";
        if (fs::exists(vms / "wsm-default" / "disk.qcow2", ec)) return "wsm-default";
    }
    return "lsm-default";
}
inline std::string resolve_vm_name() {
    const char* v = env_alias("LSM_VM_NAME", "WSM_VM_NAME");
    if (!v || !*v) return default_vm_name();
    std::string s = v;
    if (s.size() > 63 || s.front() == '-' || s.front() == '.') return default_vm_name();
    for (unsigned char c : s)
        if (!(std::isalnum(c) || c == '-' || c == '_' || c == '.')) return default_vm_name();
    if (s.find("..") != std::string::npos) return default_vm_name();
    return s;
}
inline uint16_t resolve_env_port(const char* name, uint16_t fallback) {
    std::string lsm_name = std::string("LSM") + (name + 3);
    const char* v = env_alias(lsm_name.c_str(), name);
    if (!v || !*v) return fallback;
    char* end = nullptr;
    long p = std::strtol(v, &end, 10);
    if (!end || *end || p < 1024 || p > 65535) return fallback;
    return static_cast<uint16_t>(p);
}
inline uint16_t resolve_ssh_port() { return resolve_env_port("LSM_SSH_PORT", 2222); }
inline uint16_t resolve_agent_port() { return resolve_env_port("LSM_AGENT_PORT", 4445); }
inline uint16_t resolve_manager_port() { return resolve_env_port("LSM_MANAGER_PORT", 17421); }
inline uint16_t resolve_webdav_port() { return resolve_env_port("LSM_WEBDAV_PORT", 17422); }
inline std::string resolve_vm_dir(const std::string& root) {
    return (std::filesystem::path(root) / "runtime" / "reims-ctl" / "vms" /
            resolve_vm_name()).string();
}
inline std::string resolve_lsm_root() {
    namespace fs = std::filesystem;
    if (const char* v = env_alias("LSM_ROOT", "WSM_ROOT"); v && *v) return v;
    for (const char* cfg_name : {"lsm", "wsm"}) {  // wsm: pre-rename config (compat)
        fs::path cfg = fs::path(linux_xdg_dir("XDG_CONFIG_HOME", ".config")) / cfg_name / "root.txt";
        std::ifstream f(cfg); std::string line;
        if (std::getline(f, line)) {
            while (!line.empty() && (line.back()=='\r'||line.back()=='\n'||line.back()==' ')) line.pop_back();
            if (!line.empty()) return line;
        }
    }
    char exe[PATH_MAX]{}; ssize_t n = ::readlink("/proc/self/exe", exe, sizeof(exe)-1);
    if (n > 0) {
        fs::path p = fs::path(std::string(exe, static_cast<size_t>(n))).parent_path();
        for (int up=0; up<5; ++up) {
            if (fs::exists(p/"src"/"lsm-manager") || fs::exists(p/"ui")) return p.string();
            if (!p.has_parent_path() || p==p.parent_path()) break;
            p=p.parent_path();
        }
    }
    fs::path data = fs::path(linux_xdg_dir("XDG_DATA_HOME", ".local/share"));
    // The default root must never land on tmpfs/ramfs (e.g. an
    // XDG_DATA_HOME under /tmp): too small for a VM and wiped on reboot.
    // An explicitly chosen root (env / root.txt above) is honoured and
    // warned about in the Manager instead of silently overridden.
    auto on_tmpfs = [](const fs::path& path) {
        fs::path probe = path; std::error_code ec;
        while (!fs::is_directory(probe, ec)) {
            if (!probe.has_parent_path() || probe.parent_path() == probe) return false;
            probe = probe.parent_path();
        }
        struct statfs sfs {};
        if (::statfs(probe.c_str(), &sfs) != 0) return false;
        unsigned long t = static_cast<unsigned long>(sfs.f_type);
        return t == 0x01021994UL || t == 0x858458f6UL;  // tmpfs / ramfs
    };
    if (on_tmpfs(data)) {
        fs::path home_data = fs::path(linux_home_dir()) / ".local" / "share";
        if (!on_tmpfs(home_data)) data = home_data;
    }
    std::error_code ec;
    if (fs::exists(data / "lsm", ec)) return (data / "lsm").string();
    if (fs::exists(data / "wsm", ec)) return (data / "wsm").string();
    return (data / "lsm").string();
}
inline bool save_lsm_root(const std::string& new_root) {
    namespace fs = std::filesystem; std::error_code ec;
    fs::path dir = fs::path(linux_xdg_dir("XDG_CONFIG_HOME", ".config")) / "lsm";
    fs::create_directories(dir, ec);
    fs::path file = dir / "root.txt";
    std::string old_root;
    { std::ifstream in(file); std::getline(in, old_root); }
    if (!old_root.empty() && old_root != new_root && !fs::exists(dir / "root.txt.bak", ec))
        fs::copy_file(file, dir / "root.txt.bak", ec);
    fs::path tmp = file; tmp += ".tmp-lsm";
    { std::ofstream f(tmp, std::ios::trunc); if (!f) return false;
      f << new_root << "\n"; if (!f) { fs::remove(tmp, ec); return false; } }
    fs::rename(tmp, file, ec);
    return !ec;
}
inline void compute_recommended_guest_resources(uint32_t& out_vcpus, uint32_t& out_ram_mb) {
    unsigned threads = std::thread::hardware_concurrency(); if (!threads) threads=4;
    out_vcpus = threads>=12?6:(threads>=8?4:2);
    uint64_t total_mb=8192; std::ifstream f("/proc/meminfo"); std::string k; uint64_t kb=0; std::string unit;
    while (f>>k>>kb>>unit) if (k=="MemTotal:") { total_mb=kb/1024; break; }
    uint64_t target=(total_mb/3/1024)*1024; if(target<4096)target=4096; if(target>12288)target=12288;
    out_ram_mb=static_cast<uint32_t>(target);
}
} // namespace lsm::core
#endif
