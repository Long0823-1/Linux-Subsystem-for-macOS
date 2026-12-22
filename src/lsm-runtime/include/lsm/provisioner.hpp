#pragma once
// Automated, invisible macOS provisioning for LSM.
//
// Apple offers no unattended install for non-Apple hardware, so the provisioner drives macOS
// Recovery itself over QMP (keyboard + screendump) inside a runtime whose window is parked
// off-screen. The user only ever sees the setup wizard's progress.
//
// Install target selection is by device identity, never by path guessing: the system disk is
// erased by identifier with a fixed volume name, and `installer`/`startosinstall` only run
// after `diskutil info` confirms that name is a mounted, writable volume. (Guessing
// /Volumes/Untitled is what made the old script install "at base path /" and fail with
// "can't create the folder //Install.XXXX".)
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "lsm/fresh_install.hpp"
#include "lsm/setup_options.hpp"
#ifndef _WIN32
#include "lsm/paths.hpp"
#endif

namespace lsm::runtime {

enum class ProvState {
    Idle, Preparing, Downloading, CreatingRuntime, BootingRecovery, PreparingDisk,
    CopyingInstaller, Installing, FirstBoot, Finishing, Ready, Failed
};

struct ProvSnapshot {
    ProvState state = ProvState::Idle;
    double percent = 0;  // legacy field; -1 = indeterminate (no fabricated %)
    std::string title, detail, error;
    // Stage progress: 1 preflight, 2 download, 3 vm-create,
    // 4 installer-prep, 5 macos-install, 6 offline-provisioning,
    // 7 first-boot, 8 desktop-check, 9 guest-sync, 10 done.
    std::string stage = "preflight";
    int stage_index = 1;
    int stage_count = 10;
    double stage_percent = -1;  // -1 = indeterminate within the stage
    uint64_t bytes_done = 0;    // measured bytes (download/disk), 0 = n/a
    uint64_t bytes_total = 0;   // measured total for the stage, 0 = unknown
    std::string os_kind = "tahoe";
    std::string resume_hint;    // set on failure, kept until next job
    // Install-time QEMU window: shown on the desktop with physical
    // input locked out (automation drives QMP); both clear on
    // ready/failed so normal display_mode resumes.
    bool input_locked = false;
    bool qemu_visible = false;
    int64_t started_epoch = 0;
    int64_t stage_started_epoch = 0;
    bool resumable = false;
    bool runtime_repairing = false;
    std::string runtime_repair_detail;
    std::string runtime_repair_error;
};

struct ProvPlan {
    bool reuse_installer = false;
    bool whpx_ready = false;
    std::string installer_path, macos_name = "macOS Tahoe";
    uint64_t download_bytes = 0, disk_needed_bytes = 0, free_bytes = 0;
    std::string drive;
    std::string drive_kind;                  // "nvme", "ssd", "hdd", "usb" or "" (unknown)
    std::string fast_drive, fast_drive_kind;  // a faster drive with room for setup, if the chosen one is slow
    uint64_t fast_drive_free = 0;
    int minutes = 45;
};

// OpenCore picker detection from a screendump (RGB, w*h*3): the picker
// is almost entirely black (lit fraction < 5%) with a large neutral-gray
// selection rectangle in the centre band; cx receives the selection
// centroid as a fraction of the width (macOS entry, leftmost, sits at
// cx < 0.46; Recovery one step right at cx >= 0.46). Implemented in
// provisioner_linux.cpp; shared by the Recovery-entry picker selection
// and the post-repair restart wait.
bool picker_selection_centroid_from_pixels(const std::vector<uint8_t>& rgb,
                                           int w, int h, double& cx);

class Provisioner {
public:
    explicit Provisioner(std::string lsm_root);
    ~Provisioner();

