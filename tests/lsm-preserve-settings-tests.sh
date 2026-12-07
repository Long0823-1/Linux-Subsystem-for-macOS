#!/bin/sh
# Reinstall/update must preserve user settings; reset is explicit only.
set -eu
HELPER=${1:?usage: lsm-preserve-settings-tests.sh <preserve-settings.sh>}
fail() { echo "FAIL: $*" >&2; exit 1; }
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
export HOME="$T/home"
export XDG_CONFIG_HOME="$HOME/.config"
export XDG_DATA_HOME="$HOME/.local/share"
export XDG_STATE_HOME="$HOME/.local/state"
export XDG_DESKTOP_DIR="$HOME/Desktop"
unset LSM_ROOT WSM_ROOT || true

ROOT="$HOME/LSM/LSM-Runtime"
mkdir -p "$XDG_CONFIG_HOME/lsm" "$XDG_CONFIG_HOME/systemd/user" \
  "$XDG_DATA_HOME/applications" "$XDG_DATA_HOME/icons/hicolor/256x256/apps" \
  "$HOME/Desktop" "$ROOT/runtime/config/sip" \
  "$ROOT/runtime/reims-ctl/vms/Tahoe" "$ROOT/xdg-config/reims-ctl"
printf '%s\n' "$ROOT" > "$XDG_CONFIG_HOME/lsm/root.txt"
cat > "$ROOT/runtime/config/linux-settings.txt" <<'EOF'
cpus=32
ram_mb=12288
ui_scale=125
idle_shutdown=on
auto_start=on
display_mode=desktop
current_vm=Tahoe
future_setting=keep-me
EOF
echo '{"apps":["Safari"]}' > "$ROOT/runtime/config/apps.json"
echo 'csr=0xFFF' > "$ROOT/runtime/config/sip/Tahoe.conf"
echo 'mounted=true' > "$ROOT/runtime/config/agent-iso.conf"
echo 'display_mode=desktop' > "$ROOT/runtime/reims-ctl/vms/Tahoe/lsm-settings.conf"
echo '{"name":"Tahoe"}' > "$ROOT/runtime/reims-ctl/vms/Tahoe/lsm-vm.json"
echo 'name = "Tahoe"' > "$ROOT/runtime/reims-ctl/vms/Tahoe/vm.toml"
echo '[[vm]]' > "$ROOT/xdg-config/reims-ctl/vms.toml"
cat > "$XDG_DATA_HOME/applications/lsm.desktop" <<'EOF'
[Desktop Entry]
Name=My LSM
Exec=/old/LsmManager --custom
X-Custom=yes
EOF
cat > "$XDG_CONFIG_HOME/systemd/user/lsmd.service" <<'EOF'
[Service]
ExecStart=/old/lsmd --custom
Environment=FOO=bar
EOF
cat > "$HOME/Desktop/Linux Subsystem for macOS.desktop" <<'EOF'
[Desktop Entry]
Name=Linux Subsystem for macOS
Exec=/old/LsmManager
X-LSM-Manager=true
X-Custom=shortcut
EOF
echo custom-icon > "$XDG_DATA_HOME/icons/hicolor/256x256/apps/lsm.png"
echo 'export LSM_MANAGER_PORT=29999' > "$HOME/lsm-user-verify.env"

# Simulate a reinstall that clobbers/deletes settings and generated files.
. "$HELPER"
lsm_preserve_begin > "$T/begin.log"
out=$(cat "$T/begin.log")
echo "$LSM_SETTINGS_BACKUP_DIR" > "$T/backup-dir"
echo "$out" | grep -q 'Preserving existing LSM settings' || fail "preserve log missing: $out"
echo "$out" | grep -q 'current VM: Tahoe' || fail "current VM not reported"
echo "$out" | grep -q 'display mode: desktop' || fail "display mode not reported"
BACKUP=$(cat "$T/backup-dir")
[ -f "$BACKUP/manifest.txt" ] || fail "backup manifest missing"

echo reset > "$ROOT/runtime/config/linux-settings.txt"
rm "$ROOT/runtime/config/apps.json" "$XDG_CONFIG_HOME/lsm/root.txt"
lsm_install_preserving_user_file /nonexistent "$XDG_DATA_HOME/applications/lsm.desktop" Exec "$HOME/.local/bin/LsmManager"
lsm_install_preserving_user_file /nonexistent "$XDG_CONFIG_HOME/systemd/user/lsmd.service" ExecStart "$HOME/.local/bin/lsmd"
lsm_preserve_finish > "$T/finish.log"
out=$(cat "$T/finish.log")
echo "$out" | grep -q 'Existing LSM settings preserved' || fail "finish log missing: $out"
grep -q '^current_vm=Tahoe$' "$ROOT/runtime/config/linux-settings.txt" || fail "current VM reset"
grep -q '^display_mode=desktop$' "$ROOT/runtime/config/linux-settings.txt" || fail "display mode reset"
grep -q '^future_setting=keep-me$' "$ROOT/runtime/config/linux-settings.txt" || fail "unknown setting lost"
grep -q Safari "$ROOT/runtime/config/apps.json" || fail "Mac Apps lost"
[ "$(cat "$XDG_CONFIG_HOME/lsm/root.txt")" = "$ROOT" ] || fail "storage root lost"
grep -q '^Name=My LSM$' "$XDG_DATA_HOME/applications/lsm.desktop" || fail "desktop customisation lost"
grep -q '^Exec=.*/LsmManager --custom$' "$XDG_DATA_HOME/applications/lsm.desktop" || fail "desktop Exec/args not preserved"
grep -q '^Environment=FOO=bar$' "$XDG_CONFIG_HOME/systemd/user/lsmd.service" || fail "service customisation lost"
grep -q '^ExecStart=.*/lsmd --custom$' "$XDG_CONFIG_HOME/systemd/user/lsmd.service" || fail "service ExecStart/args not preserved"
grep -q '^X-Custom=shortcut$' "$HOME/Desktop/Linux Subsystem for macOS.desktop" || fail "shortcut customisation lost"
[ "$(cat "$XDG_DATA_HOME/icons/hicolor/256x256/apps/lsm.png")" = custom-icon ] || fail "custom icon lost"

# Explicit reset removes settings but keeps the backup and VM metadata.
lsm_preserve_begin >/dev/null
lsm_reset_settings >/dev/null
[ ! -e "$ROOT/runtime/config/linux-settings.txt" ] || fail "reset did not remove settings"
[ ! -e "$XDG_CONFIG_HOME/lsm/root.txt" ] || fail "reset did not remove root setting"
[ -f "$ROOT/runtime/reims-ctl/vms/Tahoe/vm.toml" ] || fail "reset removed VM metadata"
[ -f "$BACKUP/manifest.txt" ] || fail "reset removed backup"

echo "lsm-preserve-settings-tests: all checks passed"
