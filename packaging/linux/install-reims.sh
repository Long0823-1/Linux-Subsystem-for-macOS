#!/bin/sh
# Build the reims-vgpu runtime WSM uses on Linux: reims-ctl, the custom
# QEMU with the reims-graphics device, and the GPU library.
# Upstream: https://github.com/steelbrain/reims-vgpu (walkthrough:
# https://reims-vgpu.com/#walkthrough). Their scripts/install-ctl.sh does
# the build; it may ask to install distro packages / Rust via sudo/rustup.
#
# WSM keeps the runtime under its own root so the daemon, CLI and
# provisioner agree on paths:
#   $WSM_ROOT/runtime/reims-ctl/{qemu/current,vms,installers}
#   $WSM_ROOT/cache/cargo/bin/reims-ctl
# Override with WSM_ROOT, WSM_REIMS_SRC (checkout), WSM_REIMS_REPO.
set -eu

WSM_ROOT=${WSM_ROOT:-"${XDG_DATA_HOME:-$HOME/.local/share}/wsm"}
SRC=${WSM_REIMS_SRC:-"$HOME/reims-vgpu"}
REPO=${WSM_REIMS_REPO:-"https://github.com/steelbrain/reims-vgpu"}

if [ ! -d "$SRC/.git" ]; then
  git clone "$REPO" "$SRC"
fi

mkdir -p "$WSM_ROOT/runtime" "$WSM_ROOT/cache/cargo"
cd "$SRC"
export XDG_DATA_HOME="$WSM_ROOT/runtime"
export XDG_CACHE_HOME="$WSM_ROOT/cache"
export CARGO_INSTALL_ROOT="$WSM_ROOT/cache/cargo"
scripts/install-ctl.sh --yes "$@"

echo "reims-ctl: $WSM_ROOT/cache/cargo/bin/reims-ctl"
echo "QEMU:      $WSM_ROOT/runtime/reims-ctl/qemu/current/bin/qemu-system-x86_64"
"$WSM_ROOT/cache/cargo/bin/reims-ctl" doctor || true
