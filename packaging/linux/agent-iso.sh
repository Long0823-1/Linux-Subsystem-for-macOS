#!/bin/sh
# LSM guest-agent ISO for imported macOS disks.
#   agent-iso.sh build|mount|unmount|status
# The ISO carries the prebuilt lsm-guest-agent, LaunchAgent, session policy
# and an installer. macOS never auto-runs ISO content: installation runs
# either over SSH (lsm guest-agent install, once the guest is booted and
# Remote Login is on) or by double-clicking install.command in Finder
# (one explicit action). Building/mounting the ISO is automatic; running
# the installer inside macOS is not, and this script says so.
#
# Safety properties:
#  - build writes a unique temporary ISO in the target directory and
#    publishes it with an atomic rename; a failed build never clobbers or
#    truncates the previous ISO and leaves no temporaries behind.
#  - a sidecar manifest records the SHA-256 of every input; mount/status
#    detect a stale ISO (inputs changed since the build) and mount
#    rebuilds instead of silently reusing it.
#  - mount/unmount are idempotent: repeating them is a no-op success.
set -eu
ROOT=${LSM_ROOT:-${WSM_ROOT:-$HOME/.local/share/lsm}}
VM=${LSM_VM_NAME:-${WSM_VM_NAME:-lsm-default}}
ISO="$ROOT/agent/lsm-guest-agent.iso"
MANIFEST="$ISO.manifest"
if [ -n "${LSM_AGENT_SHARE:-}" ]; then
  SHARE=$LSM_AGENT_SHARE
else
  SHARE=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
  [ -d "$SHARE/guest-agent" ] || SHARE="$HOME/.local/share/lsm"
fi
REIMS=${LSM_RUNTIME_CTL:-${LSM_REIMS_CTL:-}}
if [ -z "$REIMS" ]; then
  for candidate in     "$ROOT/cache/cargo/bin/reims-ctl"     "$ROOT/runtime/reims-ctl/bin/reims-ctl"     "$ROOT/bin/reims-ctl"     "$HOME/.cargo/bin/reims-ctl"     "$HOME/.local/bin/reims-ctl"     "$HOME/.local/share/wsm/cache/cargo/bin/reims-ctl"; do
    if [ -x "$candidate" ]; then REIMS=$candidate; break; fi
  done
  [ -n "$REIMS" ] || REIMS=$(command -v reims-ctl || true)
fi
# reims-ctl locates VMs under XDG_DATA_HOME and its registry under
# XDG_CONFIG_HOME; LSM keeps both inside $ROOT. Set them explicitly so a
# stale daemon environment cannot point at another LSM root.
XDG_DATA_HOME="$ROOT/runtime"
XDG_CACHE_HOME="$ROOT/cache"
XDG_CONFIG_HOME="$ROOT/xdg-config"
export XDG_DATA_HOME XDG_CACHE_HOME XDG_CONFIG_HOME

# Register this VM folder if the registry is missing it (for example after
# importing/copying a VM folder by hand). The daemon/CLI repair stale
# same-name entries before invoking this script; this keeps standalone
# use working for the common missing-entry case.
register_vm() {
  vm_dir="$ROOT/runtime/reims-ctl/vms/$VM"
  [ -f "$vm_dir/vm.toml" ] || return 0
  registry="$XDG_CONFIG_HOME/reims-ctl/vms.toml"
  mkdir -p "$(dirname "$registry")"
  touch "$registry"
  grep -Fq "\"$vm_dir\"" "$registry" && return 0
  {
    printf '[[vm]]\n'
    printf 'name = "%s"\n' "$VM"
    printf 'dir = "%s"\n' "$vm_dir"
  } >> "$registry"
}
register_vm
require_reims() {
  [ -n "$REIMS" ] && [ -x "$REIMS" ] && return 0
  echo "LSM runtime component is missing in $ROOT. Re-run the LSM installer, or import the VM from its LSM root so the runtime assets are carried over, then try again." >&2
  return 1
}

