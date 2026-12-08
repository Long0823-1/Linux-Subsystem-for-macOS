# shellcheck shell=sh
# Preserve user settings across LSM reinstall/update.
#
# Normal installs only replace program files. Before installing, this
# helper snapshots the small configuration files that carry user choices
# (storage root, current VM, display mode, resources, SIP state, Mac Apps,
# shortcuts, service/desktop customisations and per-VM metadata). After
# installing it verifies those files and restores anything that went
# missing or was unexpectedly overwritten. VM disks are never copied or
# touched. A reset happens only when LSM_RESET_SETTINGS=1 is explicit.

LSM_SETTINGS_BACKUP_DIR=${LSM_SETTINGS_BACKUP_DIR:-}
LSM_SETTINGS_MANIFEST=""
LSM_SETTINGS_ROOT=""
LSM_SETTINGS_COUNT=0

lsm_settings_home() { printf '%s' "${HOME:-}"; }
lsm_settings_config_home() { printf '%s' "${XDG_CONFIG_HOME:-$HOME/.config}"; }
lsm_settings_data_home() { printf '%s' "${XDG_DATA_HOME:-$HOME/.local/share}"; }
lsm_settings_state_home() { printf '%s' "${XDG_STATE_HOME:-$HOME/.local/state}"; }

lsm_settings_resolve_root() {
  if [ -n "${LSM_ROOT:-}" ]; then printf '%s' "$LSM_ROOT"; return; fi
  if [ -n "${WSM_ROOT:-}" ]; then printf '%s' "$WSM_ROOT"; return; fi
  _cfg=$(lsm_settings_config_home)
  for _name in lsm wsm; do
    if [ -f "$_cfg/$_name/root.txt" ]; then
      IFS= read -r _root < "$_cfg/$_name/root.txt" || _root=""
      if [ -n "$_root" ]; then printf '%s' "$_root"; return; fi
    fi
  done
  _data=$(lsm_settings_data_home)
  if [ -e "$_data/lsm" ] || [ ! -e "$_data/wsm" ]; then
    printf '%s' "$_data/lsm"
  else
    printf '%s' "$_data/wsm"
  fi
}

