#!/bin/sh
# Build the reims-vgpu runtime used on Linux: reims-ctl, the custom
# QEMU with the reims-graphics device, and the GPU library.
# Upstream: https://github.com/steelbrain/reims-vgpu (walkthrough:
# https://reims-vgpu.com/#walkthrough). Their scripts/install-ctl.sh does
# the build; it may ask to install distro packages / Rust via sudo/rustup.
#
# The runtime is kept under its own root so the daemon, CLI and
# provisioner agree on paths:
#   $LSM_ROOT/runtime/reims-ctl/{qemu/current,vms,installers}
#   $LSM_ROOT/cache/cargo/bin/reims-ctl
# Override with LSM_ROOT, LSM_REIMS_SRC (checkout), LSM_REIMS_REPO.
set -eu

LSM_ROOT=${LSM_ROOT:-"${XDG_DATA_HOME:-$HOME/.local/share}/lsm"}
SRC=${LSM_REIMS_SRC:-"$HOME/reims-vgpu"}
REPO=${LSM_REIMS_REPO:-"https://github.com/steelbrain/reims-vgpu"}

if [ ! -d "$SRC/.git" ]; then
  git clone "$REPO" "$SRC"
fi

# LSM patches on the upstream checkout (idempotent): a VM's set refresh
# rate may stand above the host screen's, so the guest display can run
# at 120 Hz on a 60 Hz panel (rootless presented FPS; see the patch).
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
for patch in "$SCRIPT_DIR"/patches/*.patch; do
  [ -f "$patch" ] || continue
  if git -C "$SRC" apply --reverse --check "$patch" 2>/dev/null; then
    echo "patch already applied: $(basename "$patch")"
  elif git -C "$SRC" apply --check "$patch" 2>/dev/null; then
    git -C "$SRC" apply "$patch"
    echo "patch applied: $(basename "$patch")"
  else
    echo "error: $patch neither applies nor is already applied in $SRC" >&2
    echo "upstream moved; refresh the patch, or set LSM_REIMS_SRC to a checkout it fits" >&2
    exit 1
  fi
done

mkdir -p "$LSM_ROOT/runtime" "$LSM_ROOT/cache/cargo"
cd "$SRC"
export XDG_DATA_HOME="$LSM_ROOT/runtime"
export XDG_CACHE_HOME="$LSM_ROOT/cache"
export CARGO_INSTALL_ROOT="$LSM_ROOT/cache/cargo"
scripts/install-ctl.sh --yes "$@"

echo "reims-ctl: $LSM_ROOT/cache/cargo/bin/reims-ctl"
echo "QEMU:      $LSM_ROOT/runtime/reims-ctl/qemu/current/bin/qemu-system-x86_64"
"$LSM_ROOT/cache/cargo/bin/reims-ctl" doctor || true
