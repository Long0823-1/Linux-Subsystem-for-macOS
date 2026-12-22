#!/bin/sh
# LSM standard Golden Gate (macOS 27, experimental) additional-VM installer.
#
# Invoked by lsmd as: goldengate-install.sh --vm NAME --root ROOT --disk DISK
#   --account-payload DIR (0700 offline account payload; password inside,
#   never on the command line or in logs)
# Also usable standalone: goldengate-install.sh --check --root ROOT
#
# The assembly itself lives in the Linux-Subsystem-for-macOS-ARM-Support
# repository (hao-based self-installer: kit staging in a Tahoe guest,
# pack-installer-image.py, then recovery-install.sh inside the target
# VM's Tahoe Recovery). This script is the LSM-side standard entry: it
# preflights every input, lists what is missing with the preparation
# step for each, prepares the new VM folder/disks without touching
# existing VMs, and runs the assembly boot driver when one is present.
#
# Inputs (first match wins):
#   installer image : $LSM_GG_INSTALLER_IMG
#                     $ROOT/goldengate/installer.img
#                     $ROOT/goldengate/installer-fresh.img
#   boot driver     : bundled goldengate-boot-install.py beside this
#                     script (default; no external setup needed)
#                     $LSM_GG_BOOT_CMD / $ROOT/goldengate/boot-install.sh
#                     override it when set
#   ARM-Support repo: $LSM_GG_REPO (only needed to prepare the above)
#
# Progress: lines "LSM_PROGRESS2 stage=<stage> bytes_done=<n>
# bytes_total=<n> input_locked=<0|1> qemu_visible=<0|1>
# activity=<text>" on stdout are parsed by lsmd into setup
# progress (measured bytes only, no guessed percent).
# Exit codes: 0 installed,
# 3 inputs missing (nothing created), other = assembly failed.
set -u

VM=""; ROOT=""; DISK=""; CHECK=0; ACCOUNT_PAYLOAD=""; RESUME_ACCOUNT=0
while [ $# -gt 0 ]; do
  case "$1" in
    --vm) VM="$2"; shift 2 ;;
    --root) ROOT="$2"; shift 2 ;;
    --disk) DISK="$2"; shift 2 ;;
    --account-payload) ACCOUNT_PAYLOAD="$2"; shift 2 ;;
    --resume-account) RESUME_ACCOUNT=1; shift ;;
    --check) CHECK=1; shift ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done
ROOT="${ROOT:-${LSM_ROOT:-$HOME/.local/share/lsm}}"
VM="${VM:-GoldenGate}"
DISK="${DISK:-$ROOT/runtime/reims-ctl/vms/$VM/disk.qcow2}"
VM_DIR=$(dirname "$DISK")
# work.qcow2 grows to ~160G virtual / well over 100G real during
# assembly, on top of the ~45G assembled target disk. Keep it off the
# root filesystem unless that has room for both: LSM_GG_WORK_DIR
# wins, else fall back to a large secondary mount when the VM folder's
# filesystem has <175G free (peak work+target is ~160G; the root
# SSD is preferred over the NTFS HDD whenever it can hold both).
# Removed after a successful assembly
# (LSM_GG_KEEP_WORK=1 keeps it); kept on failure for diagnosis.
# Keep this threshold in sync with goldengate_required_bytes().
free_gb() { d="$1"; while [ ! -d "$d" ] && [ "$d" != / ]; do d=$(dirname "$d"); done; df -Pk "$d" 2>/dev/null | awk 'NR==2 {print int($4/1048576)}'; }
if [ "$RESUME_ACCOUNT" -eq 1 ] && [ -f "$VM_DIR/work.qcow2" ]; then
  # Resume uses the work disk assembly already wrote, wherever the
  # capacity rule would place a fresh one today.
  WORK_DIR="$VM_DIR"
elif [ -n "${LSM_GG_WORK_DIR:-}" ]; then
  WORK_DIR="$LSM_GG_WORK_DIR/$VM"
elif [ "$(free_gb "$VM_DIR" 2>/dev/null || echo 0)" -lt 175 ] \
     && [ -d /mnt/ntfs-sda1 ] && [ -w /mnt/ntfs-sda1 ] \
     && [ "$(free_gb /mnt/ntfs-sda1 || echo 0)" -gt 200 ]; then
  WORK_DIR="/mnt/ntfs-sda1/lsm-gg-work/$VM"