lsm_settings_desktop_dir() {
  if [ -n "${XDG_DESKTOP_DIR:-}" ]; then printf '%s' "$XDG_DESKTOP_DIR"; return; fi
  _cfg="$HOME/.config/user-dirs.dirs"
  if [ -f "$_cfg" ]; then
    _line=$(grep '^XDG_DESKTOP_DIR=' "$_cfg" 2>/dev/null | tail -n 1 || true)
    _value=${_line#XDG_DESKTOP_DIR=}
    _value=$(printf '%s' "$_value" | sed 's/^"//; s/"$//')
    case "$_value" in
      '$HOME'*) printf '%s%s' "$HOME" "${_value#\$HOME}"; return ;;
      /*) printf '%s' "$_value"; return ;;
    esac
  fi
  printf '%s' "$HOME/Desktop"
}

lsm_settings_hash() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$1" 2>/dev/null | awk '{print $1}'
  else
    cksum "$1" 2>/dev/null | awk '{print $1"-"$2}'
  fi
}

lsm_settings_add_file() {
  _file=$1
  [ -f "$_file" ] && [ ! -L "$_file" ] || return 0
  # Configuration only: never snapshot VM disks or other large payloads.
  _size=$(wc -c < "$_file" 2>/dev/null || echo 0)
  [ "$_size" -le 10485760 ] 2>/dev/null || return 0
  case "
$(cat "$LSM_SETTINGS_MANIFEST" 2>/dev/null)
" in
    *"
"*" $_file
"*) return 0 ;;
  esac
  _hash=$(lsm_settings_hash "$_file")
  [ -n "$_hash" ] || return 0
  _rel=${_file#/}
  mkdir -p "$LSM_SETTINGS_BACKUP_DIR/files/$(dirname "$_rel")"
  cp -p "$_file" "$LSM_SETTINGS_BACKUP_DIR/files/$_rel" || return 0
  printf '%s %s\n' "$_hash" "$_file" >> "$LSM_SETTINGS_MANIFEST"
  LSM_SETTINGS_COUNT=$((LSM_SETTINGS_COUNT + 1))
}

lsm_settings_add_tree() {
  _dir=$1
  [ -d "$_dir" ] || return 0
  find "$_dir" -type f -size -10485761c -print 2>/dev/null |
  while IFS= read -r _file; do
    # The loop runs in a subshell in some shells; append through the
    # manifest directly instead of relying on the counter here.
    _hash=$(lsm_settings_hash "$_file")
    [ -n "$_hash" ] || continue
    grep -Fqx "$_hash $_file" "$LSM_SETTINGS_MANIFEST" 2>/dev/null && continue
    _rel=${_file#/}
    mkdir -p "$LSM_SETTINGS_BACKUP_DIR/files/$(dirname "$_rel")"
    cp -p "$_file" "$LSM_SETTINGS_BACKUP_DIR/files/$_rel" || continue
    printf '%s %s\n' "$_hash" "$_file" >> "$LSM_SETTINGS_MANIFEST"
  done
}

lsm_settings_collect() {
  _cfg=$(lsm_settings_config_home)
  _data=$(lsm_settings_data_home)
  _desktop=$(lsm_settings_desktop_dir)
  LSM_SETTINGS_ROOT=$(lsm_settings_resolve_root)

  lsm_settings_add_file "$_cfg/lsm/root.txt"
  lsm_settings_add_file "$_cfg/wsm/root.txt"
  lsm_settings_add_file "$_cfg/mimeapps.list"
  lsm_settings_add_file "$_cfg/systemd/user/lsmd.service"
  lsm_settings_add_file "$_data/applications/lsm.desktop"
  lsm_settings_add_file "$_data/applications/lsm-open.desktop"
  lsm_settings_add_file "$_data/icons/hicolor/256x256/apps/lsm.png"

  # Runtime configuration: linux-settings.txt (current VM, display mode,
  # CPU/memory, UI scale, idle/auto-start), apps.json (Mac Apps), SIP
  # state, storage markers, fresh-install state and the guest SSH key.
  lsm_settings_add_tree "$LSM_SETTINGS_ROOT/runtime/config"
  lsm_settings_add_file "$LSM_SETTINGS_ROOT/xdg-config/reims-ctl/vms.toml"

  # Per-VM metadata only. Disks, OpenCore and NVRAM stay in place and are
  # never overwritten by an install; their settings files are snapshotted.
  for _vm in "$LSM_SETTINGS_ROOT"/runtime/reims-ctl/vms/*; do
    [ -d "$_vm" ] || continue
    for _name in lsm-settings.conf lsm-vm.json vm.toml lsm-import-state.conf; do
      lsm_settings_add_file "$_vm/$_name"
    done
  done

  # Generated Mac-app and Manager shortcuts, including user edits.
  for _dir in "$_data/applications" "$_desktop"; do
    [ -d "$_dir" ] || continue
    for _file in "$_dir"/lsm*.desktop "$_dir"/"Linux Subsystem for macOS"*.desktop; do
      [ -f "$_file" ] || continue
      if grep -q '^X-LSM-' "$_file" 2>/dev/null; then
        lsm_settings_add_file "$_file"
      fi
    done
  done

  # Isolated-instance entry points created by installer.sh.
  for _file in "$HOME"/lsm-*.env; do
    [ -f "$_file" ] && lsm_settings_add_file "$_file"
  done
  for _file in "$HOME"/.local/bin/lsm-*; do
    [ -f "$_file" ] || continue
    case "$(basename "$_file")" in
      lsm|lsmd|lsmlaunch) ;;
      *) grep -q 'Linux Subsystem for macOS isolated instance' "$_file" 2>/dev/null &&
           lsm_settings_add_file "$_file" ;;
    esac
  done
}

lsm_settings_summary_value() {
  _key=$1
  _file="$LSM_SETTINGS_ROOT/runtime/config/linux-settings.txt"
  [ -f "$_file" ] || return 0
  sed -n "s/^$_key=//p" "$_file" | tail -n 1
}

lsm_preserve_begin() {
  [ -n "${HOME:-}" ] || return 0
  if [ -z "$LSM_SETTINGS_BACKUP_DIR" ]; then
    _stamp=$(date +%Y%m%d-%H%M%S)
    LSM_SETTINGS_BACKUP_DIR="$(lsm_settings_state_home)/lsm/settings-backups/$_stamp"
    _n=1
    while [ -e "$LSM_SETTINGS_BACKUP_DIR" ]; do
      LSM_SETTINGS_BACKUP_DIR="$(lsm_settings_state_home)/lsm/settings-backups/$_stamp-$_n"
      _n=$((_n + 1))
    done
  fi
  mkdir -p "$LSM_SETTINGS_BACKUP_DIR/files"
  chmod 700 "$LSM_SETTINGS_BACKUP_DIR" 2>/dev/null || true
  LSM_SETTINGS_MANIFEST="$LSM_SETTINGS_BACKUP_DIR/manifest.txt"
  : > "$LSM_SETTINGS_MANIFEST"
  LSM_SETTINGS_COUNT=0
  lsm_settings_collect
  LSM_SETTINGS_COUNT=$(wc -l < "$LSM_SETTINGS_MANIFEST" | tr -d ' ')
  if [ "$LSM_SETTINGS_COUNT" -gt 0 ]; then
    _current=$(lsm_settings_summary_value current_vm)
    _display=$(lsm_settings_summary_value display_mode)
    echo "Preserving existing LSM settings ($LSM_SETTINGS_COUNT files; root: $LSM_SETTINGS_ROOT${_current:+; current VM: $_current}${_display:+; display mode: $_display})."
    echo "Settings backup: $LSM_SETTINGS_BACKUP_DIR"
  else
    echo "No existing LSM settings found; installing with defaults."
  fi
  export LSM_SETTINGS_BACKUP_DIR LSM_SETTINGS_ROOT
}

lsm_settings_mutable() {
  case "$1" in
    */.config/mimeapps.list|*/.config/systemd/user/lsmd.service|\
    */applications/lsm.desktop|*/applications/lsm-open.desktop|\
    */applications/lsm-*.desktop|*"Linux Subsystem for macOS"*.desktop|\
    */icons/hicolor/256x256/apps/lsm.png)
      return 0 ;;
    *) return 1 ;;
  esac
}