# Input files whose content ends up on the ISO (relative to $SHARE).
inputs() {
  printf '%s\n' \
    "guest-agent/lsm-guest-agent" \
    "guest-agent/lsm-guest-agent-legacy" \
    "guest-agent/com.lsm.guestagent.plist" \
    "guest-agent/lsm-session-policy.sh" \
    "guest-agent/install-in-guest-linux.sh" \
    "guest-agent/lsm_guest_agent.m" \
    "guest-agent/lsm-tcc-grant.sh" \
    "guest-agent/lsm-offline-repair.sh" \
    "guest/lsm-arm64-fixer.sh" \
    "guest/lsm-arm64-preparer.py" \
    "guest/lsm-arm64-watcher.py" \
    "guest/lsm_arm64_common.py" \
    "guest/install-arm64-preparer.sh" \
    "guest-agent/lsm-arm64-launcher" \
    "guest-agent/hao-embed-toolchain.tar.gz" \
    "guest-agent/Info.plist" \
    "manager/lsm.png" \
    "VERSION"
}

# Print a manifest of the current inputs; missing optional files are
# recorded as absent so their later appearance also marks the ISO stale.
current_manifest() {
  inputs | while IFS= read -r f; do
    if [ -f "$SHARE/$f" ]; then
      if command -v sha256sum >/dev/null 2>&1; then
        printf '%s  %s\n' "$(sha256sum "$SHARE/$f" | cut -d' ' -f1)" "$f"
      else
        printf 'size:%s mtime:%s  %s\n' \
          "$(wc -c < "$SHARE/$f")" \
          "$(stat -c %Y "$SHARE/$f" 2>/dev/null || stat -f %m "$SHARE/$f")" "$f"
      fi
    else
      printf 'absent  %s\n' "$f"
    fi
  done
  # The installer texts generated below are part of the ISO too.
  if command -v sha256sum >/dev/null 2>&1 && [ -f "$0" ]; then
    printf '%s  agent-iso.sh\n' "$(sha256sum "$0" | cut -d' ' -f1)"
  fi
}

# fresh | stale | not-built
iso_state() {
  [ -f "$ISO" ] || { echo not-built; return; }
  [ -f "$MANIFEST" ] || { echo stale; return; }
  if [ "$(current_manifest)" = "$(cat "$MANIFEST")" ]; then
    echo fresh
  else
    echo stale
  fi
}