else
  WORK_DIR="$VM_DIR"
fi
WORK="$WORK_DIR/work.qcow2"

progress() { echo "LSM_PROGRESS2 stage=$1 bytes_done=0 bytes_total=0 input_locked=1 qemu_visible=0 activity=$2"; }

INSTALLER=""
for c in "${LSM_GG_INSTALLER_IMG:-}" \
         "$ROOT/goldengate/installer.img" \
         "$ROOT/goldengate/installer-fresh.img"; do
  [ -n "$c" ] && [ -f "$c" ] && { INSTALLER="$c"; break; }
done
BOOT_CMD="${LSM_GG_BOOT_CMD:-}"
BOOT_SCRIPT="$ROOT/goldengate/boot-install.sh"
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
BUNDLED_DRIVER=""
for c in "$SCRIPT_DIR/goldengate-boot-install.py" \
         "$ROOT/share/lsm/goldengate-boot-install.py" \
         "$HOME/.local/share/lsm/goldengate-boot-install.py"; do
  [ -f "$c" ] && { BUNDLED_DRIVER="$c"; break; }
done
QEMU="$ROOT/runtime/reims-ctl/qemu/current/bin/qemu-system-x86_64"
KIT_CHECK=""
for c in "$SCRIPT_DIR/goldengate-kit-check.py" \
         "$ROOT/share/lsm/goldengate-kit-check.py" \
         "$HOME/.local/share/lsm/goldengate-kit-check.py"; do
  [ -f "$c" ] && { KIT_CHECK="$c"; break; }
done

