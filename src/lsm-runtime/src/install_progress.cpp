#include "lsm/install_progress.hpp"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <map>

namespace lsm::runtime {
namespace {

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return s;
}

uint64_t parse_u64(const std::string& s) {
    if (s.empty()) return 0;
    char* end = nullptr;
    unsigned long long v = std::strtoull(s.c_str(), &end, 10);
    return end == s.c_str() ? 0 : static_cast<uint64_t>(v);
}

// Minimal JSON scalar extraction for the kit manifest (flat object,
// string/number/bool values only; no nesting is produced by the
// packer). Returns "" when absent.
std::string manifest_value(const std::string& text, const std::string& key) {
    std::string needle = "\"" + key + "\"";
    size_t p = text.find(needle);
    if (p == std::string::npos) return "";
    p = text.find(':', p + needle.size());
    if (p == std::string::npos) return "";
    ++p;
    while (p < text.size() && std::isspace(static_cast<unsigned char>(text[p]))) ++p;
    if (p >= text.size()) return "";
    if (text[p] == '"') {
        size_t e = text.find('"', p + 1);
        return e == std::string::npos ? "" : text.substr(p + 1, e - p - 1);
    }
    size_t e = p;
    while (e < text.size() && text[e] != ',' && text[e] != '}' &&
           !std::isspace(static_cast<unsigned char>(text[e])))
        ++e;
    return text.substr(p, e - p);
}

}  // namespace

InstallStageInfo normalize_install_stage(const std::string& raw) {
    static const std::map<std::string, InstallStageInfo> kStages = {
        {"preflight", {1, "preflight"}},
        {"checking", {1, "preflight"}},
        {"download", {2, "download"}},
        {"downloading", {2, "download"}},
        {"vm-create", {3, "vm-create"}},
        {"preparing", {3, "vm-create"}},
        {"creating", {3, "vm-create"}},
        {"installer-prep", {4, "installer-prep"}},
        {"recovery", {4, "installer-prep"}},
        {"booting", {4, "installer-prep"}},
        {"preparing-disk", {4, "installer-prep"}},
        {"copying", {4, "installer-prep"}},
        {"macos-install", {5, "macos-install"}},
        {"assembly", {5, "macos-install"}},
        {"installing", {5, "macos-install"}},
        {"offline-provisioning", {6, "offline-provisioning"}},
        {"account", {6, "offline-provisioning"}},
        {"offline", {6, "offline-provisioning"}},
        {"first-boot", {7, "first-boot"}},
        {"desktop-check", {8, "desktop-check"}},
        {"verifying", {8, "desktop-check"}},
        {"guest-sync", {9, "guest-sync"}},
        {"finalize", {9, "guest-sync"}},
        {"finishing", {9, "guest-sync"}},
        {"done", {10, "done"}},
        {"ready", {10, "done"}},
    };
    auto it = kStages.find(lower(raw));
    if (it != kStages.end()) return it->second;
    return {0, raw};
}

InstallProgressLine parse_install_progress_line(const std::string& line) {
    InstallProgressLine out;
    const std::string v2 = "LSM_PROGRESS2 ";
    const std::string v1 = "LSM_PROGRESS ";
    if (line.rfind(v2, 0) == 0) {
        std::string rest = line.substr(v2.size());
        // activity= consumes the remainder (free text with spaces).
        size_t act = rest.find("activity=");
        std::string fields = act == std::string::npos ? rest : rest.substr(0, act);
        if (act != std::string::npos)
            out.current_activity = rest.substr(act + 9);
        size_t pos = 0;
        while (pos < fields.size()) {
            size_t sp = fields.find(' ', pos);
            std::string tok = fields.substr(
                pos, sp == std::string::npos ? std::string::npos : sp - pos);
            pos = sp == std::string::npos ? fields.size() : sp + 1;
            auto eq = tok.find('=');
            if (eq == std::string::npos) continue;
            std::string k = tok.substr(0, eq), val = tok.substr(eq + 1);
            if (k == "stage") out.stage = normalize_install_stage(val);
            else if (k == "bytes_done") out.bytes_done = parse_u64(val);
            else if (k == "bytes_total") out.bytes_total = parse_u64(val);
            else if (k == "input_locked") {
                out.has_input_locked = true;
                out.input_locked = val == "1" || val == "true";
            } else if (k == "qemu_visible") {
                out.has_qemu_visible = true;
                out.qemu_visible = val == "1" || val == "true";
            }
        }
        // A line with only lock/visibility fields (driver exit)
        // is valid and must not move the stage.
        out.valid = out.stage.index > 0 || out.has_input_locked ||
                    out.has_qemu_visible;
        return out;
    }
    if (line.rfind(v1, 0) == 0) {
        // Legacy: LSM_PROGRESS <guessed-percent> <stage> <detail...>
        std::string rest = line.substr(v1.size());
        size_t sp1 = rest.find(' ');
        if (sp1 == std::string::npos) return out;
        size_t sp2 = rest.find(' ', sp1 + 1);
        std::string stage = rest.substr(
            sp1 + 1, sp2 == std::string::npos ? std::string::npos : sp2 - sp1 - 1);
        out.stage = normalize_install_stage(stage);
        if (sp2 != std::string::npos) out.current_activity = rest.substr(sp2 + 1);
        out.valid = out.stage.index > 0;
        return out;
    }
    return out;
}