    ProvPlan plan() const;                        // discovery: reusable installers, space, sizes
    bool begin(bool license_accepted, std::string& err);
    // Fresh install with user-chosen account/locale settings. Validated
    // before any download/install starts; password held in memory only.
    bool begin(bool license_accepted, FreshInstallSettings settings, std::string& err);
    bool begin(bool license_accepted, FreshInstallSettings settings,
               CsrOptions csr, std::string& err);
    // Install an additional Tahoe VM beside the existing ones. The
    // target VM must not exist yet; existing VMs are never touched.
    // ssh_port 0 keeps the configured port (caller allocates a free
    // per-VM port so two VMs can run at once).
    bool begin_additional(const std::string& vm_name, bool license_accepted,
                          FreshInstallSettings settings, CsrOptions csr,
                          int ssh_port, std::string& err);
    // Golden Gate additional-VM finishing, synchronous on the caller's
    // install thread: the assembly driver has already created the
    // user-chosen account offline; this boots the new VM once, verifies
    // auto-login to the Finder desktop (no Setup Assistant), finalizes
    // the guest agent, tries the Screen Recording grant on the current
    // boot (no csr rewrite), syncs apps, records ready state, and shuts
    // the VM down cleanly. settings.password must already be wiped.
    bool finish_goldengate_first_boot(
        const std::string& vm_name, const std::string& vm_dir, int ssh_port,
        FreshInstallSettings settings,
        const std::function<void(int, const std::string&, const std::string&)>& progress,
        std::string& error, std::string& grant_status);
    const std::string& vm_name() const { return vm_; }
    // Storage-location switch before setup starts: re-point the
    // provisioner at the newly selected runtime root (existing data in
    // the old root is kept untouched).
    void set_root(std::string root);
    void set_vm_name(std::string vm);
    const std::string& root() const { return root_; }
    ProvSnapshot snapshot() const;
    std::string to_json() const;
    bool busy() const { return running_.load(); }
    // Runs only the first-boot setup (LSM's user, SSH key, auto-login, sudo) against an installed
    // runtime, in the background: repairs a runtime LSM can't log in to, and tests the step on a
    // copy (vm/ssh_port of that copy). Progress and result come through snapshot().
    bool repair_first_boot(const std::string& vm, int ssh_port, std::string& err);
    // Offline guest-integration repair for an installed/imported macOS:
    // boots Recovery once (no user password), grants Accessibility/PostEvent
    // to lsm-guest-agent from its existing ScreenCapture TCC identity,
    // enables Remote Login with LSM's SSH key, stages/updates the guest
    // agent, then restarts macOS and syncs the installed app list + icons.
    // Progress/result through snapshot(). user_hint may be empty (detected).
    bool offline_agent_repair(const std::string& vm, int ssh_port,
                              const std::string& user_hint, std::string& err);
    // Linux: run reims-ctl (doctor/create/start/show/command/...) with the
    // LSM runtime layout as XDG_DATA_HOME/XDG_CACHE_HOME, capturing output.
    int reims(const std::string& args, std::string* out = nullptr) const;
    int reims_argv(const std::vector<std::string>& args, std::string* out = nullptr) const;
    // Repair missing reims/QEMU/prebuilt components in this root before a
    // VM operation. Progress is visible through snapshot()/to_json().
    bool ensure_runtime(std::string& err) const;

private:
    // Recompute the idle/ready/failed-resume snapshot from the current
    // root+VM on disk. Called when the daemon re-points the provisioner
    // at the configured VM (set_vm_name/set_root), so an existing VM is
    // recognised as ready instead of keeping the constructor's idle
    // state for the default VM name.
    void refresh_initial_snapshot();
    void run();
    void set(ProvState s, double pct, const std::string& title, const std::string& detail = {});
    void fail(const std::string& why);
    bool step_create_runtime();
    bool step_boot_recovery(bool* setup_detected = nullptr);
    bool step_install();
    bool step_wait_first_boot();
    bool step_first_boot_setup();   // user, SSH, auto-login, sudo: from the disk's own Recovery
    bool step_finish();

    // first-boot setup helpers
    bool make_payload(std::string& dir, std::string& err);
    // Temporarily shows the OpenCore picker so Recovery can be selected.
    struct RecoveryPicker { bool changed = false; bool orig_show = false; int orig_timeout = 5; };
    void show_recovery_picker(RecoveryPicker& picker);
    void restore_recovery_picker(RecoveryPicker& picker);
    bool boot_into_recovery();      // OpenCore Cmd+R hotkey, then Terminal (Shift+Cmd+T)
    bool restart_vm();              // power off, wait for QEMU to be gone, start (retried)
    struct SetupLock {              // runtime\config\setup-running while setup drives the VM
        explicit SetupLock(const std::string& root);
        ~SetupLock();
        std::string path_;
    };
    bool ssh_ok(uint32_t timeout_ms, bool require_desktop = true) const;
    bool ssh_signin_status(uint32_t timeout_ms, std::string& summary) const;
    bool request_guest_restart() const;
    bool skip_setup_assistant_via_ssh() const;
    void apply_install_io_profile();
    bool wait_for_first_sign_in();
    bool click_blue_button(int* clicked_step = nullptr); // Apple's first-run "Get Started"/"Continue", if on screen

    // helpers
    bool vm_running() const;
    // Start the install VM with its QEMU window visible (physical
    // input locked by lsmd's KWin guard + no host input path in the
    // Golden Gate driver); headless only as a no-display fallback.
    int start_visible_vm();  // 0 = started (visible or fallback)
    uint64_t runtime_free_bytes() const;
    bool out_of_space(uint64_t reserve_bytes);
    bool recover_paused_setup_vm();
    bool screen_dump(std::vector<uint8_t>& rgb, int& w, int& h) const;
    bool picker_selection_centroid(double& cx) const;  // screendump + centroid above
    bool send_picker_key(const char* label, const char* qcode) const;  // logged, with fallback
    double screen_fraction_nonblack() const;
    bool open_recovery_terminal();
    bool terminal_visible() const;                // Terminal's window is on the guest screen
    bool guest_shell(const std::string& cmd, const std::string& failure_log = {}); // types into Recovery Terminal
    bool wait_for_marker(const std::string& marker_file, int timeout_s, const std::function<void(int)>& tick);
    uint64_t disk_bytes() const;
public:
    const std::string& vm_dir() const { return vm_dir_; }
    void log(const std::string& line) const;
private:

    std::string root_, vm_dir_, reims_ctl_, qemu_img_, share_dir_;
    // ensure_runtime() success cache: reims() runs it before every
    // reims-ctl call, and status polls (show) arrive every few
    // seconds, so the full asset check + log line ran ~150k times
    // and grew provisioner.log to ~199 MB (measured 2026-12-22).
    mutable std::chrono::steady_clock::time_point runtime_ok_at_{};
    mutable std::string runtime_ok_root_;
#ifdef _WIN32
    std::string vm_ = "wsm-default";
    int ssh_port_ = 2222;
#else
    std::string vm_ = core::resolve_vm_name();
    int ssh_port_ = core::resolve_ssh_port();
#endif
    int setup_crash_restarts_ = 0;
    mutable std::mutex mu_;
    mutable ProvSnapshot snap_;
    std::atomic<bool> running_{false};
    FreshInstallSettings fresh_settings_;
    CsrOptions csr_options_;
    bool has_fresh_settings_ = false;
    std::thread worker_;
};

const char* prov_state_name(ProvState s);

} // namespace lsm::runtime
