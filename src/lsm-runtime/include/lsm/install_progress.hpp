#pragma once
// Shared install-progress contract for Tahoe fresh install, Golden
// Gate assembly, and VM/disk import. One normalized 10-stage scale
// for every route; percentages are only ever derived from measured
// bytes (bytes_done/bytes_total) or the terminal ready state, never
// from elapsed time or a script's guessed percent.
#include <cstdint>
#include <string>

namespace lsm::runtime {

inline constexpr int kInstallStageTotal = 10;
// Kit protocol 2: recovery-install.sh creates the account (from the
// LSMPAYLOAD volume) before unmounting the target Data volume and
// logs ACCOUNT_RC, and the packed image carries a sidecar manifest.
// Protocol 3: it also strips amfi_force_policy from the target ESP
// itself (the inherited token made dyld refuse @executable_path and
// Chrome's renderer died at launch, measured 2026-12-15).
// Protocol 1 (no manifest, e.g. the 2026-12-12 image) unmounted Data
// first and account creation then failed in the same Recovery
// session (ACCOUNT_RC:2, Data volume not found).
inline constexpr int kGoldengateKitProtocol = 3;

struct InstallStageInfo {
    int index = 0;                 // 1..10, 0 = unspecified
    std::string name;
};

// Map any route's raw stage token onto the common 10 stages:
// 1 preflight, 2 download, 3 vm-create, 4 installer-prep,
// 5 macos-install, 6 offline-provisioning, 7 first-boot,
// 8 desktop-check, 9 guest-sync, 10 done. Unknown tokens return
// index 0 with the token preserved so callers can keep the
// previous stage instead of jumping backwards.
InstallStageInfo normalize_install_stage(const std::string& raw);

struct InstallProgressLine {
    bool valid = false;
    InstallStageInfo stage;
    std::string current_activity;
    uint64_t bytes_done = 0;
    uint64_t bytes_total = 0;  // 0 = unknown for this stage
    bool input_locked = false;
    bool qemu_visible = false;
    bool has_input_locked = false;
    bool has_qemu_visible = false;
};

// Parse one installer output line. Two forms:
//   LSM_PROGRESS2 stage=<token> bytes_done=<n> bytes_total=<n>
//                 input_locked=<0|1> qemu_visible=<0|1> activity=<text...>
//   LSM_PROGRESS <percent> <stage> <detail...>   (legacy)
// The legacy percent is a guess and is deliberately discarded;
// only its stage/detail survive.
InstallProgressLine parse_install_progress_line(const std::string& line);

// Measured percent for a stage: -1 (indeterminate) unless a real
// byte total is known; 100 only for the done stage.
int measured_stage_percent(int stage_index, uint64_t bytes_done,
                           uint64_t bytes_total);

// Host-resource-aware sizing for the Golden Gate assembly QEMU.
// Other running VMs (e.g. Tahoe) are subtracted first; a host
// reserve stays free so the desktop remains usable. Caps keep a
// huge host from handing the guest more than assembly can use.
struct InstallResources {
    int cpus = 8;
    int memory_mib = 16384;
};
InstallResources choose_install_resources(unsigned host_threads,
                                          uint64_t host_memory_mib,
                                          int other_vm_cpus,
                                          uint64_t other_vm_memory_mib);

// Golden Gate installer-kit freshness, from the sidecar manifest
// "<installer>.kit.json" written when the image was packed (see
// packaging/linux/goldengate-kit-check.py). Freshness is checked
// against image size+mtime, never by hashing the ~82 GiB image.
struct KitFreshness {
    bool fresh = false;
    int protocol = 0;
    std::string hao_runtime_commit;  // recorded in the manifest
    std::string reason;       // why stale, or "current" when fresh
    std::string resume_hint;  // operator action that unblocks it
};
KitFreshness evaluate_kit_manifest(const std::string& manifest_text,
                                   uint64_t image_size,
                                   int64_t image_mtime_epoch);

// Resume guidance for a failed install phase/stage, shown by the
// Manager next to the error and persisted with the job.
std::string install_resume_hint(const std::string& os_kind,
                                const std::string& phase_or_stage);

}  // namespace lsm::runtime