lsm_preserve_finish() {
  [ -n "$LSM_SETTINGS_MANIFEST" ] && [ -f "$LSM_SETTINGS_MANIFEST" ] || return 0
  _restored=0
  while read -r _hash _file; do
    [ -n "$_file" ] || continue
    _rel=${_file#/}
    _backup="$LSM_SETTINGS_BACKUP_DIR/files/$_rel"
    [ -f "$_backup" ] || continue
    if [ ! -f "$_file" ]; then
      mkdir -p "$(dirname "$_file")"
      cp -p "$_backup" "$_file" && _restored=$((_restored + 1))
    elif ! lsm_settings_mutable "$_file" &&
         [ "$(lsm_settings_hash "$_file")" != "$_hash" ]; then
      cp -p "$_backup" "$_file" && _restored=$((_restored + 1))
    fi
  done < "$LSM_SETTINGS_MANIFEST"
  if [ "$LSM_SETTINGS_COUNT" -gt 0 ]; then
    _current=$(lsm_settings_summary_value current_vm)
    _display=$(lsm_settings_summary_value display_mode)
    echo "Existing LSM settings preserved (root: $LSM_SETTINGS_ROOT${_current:+; current VM: $_current}${_display:+; display mode: $_display}; restored $_restored file(s) if needed)."
  fi
}

# Explicit reset only. The snapshot taken by lsm_preserve_begin remains as
# the backup; VM disks/OpenCore/NVRAM and per-VM metadata are kept.
lsm_reset_settings() {
  [ -n "$LSM_SETTINGS_MANIFEST" ] || lsm_preserve_begin
  _cfg=$(lsm_settings_config_home)
  _data=$(lsm_settings_data_home)
  echo "Resetting LSM settings explicitly (backup: $LSM_SETTINGS_BACKUP_DIR)."
  rm -f "$_cfg/lsm/root.txt" "$_cfg/wsm/root.txt" \
        "$_cfg/systemd/user/lsmd.service" \
        "$_data/applications/lsm.desktop" \
        "$_data/applications/lsm-open.desktop"
  rm -rf "$LSM_SETTINGS_ROOT/runtime/config"
  rm -f "$LSM_SETTINGS_ROOT/xdg-config/reims-ctl/vms.toml"
  LSM_SETTINGS_COUNT=0
  : > "$LSM_SETTINGS_MANIFEST"
}

# Install a generated user file without discarding user edits: keep the
# existing file and update only the executable line. Missing files are
# created from the packaged template.
lsm_install_preserving_user_file() {
  _src=$1; _dest=$2; _key=$3; _value=$4
  mkdir -p "$(dirname "$_dest")"
  if [ -f "$_dest" ]; then
    _tmp="$_dest.tmp-lsm-$$"
    if grep -q "^$_key=" "$_dest"; then
      # Update only the executable token; keep user-added arguments and
      # every other line exactly as it was.
      awk -v key="$_key" -v value="$_value" '
        BEGIN { done=0 }
        !done && index($0, key "=") == 1 {
          rest=substr($0, length(key)+2)
          sub(/^[^ \t]+/, value, rest)
          print key "=" rest; done=1; next
        }
        { print }
      ' "$_dest" > "$_tmp"
    else
      cp -p "$_dest" "$_tmp"
      printf '%s=%s\n' "$_key" "$_value" >> "$_tmp"
    fi
    chmod --reference="$_dest" "$_tmp" 2>/dev/null || true
    mv "$_tmp" "$_dest"
  elif [ -f "$_src" ]; then
    sed "s|^$_key=.*|$_key=$_value|" "$_src" > "$_dest"
  fi
}

# Linux login must not auto-start LSM unless the user explicitly
# turned auto-start on in the Manager (auto_start=on in the runtime
# linux-settings.txt). Install/reinstall never enables the systemd
# user service and removes LSM autostart desktop entries, so an
# update cannot revive login autostart. Manual start (Manager/CLI)
# and the Manager opt-in toggle keep working.
lsm_enforce_no_login_autostart() {
  _root=$(lsm_settings_resolve_root 2>/dev/null || true)
  if [ -n "$_root" ] && [ -f "$_root/runtime/config/linux-settings.txt" ] && \
     grep -q '^auto_start=on$' "$_root/runtime/config/linux-settings.txt"; then
    return 0 # explicit user opt-in: leave service state alone
  fi
  if command -v systemctl >/dev/null 2>&1; then
    systemctl --user disable lsmd.service >/dev/null 2>&1 || true
  fi
  _autostart="$(lsm_settings_config_home)/autostart"
  for _entry in lsm.desktop LsmManager.desktop lsmd.desktop \
      linux-subsystem-for-macos.desktop; do
    if [ -f "$_autostart/$_entry" ] && \
       grep -qiE 'lsm|Linux Subsystem for macOS' "$_autostart/$_entry"; then
      rm -f "$_autostart/$_entry"
    fi
  done
}
