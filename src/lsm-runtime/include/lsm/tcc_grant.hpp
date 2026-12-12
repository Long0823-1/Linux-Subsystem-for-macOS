#pragma once
// Screen Recording TCC auto-grant orchestration (host side).
//
// Measured sequence (Arch guest, 2026-12-06): agent identity finalized ->
// one boot with csr-active-config=0x02 -> in-guest lsm-tcc-grant.sh writes
// the kTCCServiceScreenCapture row with the correct csreq and restarts the
// agent -> csr restored to its original value -> grant persists with SIP
// back on. Any failure restores csr and reports needs_user so the Manager
// can show the manual Privacy & Security fallback instead of black windows
// with no explanation.
#include <cstdint>
#include <functional>
#include <string>

namespace lsm::runtime {

enum class TccGrantStatus { Granted, NeedsUser, Failed };

struct TccGrantResult {
  TccGrantStatus status = TccGrantStatus::NeedsUser;
  std::string detail;       // human-readable, no identifiers/passwords
  std::string backup_path;  // whole-image OpenCore backup of the csr edit
  bool csr_restored = true;
};

// VM control supplied by the caller (provisioner or CLI), so this module
// stays testable with fakes and owns only the ordering/safety logic.
struct TccGrantHooks {
  // Run a command inside the guest over SSH; returns exit code, captures
  // combined output. Must only be called when the guest is reachable.
  std::function<int(const std::string& remote_cmd, std::string& out)> ssh;
  // Wait until the guest desktop answers SSH (auto-login done). Also
  // responsible for (re)adding host forwards after a start.
  std::function<bool(int timeout_s)> wait_guest_ready;
  // Stop the VM and wait until it is really stopped.
  std::function<bool(int timeout_s)> stop_vm;
  // Start the VM headless.
  std::function<bool()> start_vm;
  std::function<void(const std::string& line)> log;
};

// Full auto-grant cycle against opencore_qcow2. Precondition: the VM is
// running and the guest agent bundle identity is already finalized
// (installer has run). On return the VM is running again (unless starting
// it failed, reported in detail) and csr is back to its original value
// (unless csr_restored is false, which the caller must surface loudly).
TccGrantResult tcc_auto_grant(const std::string& opencore_qcow2,
                              const TccGrantHooks& hooks,
                              int guest_timeout_s = 900,
                              bool allow_csr_cycle = true);

const char* tcc_grant_status_name(TccGrantStatus s);

}  // namespace lsm::runtime