build() {
  [ -f "$SHARE/guest-agent/lsm-guest-agent" ] || {
    echo "prebuilt lsm-guest-agent not found in $SHARE/guest-agent" >&2
    exit 1; }
  for f in com.lsm.guestagent.plist lsm-session-policy.sh \
           lsm-tcc-grant.sh install-in-guest-linux.sh; do
    [ -f "$SHARE/guest-agent/$f" ] || {
      echo "guest-agent file not found: $SHARE/guest-agent/$f" >&2; exit 1; }
  done
  command -v bsdtar >/dev/null 2>&1 || command -v xorriso >/dev/null 2>&1 || {
    echo "bsdtar or xorriso is required to build the ISO" >&2; exit 1; }

  mkdir -p "$ROOT/agent"
  stage=$(mktemp -d)
  tmp_iso=$(mktemp "$ROOT/agent/.lsm-guest-agent.iso.tmp.XXXXXX")
  tmp_manifest=$(mktemp "$ROOT/agent/.lsm-guest-agent.iso.manifest.tmp.XXXXXX")
  # On any failure the temporaries are removed and the previous ISO (if
  # any) is left byte-identical; on success they have been renamed away.
  trap 'rm -rf "$stage"; rm -f "$tmp_iso" "$tmp_manifest"' EXIT
  trap 'exit 130' INT
  trap 'exit 143' TERM

  mkdir -p "$stage/LSM Guest Agent"
  cp "$SHARE/guest-agent/lsm-guest-agent" "$stage/LSM Guest Agent/"
  cp "$SHARE/guest-agent/lsm-guest-agent-legacy" "$stage/LSM Guest Agent/" 2>/dev/null || true
  cp "$SHARE/guest-agent/com.lsm.guestagent.plist" "$stage/LSM Guest Agent/"
  cp "$SHARE/guest-agent/lsm-session-policy.sh" "$stage/LSM Guest Agent/"
  cp "$SHARE/guest-agent/install-in-guest-linux.sh" "$stage/LSM Guest Agent/"
  cp "$SHARE/guest-agent/lsm_guest_agent.m" "$stage/LSM Guest Agent/" 2>/dev/null || true
  cp "$SHARE/guest-agent/lsm-tcc-grant.sh" "$stage/LSM Guest Agent/"
  cp "$SHARE/guest-agent/lsm-offline-repair.sh" "$stage/LSM Guest Agent/" 2>/dev/null || true
  cp "$SHARE/guest/lsm-arm64-fixer.sh" "$stage/LSM Guest Agent/" 2>/dev/null || true
  cp "$SHARE/guest/lsm-arm64-preparer.py" "$stage/LSM Guest Agent/" 2>/dev/null || true
  cp "$SHARE/guest/lsm-arm64-watcher.py" "$stage/LSM Guest Agent/" 2>/dev/null || true
  cp "$SHARE/guest/lsm_arm64_common.py" "$stage/LSM Guest Agent/" 2>/dev/null || true
  cp "$SHARE/guest/install-arm64-preparer.sh" "$stage/LSM Guest Agent/" 2>/dev/null || true
  cp "$SHARE/guest-agent/lsm-arm64-launcher" "$stage/LSM Guest Agent/" 2>/dev/null || true
  cp "$SHARE/guest-agent/hao-embed-toolchain.tar.gz" "$stage/LSM Guest Agent/" 2>/dev/null || true
  cp "$SHARE/guest-agent/Info.plist" "$stage/LSM Guest Agent/" 2>/dev/null || true
  cp "$SHARE/manager/lsm.png" "$stage/LSM Guest Agent/" 2>/dev/null || true
  printf 'Linux Subsystem for macOS guest agent\nversion: %s\nbuilt: %s\n' \
    "$(cat "$SHARE/VERSION" 2>/dev/null || echo dev)" "$(date -u +%FT%TZ)" \
    > "$stage/LSM Guest Agent/VERSION.txt"
  cat > "$stage/install.command" <<'EOS'
#!/bin/sh
# LSM guest agent installer (imported macOS). Idempotent: safe to re-run.
set -eu
DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
sh "$DIR/LSM Guest Agent/install-in-guest-linux.sh"
echo "Enabling auto-login / sleep suppression (sudo prompt may follow)..."
sh "$HOME/.local/share/lsm/lsm-session-policy.sh" enable || true
echo "Done. The installer above reports screen_recording_grant=granted or"
echo "needs_user. The grant covers Screen Recording, Accessibility and"
echo "PostEvent (mouse/keyboard input) for the same agent identity"
echo "(com.lsm.guestagent) that fresh installs use. If needs_user, either"
echo "run 'lsm guest-agent install' on the Linux host (SSH; grants"
echo "automatically via one temporary csr-active-config=0x02 boot,"
echo "restored afterwards) or allow lsm-guest-agent in System Settings >"
echo "Privacy & Security > Screen & System Audio Recording and Accessibility."
echo "Then use Refresh apps in the LSM Manager to fetch the installed"
echo "app list and icons. (LSM Manager also has Repair guest integration:"
echo "one Recovery restart that grants permissions and enables Remote"
echo "Login without a macOS password.)"
EOS
  chmod +x "$stage/install.command"
  cat > "$stage/README.txt" <<'EOS'
Linux Subsystem for macOS — guest agent for imported macOS.
Double-click install.command, or let LSM install over SSH
(lsm guest-agent install, after enabling Remote Login in macOS).
macOS does not auto-run ISO content, so one of those two actions is needed.
The installer grants Screen Recording, Accessibility and PostEvent for
lsm-guest-agent (com.lsm.guestagent), enables auto-login and sleep
suppression, and matches the agent version fresh installs receive.
EOS
  # Build into the temporary file, never directly over $ISO. Remove the
  # mktemp placeholder first: xorriso refuses to overwrite an existing file.
  rm -f "$tmp_iso"
  if command -v bsdtar >/dev/null 2>&1; then
    bsdtar --format iso9660 --options 'iso9660:volume-id=LSM_AGENT' \
      -cf "$tmp_iso" -C "$stage" .
  else
    xorriso -as mkisofs -V LSM_AGENT -o "$tmp_iso" "$stage"
  fi
  [ -s "$tmp_iso" ] || { echo "ISO build produced an empty file" >&2; exit 1; }
  current_manifest > "$tmp_manifest"
  chmod 644 "$tmp_iso" "$tmp_manifest"
  # Atomic publish (same directory): readers see the old or the new ISO,
  # never a partial one. Manifest second: a crash between the two leaves
  # the ISO marked stale, which forces a rebuild rather than stale reuse.
  mv -f "$tmp_iso" "$ISO"
  mv -f "$tmp_manifest" "$MANIFEST"
  trap - EXIT INT TERM
  rm -rf "$stage"
  echo "built $ISO"
}

# mounted | not-mounted | unknown (reims-ctl unavailable / VM not found)
mount_state() {
  show=$("$REIMS" show "$VM" 2>/dev/null) || { echo unknown; return; }
  case "$show" in
    *lsm-guest-agent.iso*) echo mounted ;;
    *) echo not-mounted ;;
  esac
}