int measured_stage_percent(int stage_index, uint64_t bytes_done,
                           uint64_t bytes_total) {
    if (stage_index >= kInstallStageTotal) return 100;
    if (bytes_total == 0) return -1;
    uint64_t pct = bytes_done * 100 / bytes_total;
    return static_cast<int>(std::min<uint64_t>(pct, 99));
}

InstallResources choose_install_resources(unsigned host_threads,
                                          uint64_t host_memory_mib,
                                          int other_vm_cpus,
                                          uint64_t other_vm_memory_mib) {
    InstallResources r;
    if (!host_threads) host_threads = 4;
    // Leave a quarter of the host (at least 2 threads) plus whatever
    // other VMs already hold; assembly is parallel (kit verify,
    // APFS copy, compression) up to ~16 vCPUs.
    long long avail_cpu = static_cast<long long>(host_threads) -
                          std::max(2u, host_threads / 4) -
                          std::max(0, other_vm_cpus);
    r.cpus = static_cast<int>(std::clamp<long long>(avail_cpu, 2, 16));
    if (host_memory_mib == 0) host_memory_mib = 16384;
    // 8 GiB host reserve + other VMs; cap 24 GiB (page cache for the
    // kit/work disks is the win, beyond that returns flatten).
    long long avail_mem = static_cast<long long>(host_memory_mib) - 8192 -
                          static_cast<long long>(other_vm_memory_mib);
    long long mem = std::clamp<long long>(avail_mem, 4096, 24576);
    r.memory_mib = static_cast<int>(mem / 1024 * 1024);
    return r;
}

KitFreshness evaluate_kit_manifest(const std::string& manifest_text,
                                   uint64_t image_size,
                                   int64_t image_mtime_epoch) {
    KitFreshness out;
    const std::string rebuild =
        "Rebuild the Golden Gate installer image with the current kit "
        "(ARM-Support repo: build-installer-kit.py --recovery-only, then "
        "pack-installer-image.py --split-oversize), write its manifest "
        "with goldengate-kit-check.py --write-manifest, then retry. "
        "Set LSM_GG_ALLOW_STALE_KIT=1 to proceed with the old kit anyway "
        "(account creation then runs after a Recovery restart).";
    out.resume_hint = rebuild;
    if (manifest_text.empty()) {
        out.reason = "installer image has no kit manifest "
                     "(<image>.kit.json); it predates kit protocol " +
                     std::to_string(kGoldengateKitProtocol) +
                     " (account creation before Data unmount)";
        return out;
    }
    out.protocol = std::atoi(manifest_value(manifest_text, "kit_protocol").c_str());
    if (out.protocol < kGoldengateKitProtocol) {
        out.reason = "installer kit protocol " + std::to_string(out.protocol) +
                     " is older than required " +
                     std::to_string(kGoldengateKitProtocol) +
                     " (account creation before Data unmount)";
        return out;
    }
    if (manifest_value(manifest_text, "account_before_unmount") != "true") {
        out.reason = "installer kit does not create the account before "
                     "unmounting the Data volume";
        return out;
    }
    uint64_t size = parse_u64(manifest_value(manifest_text, "image_size"));
    int64_t mtime = static_cast<int64_t>(
        parse_u64(manifest_value(manifest_text, "image_mtime")));
    if (size != 0 && image_size != 0 && size != image_size) {
        out.reason = "kit manifest image_size does not match the installer "
                     "image (image replaced after packing?)";
        return out;
    }
    if (mtime != 0 && image_mtime_epoch != 0 &&
        std::llabs(mtime - image_mtime_epoch) > 2) {
        out.reason = "kit manifest image_mtime does not match the installer "
                     "image (image replaced after packing?)";
        return out;
    }
    // The manifest must record which hao-runtime the payload was
    // built from; goldengate-kit-check.py compares it with the
    // upstream HEAD on every install so an old pinned hao-runtime
    // is never used silently. Presence is mirrored here (the
    // network comparison lives in the checker script).
    out.hao_runtime_commit =
        manifest_value(manifest_text, "hao_runtime_commit");
    if (out.hao_runtime_commit.size() != 40) {
        out.reason = "kit manifest does not record the hao-runtime "
                     "commit it was built from";
        return out;
    }
    out.fresh = true;
    out.reason = "current";
    out.resume_hint.clear();
    return out;
}

std::string install_resume_hint(const std::string& os_kind,
                                const std::string& phase_or_stage) {
    std::string p = lower(phase_or_stage);
    if (os_kind == "goldengate") {
        if (p.find("offline") != std::string::npos ||
            p.find("account") != std::string::npos)
            return "Assembly is kept. Re-enter the account settings for "
                   "the same VM name to resume at account creation; the "
                   "assembly is not repeated.";
        if (p.find("first-boot") != std::string::npos ||
            p.find("desktop") != std::string::npos ||
            p.find("guest") != std::string::npos)
            return "The installed VM folder is kept. Retry the install "
                   "with the same VM name to re-run first-boot "
                   "verification, or boot the VM from VM Settings.";
        return "The partial VM folder and work disk are kept for "
               "diagnosis. Fix the cause, then retry; existing VMs are "
               "not modified.";
    }
    if (p.find("offline") != std::string::npos ||
        p.find("account") != std::string::npos)
        return "macOS is installed. Re-enter the account settings to "
               "resume at account creation; the install is not repeated.";
    if (p == "needs-password" || p.find("preflight") != std::string::npos ||
        p.find("download") != std::string::npos)
        return "Re-enter the account settings to retry; the password "
               "is never stored.";
    return "Re-enter the account settings to resume setup; the disk "
           "is preserved and the password is never stored.";
}

}  // namespace lsm::runtime
