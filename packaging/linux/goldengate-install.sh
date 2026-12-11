#!/bin/sh
# LSM standard Golden Gate (macOS 27, experimental) additional-VM installer.
#
# Invoked by lsmd as: goldengate-install.sh --vm NAME --root ROOT --disk DISK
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
# Progress: lines "LSM_PROGRESS <percent> <stage> <detail...>" on stdout
# are parsed by lsmd into setup progress. Exit codes: 0 installed,
# 3 inputs missing (nothing created), other = assembly failed.
set -u

VM=""; ROOT=""; DISK=""; CHECK=0
while [ $# -gt 0 ]; do
  case "$1" in
    --vm) VM="$2"; shift 2 ;;
    --root) ROOT="$2"; shift 2 ;;
    --disk) DISK="$2"; shift 2 ;;
    --check) CHECK=1; shift ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done
ROOT="${ROOT:-${LSM_ROOT:-$HOME/.local/share/lsm}}"
VM="${VM:-GoldenGate}"
DISK="${DISK:-$ROOT/runtime/reims-ctl/vms/$VM/disk.qcow2}"
VM_DIR=$(dirname "$DISK")
WORK="$VM_DIR/work.qcow2"

progress() { echo "LSM_PROGRESS $1 $2 $3"; }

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
  if [ -n "$missing" ]; then
    echo "Missing inputs:$missing"
    exit 3
  fi
  echo "All inputs present."
  exit 0
fi

progress 2 preflight "Checking Golden Gate installer inputs"
if [ -n "$missing" ]; then
  echo "Golden Gate install cannot start; missing inputs:$missing" >&2
  echo "No VM was created and existing VMs were not modified." >&2
  exit 3
fi
if [ -e "$DISK" ]; then
  echo "Refusing to overwrite existing disk: $DISK" >&2
  exit 1
fi

progress 5 preparing "Preparing VM folder and disks for $VM"
mkdir -p "$VM_DIR" || exit 1
# Sizes match gg-run.sh disk selection in Recovery (target 85.9 GB,
# work 171.8 GB decimal); do not change one without the other.
qemu-img create -f qcow2 "$DISK" 80G >/dev/null || exit 1
qemu-img create -f qcow2 "$WORK" 160G >/dev/null || exit 1
if [ ! -f "$VM_DIR/vm.toml" ]; then
  cat > "$VM_DIR/vm.toml" <<EOF
name = "$VM"
profile = "q35-x86_64"
cpus = 8
memory_mib = 16384
disk = "$DISK"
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
ssh_port = 2223

[logs]
enabled = true
level = "info"

[q35]
opencore = "opencore.qcow2"
opencore_format = "qcow2"
firmware_code = "OVMF_CODE.fd"
firmware_vars = "OVMF_VARS.fd"
cpu_model = "Skylake-Client-noTSX-IBRS"
cpu_flags = "+ssse3,+sse4.2,+popcnt,+avx,+aes,+xsave,+xsaveopt,check"
disk_controller = "nvme"
disk_port = 3
EOF
fi

progress 10 assembly "Assembling macOS Golden Gate (existing VMs keep running)"
if [ -n "$BOOT_CMD" ]; then
  cmd=$(printf '%s' "$BOOT_CMD" | sed \
    -e "s|{vm}|$VM|g" -e "s|{root}|$ROOT|g" -e "s|{disk}|$DISK|g" \
    -e "s|{installer}|$INSTALLER|g" -e "s|{work}|$WORK|g")
  sh -c "$cmd"
  rc=$?
elif [ -x "$BOOT_SCRIPT" ]; then
  "$BOOT_SCRIPT" --vm "$VM" --root "$ROOT" --disk "$DISK" \
    --installer "$INSTALLER" --work "$WORK"
  rc=$?
else
  python3 "$BUNDLED_DRIVER" --vm "$VM" --root "$ROOT" --disk "$DISK" \
    --installer "$INSTALLER" --work "$WORK"
  rc=$?
fi
if [ "$rc" -ne 0 ]; then
  echo "Golden Gate assembly driver exited with code $rc; partial VM folder kept at $VM_DIR for diagnosis." >&2
  exit "$rc"
fi
progress 95 verifying "Verifying installed Golden Gate disk"
qemu-img check "$DISK" >/dev/null || { echo "installed disk failed qemu-img check: $DISK" >&2; exit 1; }
progress 100 done "macOS Golden Gate installed as $VM"
echo "Golden Gate VM '$VM' installed: $DISK"
