#include "lsm/tcc_grant.hpp"
#include "lsm/smbios.hpp"

namespace lsm::runtime {
namespace {
// CSR_ALLOW_UNRESTRICTED_FS: filesystem protections off, everything else
// (kext signing, NVRAM, base system) stays enforced for the one boot.
constexpr uint32_t kCsrAllowUnrestrictedFs = 0x02;
const char* kGrantCmd =
    "sh ~/.local/share/lsm/lsm-tcc-grant.sh --wait-seconds 120";
}  // namespace

const char* tcc_grant_status_name(TccGrantStatus s) {
  switch (s) {
    case TccGrantStatus::Granted: return "granted";
    case TccGrantStatus::NeedsUser: return "needs_user";
    case TccGrantStatus::Failed: return "failed";
  }
  return "needs_user";
}

TccGrantResult tcc_auto_grant(const std::string& opencore_qcow2,
                              const TccGrantHooks& hooks,
                              int guest_timeout_s,
                              bool allow_csr_cycle) {
  TccGrantResult result;
  auto log = [&](const std::string& line) {
    if (hooks.log) hooks.log(line);
  };

  // Fast path: grant may already be writable (row present from a previous
  // cycle, or this boot already has relaxed filesystem protections).
  {
    std::string out;
    int rc = hooks.ssh(kGrantCmd, out);
    log("tcc grant attempt (current boot) rc=" + std::to_string(rc) +
        "\n" + out);
    if (rc == 0 && out.find("screen_recording_grant=granted") !=
                       std::string::npos) {
      result.status = TccGrantStatus::Granted;
      result.detail = "Screen Recording granted for the guest agent.";
      return result;
    }
  }

  if (!allow_csr_cycle) {
    // Golden Gate's hao OpenCore already relaxes filesystem protections
    // (csr 0x803); rewriting csr to Tahoe's 0x02 for one boot could
    // break its boot chain, so only the current-boot grant is tried.
    result.status = TccGrantStatus::NeedsUser;
    result.detail =
        "Screen Recording could not be granted automatically on this "
        "boot; allow lsm-guest-agent in macOS Privacy & Security settings.";
    return result;
  }
  uint32_t original_csr = 0;
  bool csr_present = false;
  std::string error;
  if (!opencore_read_csr_qcow2(opencore_qcow2, original_csr, csr_present,
                               error)) {
    result.status = TccGrantStatus::NeedsUser;
    result.detail =
        "Could not read csr-active-config from OpenCore (" + error +
        "); allow lsm-guest-agent in macOS Privacy & Security settings.";
    return result;
  }
  if (original_csr == kCsrAllowUnrestrictedFs) {
    // Already relaxed and the write above still failed: do not cycle.
    result.status = TccGrantStatus::NeedsUser;
    result.detail =
        "Screen Recording could not be granted automatically even with "
        "filesystem protections relaxed; allow lsm-guest-agent in macOS "
        "Privacy & Security settings.";
    return result;
  }

  // From here on, every exit path must restore the original csr value and
  // leave the VM running. `restore` is idempotent.
  bool csr_changed = false;
  bool vm_stopped = false;
  auto restore = [&](bool restart_vm) {
    bool ok = true;
    if (csr_changed) {
      if (!vm_stopped) {
        if (!hooks.stop_vm(180)) {
          result.csr_restored = false;
          result.detail +=
              " WARNING: VM did not stop, so csr-active-config could not "
              "be restored yet; stop the VM and restore it before use.";
          return false;
        }
        vm_stopped = true;
      }
      std::string backup, err;
      if (!opencore_set_csr_qcow2(opencore_qcow2, original_csr, backup,
                                  err)) {
        result.csr_restored = false;
        result.detail +=
            " WARNING: restoring csr-active-config failed (" + err +
            "); the pre-edit OpenCore backup is at " + result.backup_path +
            ".";
        ok = false;
      } else {
        csr_changed = false;
        log("csr-active-config restored to original value");
      }
    }
    if (restart_vm && vm_stopped) {
      if (hooks.start_vm()) {
        vm_stopped = false;
        if (!hooks.wait_guest_ready(guest_timeout_s))
          result.detail +=
              " macOS did not answer after the final restart yet; it may "
              "still be booting.";
      } else {
        result.detail += " WARNING: macOS could not be restarted.";
        ok = false;
      }
    }
    return ok;
  };

  log("tcc auto-grant: stopping VM for temporary csr-active-config=0x02");
  if (!hooks.stop_vm(180)) {
    result.status = TccGrantStatus::NeedsUser;
    result.detail =
        "VM did not stop, so the Screen Recording auto-grant was skipped; "
        "allow lsm-guest-agent in macOS Privacy & Security settings.";
    return result;
  }
  vm_stopped = true;
  if (!opencore_set_csr_qcow2(opencore_qcow2, kCsrAllowUnrestrictedFs,
                              result.backup_path, error)) {
    result.status = TccGrantStatus::NeedsUser;
    result.detail =
        "Could not set temporary csr-active-config (" + error +
        "); allow lsm-guest-agent in macOS Privacy & Security settings.";
    restore(true);
    return result;
  }
  csr_changed = true;
  log("csr-active-config=0x02 set (backup: " + result.backup_path + ")");

  if (!hooks.start_vm()) {
    result.status = TccGrantStatus::NeedsUser;
    result.detail = "macOS did not start for the Screen Recording grant.";
    restore(true);
    return result;
  }
  vm_stopped = false;
  if (!hooks.wait_guest_ready(guest_timeout_s)) {
    result.status = TccGrantStatus::NeedsUser;
    result.detail =
        "macOS did not reach the desktop during the Screen Recording "
        "grant boot; csr was restored. Allow lsm-guest-agent in macOS "
        "Privacy & Security settings.";
    restore(true);
    return result;
  }

  std::string out;
  int rc = hooks.ssh(kGrantCmd, out);
  log("tcc grant attempt (csr=0x02 boot) rc=" + std::to_string(rc) + "\n" +
      out);
  bool granted = rc == 0 && out.find("screen_recording_grant=granted") !=
                                std::string::npos;
  if (granted) {
    result.status = TccGrantStatus::Granted;
    result.detail =
        "Screen Recording granted automatically for the guest agent; "
        "csr-active-config restored.";
  } else {
    result.status = TccGrantStatus::NeedsUser;
    result.detail =
        "Screen Recording auto-grant did not verify in the guest; csr was "
        "restored. Allow lsm-guest-agent in macOS Privacy & Security "
        "settings.";
  }
  if (!restore(true) && result.status == TccGrantStatus::Granted)
    result.status = TccGrantStatus::Failed;
  return result;
}

}  // namespace lsm::runtime
