#!/bin/sh
# Build the Linux Subsystem for macOS runtime: the runtime control,
# the custom QEMU with the LSM graphics device, and the GPU library.
# It is built from the upstream graphics-runtime sources (see
# THIRD_PARTY_NOTICES.md for the upstream project and its license);
# their scripts/install-ctl.sh does the build and may ask to install
# distro packages / Rust via sudo/rustup.
#
# The runtime is kept under its own root so the daemon, CLI and
# provisioner agree on paths (the internal directory and binary
# names are upstream's and stay as they are):
#   $LSM_ROOT/runtime/reims-ctl/{qemu/current,vms,installers}
#   $LSM_ROOT/cache/cargo/bin/reims-ctl
# Override with LSM_ROOT, LSM_RUNTIME_SRC (checkout),
# LSM_RUNTIME_REPO. LSM_REIMS_SRC / LSM_REIMS_REPO still work.
set -eu

LSM_ROOT=${LSM_ROOT:-"${XDG_DATA_HOME:-$HOME/.local/share}/lsm"}
SRC=${LSM_RUNTIME_SRC:-${LSM_REIMS_SRC:-"$HOME/reims-vgpu"}}
REPO=${LSM_RUNTIME_REPO:-${LSM_REIMS_REPO:-"https://github.com/steelbrain/reims-vgpu"}}

if [ ! -d "$SRC/.git" ]; then
  git clone "$REPO" "$SRC"
fi

# LSM patches on the upstream checkout (idempotent): a VM's set
# refresh rate may stand above the host screen's (120 Hz guest on a
# 60 Hz panel; rootless presented FPS); the desktop window is
# titled "Linux Subsystem for macOS - <VM>", never steals focus
# when it appears, and every VM gets debounced auto-resolution
# on window move/resize by default (a fixed guest-resolution
# choice in Manager opts a VM out). See each patch.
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
    echo "upstream moved; refresh the patch, or set LSM_RUNTIME_SRC to a checkout it fits" >&2
    exit 1
  fi
done

mkdir -p "$LSM_ROOT/runtime" "$LSM_ROOT/cache/cargo"
cd "$SRC"
export XDG_DATA_HOME="$LSM_ROOT/runtime"
export XDG_CACHE_HOME="$LSM_ROOT/cache"
export CARGO_INSTALL_ROOT="$LSM_ROOT/cache/cargo"
scripts/install-ctl.sh --yes "$@"

echo "Linux Subsystem for macOS runtime installed under $LSM_ROOT"
echo "QEMU:      $LSM_ROOT/runtime/reims-ctl/qemu/current/bin/qemu-system-x86_64"
"$LSM_ROOT/cache/cargo/bin/reims-ctl" doctor || true