# reims-ctl insert replaces vm.toml installer= with the ISO path, displacing
# whatever installer image was configured before. Remember it on mount and
# put it back on unmount, so mounting the agent ISO is not destructive.
SAVED_INSTALLER_FILE="$ROOT/agent/installer-before-agent-iso.$VM"
current_installer() {
  toml="$ROOT/runtime/reims-ctl/vms/$VM/vm.toml"
  [ -f "$toml" ] || return 0
  sed -n 's/^[[:space:]]*installer[[:space:]]*=[[:space:]]*"\(.*\)"[[:space:]]*$/\1/p' \
    "$toml" | head -1
}
remember_installer() {
  [ -f "$SAVED_INSTALLER_FILE" ] && return 0
  cur=$(current_installer)
  case "$cur" in
    ""|*lsm-guest-agent.iso) return 0 ;;
  esac
  mkdir -p "$ROOT/agent"
  printf '%s\n' "$cur" > "$SAVED_INSTALLER_FILE"
  echo "remembered previous installer for restore on unmount: $cur"
}
restore_installer() {
  [ -f "$SAVED_INSTALLER_FILE" ] || return 0
  saved=$(cat "$SAVED_INSTALLER_FILE")
  if [ -z "$saved" ] || [ "$saved" = "$ISO" ]; then
    rm -f "$SAVED_INSTALLER_FILE"; return 0
  fi
  if "$REIMS" insert "$VM" "$saved"; then
    rm -f "$SAVED_INSTALLER_FILE"
    echo "restored previous installer on $VM: $saved (applies at next VM start)"
    return 0
  fi
  echo "failed to restore previous installer $saved on $VM; kept $SAVED_INSTALLER_FILE for retry" >&2
  return 1
}

mount_iso() {
  require_reims || return 1
  state=$(iso_state)
  if [ "$state" != fresh ]; then
    echo "agent ISO is $state; rebuilding before mount"
    build
  fi
  if [ "$(mount_state)" = mounted ]; then
    echo "agent ISO already mounted on $VM (applies at next VM start)"
    return 0
  fi
  remember_installer
  if ! "$REIMS" insert "$VM" "$ISO"; then
    # Idempotency: if the insert raced an existing mount, that is success.
    if [ "$(mount_state)" = mounted ]; then
      echo "agent ISO already mounted on $VM (applies at next VM start)"
      return 0
    fi
    echo "failed to mount agent ISO on $VM" >&2
    return 1
  fi
  echo "mounted $ISO on $VM (applies at next VM start)"
  echo "macOS does not auto-run the ISO. After the guest boots, either run"
  echo "'lsm guest-agent install' (SSH; needs Remote Login + LSM_GUEST_SSH_TARGET)"
  echo "or double-click install.command on the LSM_AGENT volume in Finder."
}

unmount_iso() {
  require_reims || return 1
  if [ "$(mount_state)" = not-mounted ]; then
    echo "agent ISO already ejected from $VM"
    restore_installer
    return $?
  fi
  if ! "$REIMS" eject "$VM"; then
    if [ "$(mount_state)" = not-mounted ]; then
      echo "agent ISO already ejected from $VM"
      restore_installer
      return $?
    fi
    echo "failed to eject agent ISO from $VM" >&2
    return 1
  fi
  echo "ejected agent ISO from $VM"
  restore_installer
}

status_iso() {
  state=$(iso_state)
  echo "iso: $ISO"
  echo "state: $state"
  if [ "$state" = stale ]; then
    echo "note: inputs changed since this ISO was built; 'mount' rebuilds it"
  fi
  echo "vm: $VM"
  echo "mounted: $(mount_state) (mount applies at next VM start)"
  if [ -f "$SAVED_INSTALLER_FILE" ]; then
    echo "previous installer (restored on unmount): $(cat "$SAVED_INSTALLER_FILE")"
  fi
  echo "auto-run in macOS: no (macOS never auto-runs ISO content)"
  echo "install routes: 'lsm guest-agent install' over SSH (Remote Login +"
  echo "  LSM_GUEST_SSH_TARGET), or double-click install.command on LSM_AGENT"
}

case "${1:-status}" in
  build) build ;;
  mount) mount_iso ;;
  unmount) unmount_iso ;;
  status) status_iso ;;
  *) echo "usage: agent-iso.sh build|mount|unmount|status" >&2; exit 2 ;;
esac
