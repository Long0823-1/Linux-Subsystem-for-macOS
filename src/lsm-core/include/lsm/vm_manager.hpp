#pragma once
#include "lsm/paths.hpp"
#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace lsm::core {

enum class VmState {
    NotInstalled,
    Stopped,
    Starting,
    Booting,
    WaitingForGuest,
    Ready,
    Paused,
    Stopping,
    Crashed,
};


// reims-ctl embeds the graphics option ROM and writes it out as
// ReimsGraphics-<content-hash>.rom under prebuilt/ when it first
// starts a VM, so the file name changes whenever the ROM does. A
// hard-coded hash silently stops matching after a reims update and
// the direct-QEMU path then launches without romfile=. Resolve the
// newest hashed ROM instead, falling back to the unhashed name an
// install may carry before reims-ctl has ever run.
inline std::string resolve_reims_rom_path(const std::string& root) {
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(root) / "runtime" / "reims-ctl" / "prebuilt";
    std::error_code ec;
    fs::path best;
    fs::file_time_type best_time{};
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("ReimsGraphics-", 0) != 0 ||
            name.size() < 4 || name.substr(name.size() - 4) != ".rom")
            continue;
        std::error_code fec;
        if (!entry.is_regular_file(fec)) continue;
        const auto t = entry.last_write_time(fec);
        if (fec) continue;
        if (best.empty() || t > best_time ||
            (t == best_time && name > best.filename().string())) {
            best = entry.path();
            best_time = t;
        }
    }
    if (!best.empty()) return best.string();
    return (dir / "ReimsGraphics.rom").string();
}

struct VmConfig {
#ifdef _WIN32
    std::string name = "wsm-default";
#else
    std::string name = lsm::core::resolve_vm_name();
#endif
#ifdef _WIN32
    std::string qemu_binary = lsm::core::resolve_lsm_root() + "\\runtime\\reims-ctl\\qemu\\current\\bin\\qemu-system-x86_64.exe";
    std::string ovmf_code_path = lsm::core::resolve_lsm_root() + "\\runtime\\reims-ctl\\vms\\lsm-default\\OVMF_CODE.fd";
    std::string ovmf_vars_path = lsm::core::resolve_lsm_root() + "\\runtime\\reims-ctl\\vms\\lsm-default\\OVMF_VARS.fd";
    std::string opencore_disk = lsm::core::resolve_lsm_root() + "\\runtime\\reims-ctl\\vms\\lsm-default\\opencore.qcow2";
    std::string system_disk = lsm::core::resolve_lsm_root() + "\\runtime\\reims-ctl\\vms\\lsm-default\\disk.qcow2";
    std::string reims_rom_path = resolve_reims_rom_path(resolve_lsm_root());
    std::string shared_dir = lsm::core::resolve_lsm_root() + "\\fs";
    std::string log_dir = lsm::core::resolve_lsm_root() + "\\logs";
#else
    std::string qemu_binary = lsm::core::resolve_lsm_root() + "/runtime/reims-ctl/qemu/current/bin/qemu-system-x86_64";
    std::string ovmf_code_path = lsm::core::resolve_vm_dir(lsm::core::resolve_lsm_root()) + "/OVMF_CODE.fd";
    std::string ovmf_vars_path = lsm::core::resolve_vm_dir(lsm::core::resolve_lsm_root()) + "/OVMF_VARS.fd";
    std::string opencore_disk = lsm::core::resolve_vm_dir(lsm::core::resolve_lsm_root()) + "/opencore.qcow2";
    std::string system_disk = lsm::core::resolve_vm_dir(lsm::core::resolve_lsm_root()) + "/disk.qcow2";
    std::string reims_rom_path = resolve_reims_rom_path(resolve_lsm_root());
    std::string shared_dir = lsm::core::resolve_lsm_root() + "/fs";
    std::string log_dir = lsm::core::resolve_lsm_root() + "/logs";
    std::string qmp_socket = lsm::core::resolve_vm_dir(lsm::core::resolve_lsm_root()) + "/qmp.sock";
    std::string display_backend = "none"; // none, gtk, sdl, vnc
    std::string audio_backend = "none";   // none, pa, pipewire, alsa, sdl
    bool enable_kvm = true;
    bool allow_missing_opencore = false;
#endif

    uint32_t vcpus = 6;
    uint32_t ram_mb = 5120;
    uint32_t display_width = 1920;
    uint32_t display_height = 1080;
    // Guest resolution follows the reims-vgpu window (its own SDL
    // window under -display none; resolution= is only the size it
    // opens at / the headless mode). Default on; an explicit fixed
    // guest-resolution choice turns it off (LSM_AUTO_RESOLUTION=0).
    bool display_auto_resolution = true;
    bool headless = true;
    bool enable_reims_vgpu = true;
    // Legacy guests (vm.toml os profile, docs/LEGACY_MACOS.md):
    // pre-Big Sur has no virtio-net driver (e1000-82545em instead)
    // and Catalina/Mojave/El Capitan need EHCI (xHCI input dead).
    std::string nic_model = "virtio-net-pci";
    std::string usb_controller = "xhci";  // xhci | ehci
    bool enable_whpx = true;

    uint16_t qmp_port = 4444;
#ifdef _WIN32
    uint16_t agent_port = 4445;
    uint16_t ssh_forward_port = 2222;
#else
    uint16_t agent_port = lsm::core::resolve_agent_port();
    uint16_t ssh_forward_port = lsm::core::resolve_ssh_port();
#endif
    std::string smc_osk = "ourhardworkbythesewordsguardedpleasedontsteal(c)AppleComputerInc";
};

struct VmStatus {
    VmState state = VmState::Stopped;
    uint32_t pid = 0;
    uint32_t last_exit_code = 0;
    uint64_t uptime_ms = 0;
    bool qmp_reachable = false;
    std::string last_error;
    std::string qemu_log_path;
    std::string qemu_cmdline;
};

class VmManager {
public:
    VmManager() = default;
    ~VmManager();

    VmManager(const VmManager&) = delete;
    VmManager& operator=(const VmManager&) = delete;

    std::string build_qemu_command(const VmConfig& cfg) const;
#ifndef _WIN32
    std::vector<std::string> build_qemu_argv(const VmConfig& cfg) const;
#endif

    bool start(const VmConfig& cfg, std::string& err);
    bool stop_graceful(uint32_t timeout_ms = 10000);
    bool force_terminate();
    bool save_snapshot(const std::string& tag, std::string& err);
    bool load_snapshot(const std::string& tag, std::string& err);
    bool send_qmp_command(const std::string& json_cmd, std::string& response) const;

    // Reads last N lines of captured QEMU stdout/stderr log
    std::string read_qemu_log_tail(size_t max_lines = 40) const;

    VmStatus status(bool guest_agent_connected = false) const;

private:
    VmConfig config_{};
    VmState state_ = VmState::Stopped;
    void* process_handle_ = nullptr;
    void* log_file_handle_ = nullptr;
    uint32_t pid_ = 0;
    uint32_t last_exit_code_ = 0;
    uint64_t start_tick_ms_ = 0;
    std::string last_error_;
    std::string last_cmdline_;
    std::string qemu_log_path_;
};

} // namespace lsm::core