missing=""
add_missing() { missing="$missing
  - $1"; }
[ -n "$INSTALLER" ] || add_missing "installer image (set LSM_GG_INSTALLER_IMG or place $ROOT/goldengate/installer.img). Prepare: in the ARM-Support repo, fetch-inputs.py, stage the hao-kit in a Tahoe guest (golden-run --stage-kit), build-installer-kit.py --recovery-only (records reims kext config-reasons/kext-provenance), then pack-installer-image.py --split-oversize."
if [ -z "$BOOT_CMD" ] && [ ! -x "$BOOT_SCRIPT" ] && [ -z "$BUNDLED_DRIVER" ]; then
  add_missing "assembly boot driver (bundled goldengate-boot-install.py not found beside this script; reinstall LSM or set LSM_GG_BOOT_CMD)."
fi
command -v python3 >/dev/null 2>&1 || add_missing "python3 on PATH (runs the bundled Golden Gate boot driver)."
[ -x "$QEMU" ] || add_missing "LSM runtime QEMU ($QEMU). Prepare: install/repair the LSM runtime (Manager runtime repair or install-lsm-runtime.sh)."
command -v qemu-img >/dev/null 2>&1 || add_missing "qemu-img on PATH (Arch: pacman -S qemu-img; Debian: apt install qemu-utils)."
command -v tesseract >/dev/null 2>&1 || add_missing "tesseract on PATH (boot driver OCRs the Recovery screen for RESULT/FIXUP_DONE; any installed language works, eng not required. Arch: pacman -S tesseract tesseract-data-eng)."
if [ -n "$ACCOUNT_PAYLOAD" ]; then
  for f in settings password kcpassword authorized_keys lsm-offline-setup.sh; do
    [ -f "$ACCOUNT_PAYLOAD/$f" ] || add_missing "account payload file $f (lsmd prepares it from the Manager/CLI account settings)"
  done
fi
# Kit freshness: an image packed before kit protocol 2 runs old
# assembly scripts inside Recovery (account creation after Data
# unmount -> ACCOUNT_RC:2). Detect it before creating anything;
# auto-update via LSM_GG_KIT_UPDATE_CMD when configured, else an
# explicit error. Resume-account is exempt: it needs no assembly.
# A custom boot command owns its own kit, so it is exempt too.
if [ -n "$INSTALLER" ] && [ "$RESUME_ACCOUNT" -eq 0 ] \
   && [ -z "$BOOT_CMD" ] && [ ! -x "$BOOT_SCRIPT" ] \
   && [ "${LSM_GG_ALLOW_STALE_KIT:-0}" != 1 ]; then
  if [ -z "$KIT_CHECK" ]; then
    add_missing "goldengate-kit-check.py (bundled kit freshness checker not found beside this script; reinstall LSM)."
  elif ! python3 "$KIT_CHECK" --installer "$INSTALLER" >/dev/null 2>&1; then
    if [ -n "${LSM_GG_KIT_UPDATE_CMD:-}" ] && [ "$CHECK" -eq 0 ]; then
      echo "Golden Gate installer kit is stale; running LSM_GG_KIT_UPDATE_CMD to rebuild it"
      progress preflight "Updating the Golden Gate installer kit"
      if sh -c "$LSM_GG_KIT_UPDATE_CMD" \
         && python3 "$KIT_CHECK" --installer "$INSTALLER" >/dev/null 2>&1; then
        echo "Golden Gate installer kit updated."
      else
        add_missing "Golden Gate installer kit is stale and LSM_GG_KIT_UPDATE_CMD did not produce a current image. $(python3 "$KIT_CHECK" --installer "$INSTALLER" 2>&1 | head -2)"
      fi
    else
      add_missing "Golden Gate installer kit is stale. $(python3 "$KIT_CHECK" --installer "$INSTALLER" 2>&1 | tr '\n' ' ')"
    fi
  fi
fi
if [ -n "${LSM_GG_REPO:-}" ] && [ ! -f "$LSM_GG_REPO/scripts/recovery-install.sh" ]; then
  add_missing "ARM-Support repo at LSM_GG_REPO=$LSM_GG_REPO has no scripts/recovery-install.sh; clone https://github.com/Long0823-1/Linux-Subsystem-for-macOS-ARM-Support there."
fi

if [ "$CHECK" -eq 1 ]; then
  echo "Golden Gate installer check (root=$ROOT vm=$VM)"
  echo "  installer image: ${INSTALLER:-MISSING}"
  if [ -n "$BOOT_CMD" ]; then echo "  boot driver: $BOOT_CMD (override)";
  elif [ -x "$BOOT_SCRIPT" ]; then echo "  boot driver: $BOOT_SCRIPT (override)";
  else echo "  boot driver: ${BUNDLED_DRIVER:-MISSING} (bundled)"; fi
  echo "  qemu: $QEMU"
  echo "  work disk: $WORK"
  echo "  account payload: ${ACCOUNT_PAYLOAD:-none (Setup Assistant account)}"
  if [ -n "$missing" ]; then
    echo "Missing inputs:$missing"
    exit 3
  fi
  echo "All inputs present."
  exit 0
fi

progress preflight "Checking Golden Gate installer inputs"
if [ -n "$missing" ]; then
  echo "Golden Gate install cannot start; missing inputs:$missing" >&2
  echo "No VM was created and existing VMs were not modified." >&2
  exit 3
fi
if [ "$RESUME_ACCOUNT" -eq 1 ]; then
  # Assembly already finished and only account creation failed: the
  # assembled target + work disks must both still be here.
  if [ ! -f "$DISK" ] || [ ! -f "$WORK" ] || [ ! -f "$VM_DIR/vm.toml" ]; then
    echo "Cannot resume account setup for $VM: assembled disk/work/vm.toml missing in $VM_DIR" >&2
    exit 1
  fi
  if [ -z "$ACCOUNT_PAYLOAD" ]; then
    echo "Cannot resume account setup for $VM without --account-payload" >&2
    exit 1
  fi
  progress preparing "Resuming Golden Gate account setup for $VM (assembly already done)"
elif [ -e "$DISK" ]; then
  echo "Refusing to overwrite existing disk: $DISK" >&2
  exit 1
else
progress preparing "Preparing VM folder and disks for $VM"
mkdir -p "$VM_DIR" "$WORK_DIR" || exit 1
echo "Golden Gate work disk: $WORK (VM folder free $(free_gb "$VM_DIR")G)"
# Sizes match gg-run.sh disk selection in Recovery (target 85.9 GB,
# work 171.8 GB decimal); do not change one without the other.
# 1M clusters + lazy refcounts: assembly writes >100G through these
# images; larger clusters cut qcow2 metadata work on both SSD and
# NTFS. (cache/discard are set by the boot driver per-drive.)
qemu-img create -f qcow2 -o cluster_size=1M,lazy_refcounts=on "$DISK" 80G >/dev/null || exit 1
qemu-img create -f qcow2 -o cluster_size=1M,lazy_refcounts=on "$WORK" 160G >/dev/null || exit 1
fi
# Full visual effects for a new Golden Gate desktop (Liquid Glass /
# Metal); guest performance is per-VM and can be raised in Manager.
mkdir -p "$VM_DIR"
if [ ! -f "$VM_DIR/lsm-settings.conf" ]; then
  printf 'display_mode=desktop\nguest_performance=off\n' > "$VM_DIR/lsm-settings.conf"
else
  # A pre-created settings file (lsmd/Manager) must not carry another
  # VM's performance mode into a fresh Golden Gate: measured
  # 2026-12-22, an inherited guest_performance=performance made the
  # guest agent overwrite offline-setup's full-glass defaults with
  # reduceTransparency=1. This script only runs for a new/resumed
  # assembly, so normalize to full glass (off); the mode can be
  # raised per-VM in Manager after install.
  _gp_tmp="$VM_DIR/.lsm-settings.conf.tmp.$$"
  grep -v '^guest_performance=' "$VM_DIR/lsm-settings.conf" > "$_gp_tmp" || true
  printf 'guest_performance=off\n' >> "$_gp_tmp"
  mv -f "$_gp_tmp" "$VM_DIR/lsm-settings.conf"
fi
if [ ! -f "$VM_DIR/vm.toml" ]; then
  SSH_PORT=2222
  while grep -qs "ssh_port = $SSH_PORT" \
        "$ROOT"/runtime/reims-ctl/vms/*/vm.toml \
        /mnt/ntfs-sda1/lsm-vms/*/vm.toml 2>/dev/null; do
    SSH_PORT=$((SSH_PORT + 1))
  done
  # reims-ctl adds x-avx512-xstate=on (Zen 4 op-cache gain via RgfxGate;
  # unmeasured on Intel). On a Golden Gate guest that widens the signal
  # mcontext to AVX-512 size while CPUID AVX512BW stays clear, and hao's
  # user-space signal resume then refuses it (RES_STATE): sandboxed
  # daemons whose profile denies SYS_sigreturn (sharingd) die with SIGILL
  # on the first probe fault. Verified 2026-12-12 on an isolated clone:
  # x-avx512-xstate=off in cpu_flags (applied after reims-ctl's own flag)
  # keeps sharingd resident with active AirDrop/Handoff endpoints.
  # Keep it on AMD hosts, where the Zen gain is real and sharingd stays
  # broken until libhao carries the AVX-512-resume downgrade
  # (ARM-Support patches/hao-runtime-avx512-resume.patch).
  CPU_FLAGS="+ssse3,+sse4.2,+popcnt,+avx,+aes,+xsave,+xsaveopt,check"
  if grep -qs '^vendor_id[[:space:]]*:[[:space:]]*GenuineIntel' /proc/cpuinfo; then
    CPU_FLAGS="+ssse3,+sse4.2,+popcnt,+avx,+aes,+xsave,+xsaveopt,x-avx512-xstate=off,check"
  fi
  cat > "$VM_DIR/vm.toml" <<EOF
name = "$VM"
profile = "q35-x86_64"
cpus = ${LSM_GG_CPUS:-8}
memory_mib = ${LSM_GG_MEMORY_MIB:-16384}
disk = "disk.qcow2"
disk_format = "qcow2"
stop_timeout_secs = 90
graphics = "reims-vgpu"

[display]
resolution = "1920x1080"
borderless = false
refresh_rate = 60.0

[gpu]

[audio]
enabled = true

[network]
enabled = true
ssh_port = $SSH_PORT

[logs]
enabled = true
level = "info"

[q35]
opencore = "opencore.qcow2"
opencore_format = "qcow2"
firmware_code = "OVMF_CODE.fd"
firmware_vars = "OVMF_VARS.fd"
cpu_model = "Skylake-Client-noTSX-IBRS"
cpu_flags = "$CPU_FLAGS"
disk_controller = "nvme"
disk_port = 3
EOF
fi

progress assembly "Assembling macOS Golden Gate (existing VMs keep running)"
if [ -n "$BOOT_CMD" ]; then
  cmd=$(printf '%s' "$BOOT_CMD" | sed \
    -e "s|{vm}|$VM|g" -e "s|{root}|$ROOT|g" -e "s|{disk}|$DISK|g" \
    -e "s|{installer}|$INSTALLER|g" -e "s|{work}|$WORK|g" \
    -e "s|{account_payload}|$ACCOUNT_PAYLOAD|g")
  LSM_GG_ACCOUNT_PAYLOAD="$ACCOUNT_PAYLOAD" sh -c "$cmd"
  rc=$?
elif [ -x "$BOOT_SCRIPT" ]; then
  if [ -n "$ACCOUNT_PAYLOAD" ]; then
    "$BOOT_SCRIPT" --vm "$VM" --root "$ROOT" --disk "$DISK" \
      --installer "$INSTALLER" --work "$WORK" \
      --account-payload "$ACCOUNT_PAYLOAD"
  else
    "$BOOT_SCRIPT" --vm "$VM" --root "$ROOT" --disk "$DISK" \
      --installer "$INSTALLER" --work "$WORK"
  fi
  rc=$?
else
  DRIVER_EXTRA=""
  [ "$RESUME_ACCOUNT" -eq 1 ] && DRIVER_EXTRA="--account-only"
  if [ -n "$ACCOUNT_PAYLOAD" ]; then
    # shellcheck disable=SC2086
    python3 "$BUNDLED_DRIVER" --vm "$VM" --root "$ROOT" --disk "$DISK" \
      --installer "$INSTALLER" --work "$WORK" \
      --account-payload "$ACCOUNT_PAYLOAD" $DRIVER_EXTRA
  else
    # shellcheck disable=SC2086
    python3 "$BUNDLED_DRIVER" --vm "$VM" --root "$ROOT" --disk "$DISK" \
      --installer "$INSTALLER" --work "$WORK" $DRIVER_EXTRA
  fi
  rc=$?
fi
if [ "$rc" -ne 0 ]; then
  echo "Golden Gate assembly driver exited with code $rc; partial VM folder kept at $VM_DIR for diagnosis." >&2
  exit "$rc"
fi
progress verifying "Verifying installed Golden Gate disk"
qemu-img check "$DISK" >/dev/null || { echo "installed disk failed qemu-img check: $DISK" >&2; exit 1; }
# Bootable OpenCore comes from the assembled target ESP (hao OpenCore);
# a generic reims-ctl opencore.qcow2 has no Golden Gate boot entries.
progress finalize "Extracting OpenCore from target ESP"
if [ -n "$BUNDLED_DRIVER" ]; then
  python3 "$BUNDLED_DRIVER" --finalize --root "$ROOT" --disk "$DISK" \
    --installer "$INSTALLER" --work "$WORK" || {
    echo "opencore.qcow2 extraction failed; VM folder kept at $VM_DIR" >&2
    exit 1; }
else
  echo "warning: bundled driver missing, opencore.qcow2 not extracted" >&2
fi
# Register in reims-ctl vms.toml so lsmd/Manager list the new VM.
# lsmd runs reims-ctl with XDG_CONFIG_HOME=$ROOT/xdg-config, while a
# standalone reims-ctl reads ~/.config; register in both (deduped).
for REGISTRY in "$ROOT/xdg-config/reims-ctl/vms.toml" \
                "${XDG_CONFIG_HOME:-$HOME/.config}/reims-ctl/vms.toml"; do
  mkdir -p "$(dirname "$REGISTRY")"
  if ! grep -qs "^name = \"$VM\"" "$REGISTRY" 2>/dev/null; then
    [ -f "$REGISTRY" ] && cp "$REGISTRY" "$REGISTRY.bak-goldengate"
    printf '\n[[vm]]\nname = "%s"\ndir = "%s"\n' "$VM" "$VM_DIR" >> "$REGISTRY"
    echo "Registered $VM in $REGISTRY"
  fi
done
# VM folder on a secondary mount: link it back into the root vms
# folder so lsmd/Manager list and operate it like any other VM.
LINK="$ROOT/runtime/reims-ctl/vms/$VM"
if [ "$VM_DIR" != "$LINK" ] && [ ! -e "$LINK" ]; then
  mkdir -p "$(dirname "$LINK")"
  ln -s "$VM_DIR" "$LINK" && echo "Linked $LINK -> $VM_DIR"
fi
if [ "${LSM_GG_KEEP_WORK:-0}" != 1 ] && [ "$WORK" != "$DISK" ]; then
  rm -f "$WORK"
fi
progress done "macOS Golden Gate installed as $VM"
echo "Golden Gate VM '$VM' installed: $DISK"
