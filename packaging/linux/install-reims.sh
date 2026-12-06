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

mkdir -p "$LSM_ROOT/runtime" "$LSM_ROOT/cache/cargo"
cd "$SRC"
export XDG_DATA_HOME="$LSM_ROOT/runtime"
export XDG_CACHE_HOME="$LSM_ROOT/cache"
export CARGO_INSTALL_ROOT="$LSM_ROOT/cache/cargo"
scripts/install-ctl.sh --yes "$@"

echo "reims-ctl: $LSM_ROOT/cache/cargo/bin/reims-ctl"
echo "QEMU:      $LSM_ROOT/runtime/reims-ctl/qemu/current/bin/qemu-system-x86_64"
"$LSM_ROOT/cache/cargo/bin/reims-ctl" doctor || true
