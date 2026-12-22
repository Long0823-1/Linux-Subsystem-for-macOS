#!/bin/sh
# Runs in macOS Recovery against an already-installed (usually imported)
# system's Data volume. Repairs LSM guest integration without the user's
# password and without touching account credentials:
#
#   - grants Accessibility + PostEvent to lsm-guest-agent by copying the
#     csreq from its existing ScreenCapture TCC row (same signed identity),
#     so rootless mouse/keyboard input works;
#   - enables Remote Login (launchd override) and installs LSM's SSH key
#     for the primary user, so apps-sync / agent update work over the
#     loopback-only host forward;
#   - stages the current guest-agent payload into the user's home for the
#     host-driven update that follows over SSH;
#   - if codesign+csreq exist in Recovery, also installs the new agent
#     bundle system-wide and writes fresh TCC rows for all services.
#
# The TCC grant detects the access-table schema generation (same
# branching as lsm-tcc-grant.sh): auth_value present = modern (Big Sur+,
# auth_value=2); allowed present = legacy (Catalina and earlier,
# allowed=1/prompt_count=1, no auth_value column). Optional columns are
# only written when present, and indirect_object_identifier is written
# explicitly as 'UNUSED' when it exists (NULL rows are ignored by tccd).
# A schema matching neither generation is left untouched and reported
# as tcc=grant-failed.
#
# It never resets a password, never adds a sudoers entry, and backs up
# TCC.db (and the old agent bundle / LaunchAgent) before changing them.
# A machine-readable result is written to <payload>/lsm-repair-result.txt
# when the payload volume is writable, and to the user's home otherwise.
#
#   sh lsm-offline-repair.sh <payload dir> [macos-user]
set -u
P=${1:?payload dir}
WANT_USER=${2:-}
log() { echo "lsm-repair: $*"; }
# Recovery's own PATH lacks sqlite3/codesign/csreq; the installed system
# volume ships them under usr/bin. Measured on Tahoe (2026-12-07): the
# sealed System volume is NOT mounted in Recovery (only Data, Preboot
# and "macOS Base System" are), so scanning /Volumes alone finds
# nothing and the repair died with "sqlite3 not available" before the
# TCC grant. Mount the System volume read-only on demand, then rescan.
# diskutil apfs list line: "APFS Volume Disk (Role): disk1s4 (System)"
# -- the device is field 5, not 6.
mount_system_volume() {
  for dev in $(diskutil apfs list 2>/dev/null \
      | awk '/APFS Volume Disk \(Role\):/ && /\(System\)/ {print $5}'); do
    case "$dev" in disk[0-9]*) ;; *) continue ;; esac
    diskutil mount readOnly "$dev" >/dev/null 2>&1 \
      || diskutil mount "$dev" >/dev/null 2>&1 || true
  done
}
find_tool() {
  for d in /usr/bin /bin /usr/sbin /sbin; do
    if [ -x "$d/$1" ]; then echo "$d/$1"; return 0; fi
  done
  if command -v "$1" >/dev/null 2>&1; then command -v "$1"; return 0; fi
  for v in /Volumes/*; do
    case "$v" in */LSMPAYLOAD|*/LSM_AGENT|*/Installer) continue ;; esac
    if [ -x "$v/usr/bin/$1" ]; then echo "$v/usr/bin/$1"; return 0; fi
  done
  mount_system_volume
  for v in /Volumes/*; do
    case "$v" in */LSMPAYLOAD|*/LSM_AGENT|*/Installer) continue ;; esac
    if [ -x "$v/usr/bin/$1" ]; then echo "$v/usr/bin/$1"; return 0; fi
  done
  return 1
}

RESULT_USER=""
RESULT_AGENT_UPDATED=false
RESULT_CODESIGN=false
RESULT_TCC=unknown
RESULT_SSH=false
RESULT_BTM_MCX=unknown
write_result() {
  out="user=$RESULT_USER
agent_updated=$RESULT_AGENT_UPDATED
codesign_in_recovery=$RESULT_CODESIGN
tcc=$RESULT_TCC
ssh_enabled=$RESULT_SSH
btm_mcx=$RESULT_BTM_MCX
"
  mount -u -w "$P" >/dev/null 2>&1 || true
  # Subshell: a read-only payload volume (vvfat mounts ro in Recovery)
  # must not print a redirection error or affect the exit status.
  ( printf '%s' "$out" >"$P/lsm-repair-result.txt" ) 2>/dev/null || true
  if [ -n "${H:-}" ] && [ -d "$H" ]; then
    mkdir -p "$H/.local/share/lsm" 2>/dev/null || true
    ( printf '%s' "$out" >"$H/.local/share/lsm/repair-result.txt" ) 2>/dev/null || true
  fi
}

# --- Data volume (same discovery as lsm-offline-setup.sh) ---
D=${LSM_OFFLINE_DATA_VOLUME:-}
if [ -z "$D" ]; then
  for v in /Volumes/*; do
    case "$v" in */Installer|*/RECOVERY|*/LSMPAYLOAD|*/LSM_AGENT) continue ;; esac
    if diskutil info "$v" 2>/dev/null | grep -q "APFS Volume Role: *Data"; then D=$v; fi
    if [ -z "$D" ] && [ -d "$v - Data/private/var" ]; then D="$v - Data"; fi
  done
fi
if [ -z "$D" ]; then
  for dev in $(diskutil apfs list 2>/dev/null | awk '/APFS Volume Disk \(Role\):/ && /\(Data\)/ {print $5}'); do
    diskutil mount "$dev" >/dev/null 2>&1 || true
    D=$(diskutil info "$dev" 2>/dev/null | awk -F': *' '/Mount Point/ {print $2}')
  done
fi
if [ -z "$D" ] || [ ! -d "$D/private/var" ] || [ ! -d "$D/Users" ]; then
  log "no unlocked Data volume found (FileVault may require the user's password in Recovery)"
  ls -1 /Volumes 2>/dev/null || true
  RESULT_TCC=no-data-volume; write_result; exit 2
fi
log "data volume: $D"

# --- Primary user ---
U=""
valid_user() {
  case "$1" in ''|root|daemon|nobody|loginwindow|_mbsetupuser|Shared|*[!A-Za-z0-9._-]*) return 1 ;; esac
  [ -d "$D/Users/$1" ]
}
if [ -n "$WANT_USER" ] && valid_user "$WANT_USER"; then U=$WANT_USER; fi
if [ -z "$U" ]; then
  cand=$(defaults read "$D/Library/Preferences/com.apple.loginwindow" autoLoginUser 2>/dev/null || true)
  if valid_user "$cand"; then U=$cand; fi
fi
if [ -z "$U" ]; then
  for h in "$D"/Users/*; do
    cand=$(basename "$h")
    if valid_user "$cand" && [ -f "$h/Library/LaunchAgents/com.lsm.guestagent.plist" ]; then U=$cand; break; fi
  done
fi
if [ -z "$U" ]; then
  for h in "$D"/Users/*; do
    cand=$(basename "$h")
    if valid_user "$cand" && [ -d "$h/Library" ]; then U=$cand; break; fi
  done
fi
if [ -z "$U" ]; then
  log "no macOS user home found on the Data volume"
  RESULT_TCC=no-user; write_result; exit 2
fi
H="$D/Users/$U"
RESULT_USER=$U
UID_=$(stat -f %u "$H" 2>/dev/null || echo 501)
case "$UID_" in ''|*[!0-9]*) UID_=501 ;; esac
log "primary user: $U (uid $UID_)"

TS=$(date +%Y%m%d-%H%M%S 2>/dev/null || echo unknown)
BACKUP="$D/Library/LSM/repair-backup-$TS"
mkdir -p "$BACKUP" 2>/dev/null || BACKUP=""

# --- Stage current agent payload into the user's home ---
mkdir -p "$H/.local/share/lsm/guest-agent" "$H/Library/LaunchAgents" "$H/.ssh"
for f in lsm-session-policy.sh lsm-tcc-grant.sh lsm_guest_agent.m \
         com.lsm.guestagent.plist install-in-guest-linux.sh \
         lsm-guest-agent lsm-guest-agent-legacy Info.plist lsm.png VERSION.txt \
         lsm-arm64-fixer.sh lsm-arm64-launcher lsm-arm64-preparer.py \
         lsm-arm64-watcher.py lsm_arm64_common.py install-arm64-preparer.sh \
         hao-embed-toolchain.tar.gz; do
  [ -f "$P/$f" ] && cp "$P/$f" "$H/.local/share/lsm/guest-agent/$f" 2>/dev/null || true
done
[ -f "$H/.local/share/lsm/guest-agent/lsm-session-policy.sh" ] && \
  cp "$H/.local/share/lsm/guest-agent/lsm-session-policy.sh" \
     "$H/.local/share/lsm/lsm-session-policy.sh" 2>/dev/null || true
[ -f "$H/.local/share/lsm/guest-agent/lsm-tcc-grant.sh" ] && \
  cp "$H/.local/share/lsm/guest-agent/lsm-tcc-grant.sh" \
     "$H/.local/share/lsm/lsm-tcc-grant.sh" 2>/dev/null || true
chmod +x "$H/.local/share/lsm/guest-agent/"*.sh 2>/dev/null || true
if [ -f "$H/Library/LaunchAgents/com.lsm.guestagent.plist" ] && [ -n "$BACKUP" ]; then
  cp "$H/Library/LaunchAgents/com.lsm.guestagent.plist" "$BACKUP/" 2>/dev/null || true
fi
MP="$D/Library/Managed Preferences"
# BTM first-registration advisory: suppress the "background activity"
# notification before the agent LaunchAgent is first registered.
# Layer 1, direct Managed Preferences: notificationsettings disables
# com.apple.btmnotificationagent banners, servicemanagement
# auto-approves the agent label/bundle. Measured on Tahoe
# (2026-12-07): files placed directly are removed at boot when no
# configuration profile backs them, so this alone does not hold;
# kept as one layer of several (profile, local MCX, ncprefs below).
# Written system-wide and for the LSM user; existing files are
# merged by defaults write.
for mpdir in "$MP" "$MP/$U"; do
    mkdir -p "$mpdir"
    if [ -n "$BACKUP" ]; then
        for f in com.apple.notificationsettings.plist com.apple.servicemanagement.plist; do
            [ -f "$mpdir/$f" ] && cp "$mpdir/$f" \
                "$BACKUP/managed-preferences-$(basename "$mpdir")-$f" 2>/dev/null || true
        done
    fi
    # Values must keep their MDM payload types: NotificationsEnabled and
    # friends are <false/>, not integer 0 (an integer is ignored by
    # usernotificationsd, measured on Tahoe 2026-12-07: the advisory was
    # still posted with integer flags). XML dicts keep the exact types.
    defaults write "$mpdir/com.apple.notificationsettings" NotificationSettings -array \
        '<dict><key>BundleIdentifier</key><string>com.apple.btmnotificationagent</string><key>NotificationsEnabled</key><false/><key>CriticalAlertEnabled</key><false/><key>ShowInLockScreen</key><false/><key>ShowInNotificationCenter</key><false/><key>AlertType</key><integer>0</integer><key>BadgesEnabled</key><false/><key>SoundsEnabled</key><false/></dict>' \
        '<dict><key>BundleIdentifier</key><string>com.apple.BTMNotificationAgent</string><key>NotificationsEnabled</key><false/><key>CriticalAlertEnabled</key><false/><key>ShowInLockScreen</key><false/><key>ShowInNotificationCenter</key><false/><key>AlertType</key><integer>0</integer><key>BadgesEnabled</key><false/><key>SoundsEnabled</key><false/></dict>'
    defaults write "$mpdir/com.apple.servicemanagement" Rules -array \
        '<dict><key>RuleType</key><string>Label</string><key>RuleValue</key><string>com.lsm.guestagent</string></dict>' \
        '<dict><key>RuleType</key><string>Label</string><key>RuleValue</key><string>com.lsm.keepawake</string></dict>' \
        '<dict><key>RuleType</key><string>Label</string><key>RuleValue</key><string>com.lsm.powerpolicy</string></dict>' \
        '<dict><key>RuleType</key><string>BundleIdentifier</string><key>RuleValue</key><string>com.lsm.guestagent</string></dict>'
    chmod 644 "$mpdir/com.apple.notificationsettings.plist" \
              "$mpdir/com.apple.servicemanagement.plist" 2>/dev/null || true
done
log "BTM advisory suppression written (managed preferences)"

# No configuration profile is staged any more. Measured on Tahoe
# (2026-12-08): a profile containing com.apple.servicemanagement
# is rejected unless it comes from a user-approved MDM server, and
# staging it in ConfigurationProfiles/Setup only left a
# "downloaded, not installed" entry in Device Management plus an
# install error when opened. Remove the profile earlier versions
# staged so that entry disappears; BTM suppression relies on the
# layers that do not need MDM (below), and the notifications-only
# profile remains a manual, admin-password option documented in
# docs/LINUX.md -- never staged silently.
rm -f "$D/private/var/db/ConfigurationProfiles/Setup/com.lsm.btm-suppression.mobileconfig" 2>/dev/null || true
# Layer 3, local MCX: write the same two domains into the local
# directory's computer record with dscl -mcxset, the pre-MDM way of
# delivering managed preferences. This is directory data, not a file
# under Managed Preferences, so the profile daemon has nothing to
# clean up at boot. Best effort, never fatal -- but every stage's
# dscl output is logged and the outcome recorded (Tahoe 2026-12-08:
# -mcxset left no MCXSettings behind and mcxquery showed no data,
# with no failure reason in the log/result to diagnose from).
# Fallback order per domain: -mcxset on each computer-record path
# (/Local/Target/Computers/localhost /Computers/localhost); if a domain still failed, generate an -mcximport
# plist (domain -> Forced -> mcx_preference_settings) and import it
# into each record path in turn. The direct dslocal plist edit
# (Layer 3b below) is the main route; dscl is a secondary layer.
mcx_notifications=failed; mcx_servicemanagement=failed
mcx_dscl() { dscl -f "$D/private/var/db/dslocal/nodes/Default" localonly "$@"; }
mcx_log() { log "BTM local MCX: $*"; }
mcx_write_plist() {
  cat >"$1" <<'LSM_MCX_PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>com.apple.notificationsettings</key>
	<dict>
		<key>Forced</key>
		<array>
			<dict>
				<key>mcx_preference_settings</key>
				<dict>
					<key>NotificationSettings</key>
					<array>
						<dict>
							<key>AlertType</key><integer>0</integer>
							<key>BadgesEnabled</key><false/>
							<key>BundleIdentifier</key><string>com.apple.btmnotificationagent</string>
							<key>CriticalAlertEnabled</key><false/>
							<key>NotificationsEnabled</key><false/>
							<key>ShowInLockScreen</key><false/>
							<key>ShowInNotificationCenter</key><false/>
							<key>SoundsEnabled</key><false/>
						</dict>
						<dict>
							<key>AlertType</key><integer>0</integer>
							<key>BadgesEnabled</key><false/>
							<key>BundleIdentifier</key><string>com.apple.BTMNotificationAgent</string>
							<key>CriticalAlertEnabled</key><false/>
							<key>NotificationsEnabled</key><false/>
							<key>ShowInLockScreen</key><false/>
							<key>ShowInNotificationCenter</key><false/>
							<key>SoundsEnabled</key><false/>
						</dict>
					</array>
				</dict>
			</dict>
		</array>
	</dict>
	<key>com.apple.servicemanagement</key>
	<dict>
		<key>Forced</key>
		<array>
			<dict>
				<key>mcx_preference_settings</key>
				<dict>
					<key>Rules</key>
					<array>
						<dict><key>RuleType</key><string>Label</string><key>RuleValue</key><string>com.lsm.guestagent</string></dict>
						<dict><key>RuleType</key><string>Label</string><key>RuleValue</key><string>com.lsm.keepawake</string></dict>
						<dict><key>RuleType</key><string>Label</string><key>RuleValue</key><string>com.lsm.powerpolicy</string></dict>
						<dict><key>RuleType</key><string>BundleIdentifier</string><key>RuleValue</key><string>com.lsm.guestagent</string></dict>
					</array>
				</dict>
			</dict>
		</array>
	</dict>
</dict>
</plist>
LSM_MCX_PLIST
}
mcx_try_set() {
  _mcx_label=$1; _mcx_domain=$2; _mcx_key=$3; shift 3
  for _mcx_record in /Local/Target/Computers/localhost /Computers/localhost; do
    if _mcx_out=$(mcx_dscl -mcxset "$_mcx_record" "$_mcx_domain" "$_mcx_key" always -array "$@" 2>&1); then
      mcx_log "$_mcx_label mcxset ok record=$_mcx_record output=${_mcx_out:-no output}"
      return 0
    fi
    mcx_log "$_mcx_label mcxset FAILED record=$_mcx_record output=${_mcx_out:-no output}"
  done
  return 1
}
if ! command -v dscl >/dev/null 2>&1; then
  mcx_notifications=skipped-no-dscl; mcx_servicemanagement=skipped-no-dscl
  mcx_log "skipped: dscl not available"
else
  if mcx_try_set notificationsettings com.apple.notificationsettings NotificationSettings \
       '<dict><key>BundleIdentifier</key><string>com.apple.btmnotificationagent</string><key>NotificationsEnabled</key><false/><key>CriticalAlertEnabled</key><false/><key>ShowInLockScreen</key><false/><key>ShowInNotificationCenter</key><false/><key>AlertType</key><integer>0</integer><key>BadgesEnabled</key><false/><key>SoundsEnabled</key><false/></dict>' \
       '<dict><key>BundleIdentifier</key><string>com.apple.BTMNotificationAgent</string><key>NotificationsEnabled</key><false/><key>CriticalAlertEnabled</key><false/><key>ShowInLockScreen</key><false/><key>ShowInNotificationCenter</key><false/><key>AlertType</key><integer>0</integer><key>BadgesEnabled</key><false/><key>SoundsEnabled</key><false/></dict>'; then
    mcx_notifications=ok
  fi
  if mcx_try_set servicemanagement com.apple.servicemanagement Rules \
       '<dict><key>RuleType</key><string>Label</string><key>RuleValue</key><string>com.lsm.guestagent</string></dict>' \
       '<dict><key>RuleType</key><string>Label</string><key>RuleValue</key><string>com.lsm.keepawake</string></dict>' \
       '<dict><key>RuleType</key><string>Label</string><key>RuleValue</key><string>com.lsm.powerpolicy</string></dict>' \
       '<dict><key>RuleType</key><string>BundleIdentifier</string><key>RuleValue</key><string>com.lsm.guestagent</string></dict>'; then
    mcx_servicemanagement=ok
  fi
  if [ "$mcx_notifications" != ok ] || [ "$mcx_servicemanagement" != ok ]; then
    MCX_PLIST=$(mktemp /tmp/lsm-mcx.XXXXXX 2>/dev/null || echo "/tmp/lsm-mcx.$$.plist")
    if mcx_write_plist "$MCX_PLIST" 2>/dev/null; then
      mcx_log "mcximport plist generated: $MCX_PLIST"
      for _mcx_record in /Local/Target/Computers/localhost /Computers/localhost; do
        if _mcx_out=$(mcx_dscl -mcximport "$_mcx_record" "$MCX_PLIST" 2>&1); then
          mcx_log "mcximport ok record=$_mcx_record output=${_mcx_out:-no output}"
          [ "$mcx_notifications" = ok ] || mcx_notifications=ok-mcximport
          [ "$mcx_servicemanagement" = ok ] || mcx_servicemanagement=ok-mcximport
          break
        fi
        mcx_log "mcximport FAILED record=$_mcx_record output=${_mcx_out:-no output}"
      done
    else
      mcx_log "mcximport plist generation FAILED: $MCX_PLIST"
    fi
    rm -f "$MCX_PLIST"
  fi
fi
MCX_DSLOCAL_NODE="$D/private/var/db/dslocal/nodes/Default"
MCX_USER=$U
MCX_PLIST_BACKUP_DIR=${BACKUP:+$BACKUP/mcx-plist}
# Layer 3b, local MCX by direct dslocal plist edit -- the main
# route. Measured on Tahoe (2026-12-08): dscl -mcxset/-mcximport
# reported ok yet left no MCXSettings on /Computers/localhost,
# mcxquery showed no data, /Library/Managed Preferences stayed
# empty and the BTM banner remained; the dscl route above is a
# no-op there and is kept only as a secondary layer. The local
# directory record itself is a plist under
# dslocal/nodes/Default, so write MCXSettings into
# computers/localhost.plist and users/<user>.plist directly with
# PlistBuddy, after the dscl attempt so nothing overwrites it:
#   MCXSettings:mcx_application_data:<domain>:Forced:0:
#     mcx_preference_settings:<NotificationSettings|Rules>
# Existing MCXSettings is merged, not replaced: only the two LSM
# domains under mcx_application_data are deleted and rewritten,
# every other key/domain in the record is preserved. The written
# values are read back with PlistBuddy Print and verified before
# ok-plist is reported. Best effort, never fatal: if the plist
# edit fails, the dscl result above stands in btm_mcx and the
# plist outcome is logged and recorded as plist_computer/user.
# (Online caller: opendirectoryd may cache the record, so the
# edit can take effect only from the next login/boot.)
PLISTBUDDY=${LSM_PLISTBUDDY:-/usr/libexec/PlistBuddy}
mcx_root() { "$@"; }
mcx_pb() { mcx_root "$PLISTBUDDY" "$@"; }
mcx_plist_add() { # file path type [value]
  _mpa_file=$1; shift
  if _mpa_out=$(mcx_pb -c "Add $*" "$_mpa_file" 2>&1); then return 0; fi
  mcx_log "plist Add FAILED file=$_mpa_file cmd=Add $* output=${_mpa_out:-no output}"
  return 1
}
mcx_plist_ensure_dict() { # file path
  if mcx_pb -c "Print $2" "$1" >/dev/null 2>&1; then return 0; fi
  mcx_plist_add "$1" "$2" dict
}
mcx_plist_apply() { # label file create_if_missing(0/1); rc 2 = missing, skipped
  _mp_label=$1; _mp_file=$2; _mp_create=$3; _mp_existed=1
  if ! mcx_root test -f "$_mp_file"; then
    _mp_existed=0
    if [ "$_mp_create" != 1 ]; then
      mcx_log "plist $_mp_label record missing, not creating an account record: $_mp_file"
      return 2
    fi
    mcx_root mkdir -p "$(dirname "$_mp_file")" 2>/dev/null || true
    mcx_log "plist $_mp_label record missing, creating: $_mp_file"
  fi
  if [ "$_mp_existed" = 1 ] && [ -n "${MCX_PLIST_BACKUP_DIR:-}" ]; then
    mcx_root mkdir -p "$MCX_PLIST_BACKUP_DIR" 2>/dev/null || true
    if mcx_root cp "$_mp_file" "$MCX_PLIST_BACKUP_DIR/$_mp_label.plist" 2>/dev/null; then
      mcx_log "plist $_mp_label backup: $MCX_PLIST_BACKUP_DIR/$_mp_label.plist"
    else
      mcx_log "plist $_mp_label backup FAILED: $_mp_file"
    fi
  fi
  mcx_plist_ensure_dict "$_mp_file" :MCXSettings || return 1
  if [ "$_mp_existed" = 0 ] && [ "$_mp_label" = computer ]; then
    # Minimal localhost computer record (name is an array in dslocal).
    mcx_plist_add "$_mp_file" :name array || true
    mcx_plist_add "$_mp_file" :name:0 string localhost || true
  fi
  _mp_base=:MCXSettings:mcx_application_data
  mcx_plist_ensure_dict "$_mp_file" "$_mp_base" || return 1
  # com.apple.notificationsettings: disable the BTM advisory agent.
  _mp_dom=$_mp_base:com.apple.notificationsettings
  mcx_pb -c "Delete $_mp_dom" "$_mp_file" >/dev/null 2>&1 || true
  mcx_plist_add "$_mp_file" "$_mp_dom" dict || return 1
  mcx_plist_add "$_mp_file" "$_mp_dom:Forced" array || return 1
  mcx_plist_add "$_mp_file" "$_mp_dom:Forced:0" dict || return 1
  mcx_plist_add "$_mp_file" "$_mp_dom:Forced:0:mcx_preference_settings" dict || return 1
  _mp_ns=$_mp_dom:Forced:0:mcx_preference_settings:NotificationSettings
  mcx_plist_add "$_mp_file" "$_mp_ns" array || return 1
  _mp_i=0
  for _mp_bundle in com.apple.btmnotificationagent com.apple.BTMNotificationAgent; do
    mcx_plist_add "$_mp_file" "$_mp_ns:$_mp_i" dict || return 1
    mcx_plist_add "$_mp_file" "$_mp_ns:$_mp_i:BundleIdentifier" string "$_mp_bundle" || return 1
    for _mp_key in NotificationsEnabled CriticalAlertEnabled ShowInLockScreen \
                   ShowInNotificationCenter BadgesEnabled SoundsEnabled; do
      mcx_plist_add "$_mp_file" "$_mp_ns:$_mp_i:$_mp_key" bool false || return 1
    done
    mcx_plist_add "$_mp_file" "$_mp_ns:$_mp_i:AlertType" integer 0 || return 1
    _mp_i=$((_mp_i+1))
  done
  # com.apple.servicemanagement: auto-approve the LSM login items.
  _mp_dom=$_mp_base:com.apple.servicemanagement
  mcx_pb -c "Delete $_mp_dom" "$_mp_file" >/dev/null 2>&1 || true
  mcx_plist_add "$_mp_file" "$_mp_dom" dict || return 1
  mcx_plist_add "$_mp_file" "$_mp_dom:Forced" array || return 1
  mcx_plist_add "$_mp_file" "$_mp_dom:Forced:0" dict || return 1
  mcx_plist_add "$_mp_file" "$_mp_dom:Forced:0:mcx_preference_settings" dict || return 1
  _mp_rules=$_mp_dom:Forced:0:mcx_preference_settings:Rules
  mcx_plist_add "$_mp_file" "$_mp_rules" array || return 1
  _mp_i=0
  for _mp_rule in "Label com.lsm.guestagent" "Label com.lsm.keepawake" \
                  "Label com.lsm.powerpolicy" \
                  "BundleIdentifier com.lsm.guestagent"; do
    mcx_plist_add "$_mp_file" "$_mp_rules:$_mp_i" dict || return 1
    mcx_plist_add "$_mp_file" "$_mp_rules:$_mp_i:RuleType" string "${_mp_rule%% *}" || return 1
    mcx_plist_add "$_mp_file" "$_mp_rules:$_mp_i:RuleValue" string "${_mp_rule#* }" || return 1
    _mp_i=$((_mp_i+1))
  done
  mcx_root chown 0:0 "$_mp_file" 2>/dev/null || true
  if [ "$_mp_existed" = 0 ]; then
    mcx_root chmod 600 "$_mp_file" 2>/dev/null || true
  fi
  # Read back and verify the leaf values actually landed.
  _mp_rb_ns0=$(mcx_pb -c "Print $_mp_ns:0:BundleIdentifier" "$_mp_file" 2>/dev/null) || _mp_rb_ns0=""
  _mp_rb_enabled=$(mcx_pb -c "Print $_mp_ns:0:NotificationsEnabled" "$_mp_file" 2>/dev/null) || _mp_rb_enabled=""
  _mp_rb_ns1=$(mcx_pb -c "Print $_mp_ns:1:BundleIdentifier" "$_mp_file" 2>/dev/null) || _mp_rb_ns1=""
  _mp_rb_rules=""; _mp_i=0
  while [ "$_mp_i" -lt 4 ]; do
    _mp_t=$(mcx_pb -c "Print $_mp_rules:$_mp_i:RuleType" "$_mp_file" 2>/dev/null) || _mp_t=""
    _mp_v=$(mcx_pb -c "Print $_mp_rules:$_mp_i:RuleValue" "$_mp_file" 2>/dev/null) || _mp_v=""
    _mp_rb_rules="${_mp_rb_rules:+$_mp_rb_rules,}$_mp_t:$_mp_v"
    _mp_i=$((_mp_i+1))
  done
  mcx_log "plist $_mp_label readback file=$_mp_file NotificationSettings[0]=$_mp_rb_ns0 NotificationsEnabled=$_mp_rb_enabled NotificationSettings[1]=$_mp_rb_ns1 Rules=$_mp_rb_rules"
  if [ "$_mp_rb_ns0" != com.apple.btmnotificationagent ] || \
     [ "$_mp_rb_enabled" != false ] || \
     [ "$_mp_rb_ns1" != com.apple.BTMNotificationAgent ] || \
     [ "$_mp_rb_rules" != "Label:com.lsm.guestagent,Label:com.lsm.keepawake,Label:com.lsm.powerpolicy,BundleIdentifier:com.lsm.guestagent" ]; then
    mcx_log "plist $_mp_label readback MISMATCH file=$_mp_file"
    return 1
  fi
  return 0
}
mcx_plist_computer=failed; mcx_plist_user=failed
if [ ! -x "$PLISTBUDDY" ]; then
  mcx_plist_computer=skipped-no-plistbuddy
  mcx_plist_user=skipped-no-plistbuddy
  mcx_log "plist skipped: PlistBuddy not available at $PLISTBUDDY"
else
  _mp_rc=0
  mcx_plist_apply computer "$MCX_DSLOCAL_NODE/computers/localhost.plist" 1 || _mp_rc=$?
  case "$_mp_rc" in
    0) mcx_plist_computer=ok ;;
    2) mcx_plist_computer=skipped-missing-record ;;
    *) mcx_plist_computer=failed ;;
  esac
  if [ -n "${MCX_USER:-}" ]; then
    _mp_rc=0
    mcx_plist_apply user "$MCX_DSLOCAL_NODE/users/$MCX_USER.plist" 0 || _mp_rc=$?
    case "$_mp_rc" in
      0) mcx_plist_user=ok ;;
      2) mcx_plist_user=skipped-missing-record ;;
      *) mcx_plist_user=failed ;;
    esac
  else
    mcx_plist_user=skipped-no-user
  fi
fi
mcx_log "plist computer=$mcx_plist_computer user=$mcx_plist_user"
if [ "$mcx_plist_computer" = ok ] && [ "$mcx_plist_user" = ok ]; then
  mcx_notifications=ok-plist; mcx_servicemanagement=ok-plist
elif [ "$mcx_plist_computer" = ok ] || [ "$mcx_plist_user" = ok ]; then
  mcx_notifications=ok-plist-partial; mcx_servicemanagement=ok-plist-partial
fi
mcx_log "notificationsettings=$mcx_notifications servicemanagement=$mcx_servicemanagement plist_computer=$mcx_plist_computer plist_user=$mcx_plist_user"
RESULT_BTM_MCX="notificationsettings=$mcx_notifications,servicemanagement=$mcx_servicemanagement,plist_computer=$mcx_plist_computer,plist_user=$mcx_plist_user"
log "btm_mcx=$RESULT_BTM_MCX"
# Layer 4, user-level notification prefs (see
# install-in-guest-linux.sh): com.apple.ncprefs per-bundle flags,
# as an INTEGER 0 (a string "0" is ignored). Measured on Tahoe
# (2026-12-07): integer 0 alone still showed the BTM banner; kept
# as one layer of several.
NCPREFS="$H/Library/Preferences/com.apple.ncprefs.plist"
mkdir -p "$(dirname "$NCPREFS")"
[ -f "$NCPREFS" ] || /usr/libexec/PlistBuddy -c "Add :apps array" "$NCPREFS" 2>/dev/null || true
for btm_id in com.apple.btmnotificationagent com.apple.BTMNotificationAgent; do
    idx=0; found=""
    while bid=$(/usr/libexec/PlistBuddy -c "Print :apps:$idx:bundle-id" "$NCPREFS" 2>/dev/null); do
        if [ "$bid" = "$btm_id" ]; then found=$idx; break; fi
        idx=$((idx+1))
    done
    if [ -n "$found" ]; then
        /usr/libexec/PlistBuddy -c "Delete :apps:$found" "$NCPREFS" 2>/dev/null || true
        /usr/libexec/PlistBuddy -c "Add :apps:$found dict" "$NCPREFS" 2>/dev/null || true
        /usr/libexec/PlistBuddy -c "Add :apps:$found:bundle-id string $btm_id" "$NCPREFS" 2>/dev/null || true
        /usr/libexec/PlistBuddy -c "Add :apps:$found:flags integer 0" "$NCPREFS" 2>/dev/null || true
    else
        last=0
        while /usr/libexec/PlistBuddy -c "Print :apps:$last:bundle-id" "$NCPREFS" >/dev/null 2>&1; do
            last=$((last+1))
        done
        /usr/libexec/PlistBuddy -c "Add :apps:$last dict" "$NCPREFS" 2>/dev/null || true
        /usr/libexec/PlistBuddy -c "Add :apps:$last:bundle-id string $btm_id" "$NCPREFS" 2>/dev/null || true
        /usr/libexec/PlistBuddy -c "Add :apps:$last:flags integer 0" "$NCPREFS" 2>/dev/null || true
    fi
done
chown "$UID_:20" "$NCPREFS" 2>/dev/null || true
chmod 600 "$NCPREFS" 2>/dev/null || true
log "agent payload staged in $H/.local/share/lsm/guest-agent"

# --- Remote Login + LSM SSH key (loopback forward only on the host) ---
OVR="$D/private/var/db/com.apple.xpc.launchd/disabled.plist"
mkdir -p "$(dirname "$OVR")"
[ -f "$OVR" ] || defaults write "$OVR" _lsm -bool true 2>/dev/null || true
if defaults write "$OVR" com.openssh.sshd -bool false 2>/dev/null; then
  RESULT_SSH=true
fi
# Allow this user through the SSH access group when it exists.
DS="$D/private/var/db/dslocal/nodes/Default"
if [ -d "$DS" ]; then
  dscl -f "$DS" localonly -append /Local/Target/Groups/com.apple.access_ssh \
    GroupMembership "$U" >/dev/null 2>&1 || true
fi
touch "$H/.ssh/authorized_keys"
if [ -f "$P/authorized_keys" ]; then
  while IFS= read -r key; do
    [ -n "$key" ] || continue
    grep -qxF "$key" "$H/.ssh/authorized_keys" || printf '%s\n' "$key" >>"$H/.ssh/authorized_keys"
  done <"$P/authorized_keys"
fi
chmod 700 "$H/.ssh"; chmod 600 "$H/.ssh/authorized_keys"
chown -R "$UID_:20" "$H/.ssh" "$H/.local/share/lsm" 2>/dev/null || true
log "remote login enabled, LSM key installed for $U"

# --- TCC: Accessibility + PostEvent for the agent identity ---
TCC_DB="$D/Library/Application Support/com.apple.TCC/TCC.db"
IDENTIFIER=com.lsm.guestagent
BUNDLE_REL="usr/local/lib/lsm/lsm-guest-agent.app"
# LSM_REPAIR_CODESIGN/CSREQ are test-only overrides (mocked tools),
# same pattern as LSM_REPAIR_SQLITE3 below.
CODESIGN=${LSM_REPAIR_CODESIGN:-$(find_tool codesign || true)}
CSREQ=${LSM_REPAIR_CSREQ:-$(find_tool csreq || true)}
if [ -n "$CODESIGN" ] && [ -n "$CSREQ" ]; then
  RESULT_CODESIGN=true
  log "codesign/csreq: $CODESIGN"
fi

# If Recovery can sign, install the new bundle system-wide first so its
# final identity is what the TCC rows below key on.
AGENT_BIN="$P/lsm-guest-agent"
SYS_VER=$(defaults read "${D% - Data}/System/Library/CoreServices/SystemVersion" ProductVersion 2>/dev/null || true)
SYS_MAJOR=$(printf '%s' "$SYS_VER" | cut -d. -f1)
case "$SYS_MAJOR" in ''|*[!0-9]*) SYS_MAJOR=14 ;; esac
if [ "$SYS_MAJOR" -lt 14 ] && [ -f "$P/lsm-guest-agent-legacy" ]; then
  AGENT_BIN="$P/lsm-guest-agent-legacy"
fi
if [ "$RESULT_CODESIGN" = true ] && [ -f "$AGENT_BIN" ]; then
  STAGE=$(mktemp -d /tmp/lsm-repair.XXXXXX)
  mkdir -p "$STAGE/lsm-guest-agent.app/Contents/MacOS" \
           "$STAGE/lsm-guest-agent.app/Contents/Resources"
  cp "$AGENT_BIN" "$STAGE/lsm-guest-agent.app/Contents/MacOS/lsm-guest-agent"
  chmod 755 "$STAGE/lsm-guest-agent.app/Contents/MacOS/lsm-guest-agent"
  [ -f "$P/Info.plist" ] && cp "$P/Info.plist" "$STAGE/lsm-guest-agent.app/Contents/Info.plist"
  [ -f "$P/lsm.png" ] && cp "$P/lsm.png" "$STAGE/lsm-guest-agent.app/Contents/Resources/lsm.png"
  chmod 644 "$STAGE/lsm-guest-agent.app/Contents/Info.plist" 2>/dev/null || true
  if "$CODESIGN" --force --deep --sign - --identifier "$IDENTIFIER" \
       "-r=designated => identifier \"$IDENTIFIER\"" \
       "$STAGE/lsm-guest-agent.app" >/dev/null 2>&1 && \
     "$CODESIGN" --verify --deep --strict "$STAGE/lsm-guest-agent.app" >/dev/null 2>&1; then
    if [ -d "$D/$BUNDLE_REL" ] && [ -n "$BACKUP" ]; then
      cp -R "$D/$BUNDLE_REL" "$BACKUP/lsm-guest-agent.app.old" 2>/dev/null || true
    fi
    mkdir -p "$D/usr/local/lib/lsm" "$D/usr/local/bin"
    rm -rf "$D/$BUNDLE_REL"
    cp -R "$STAGE/lsm-guest-agent.app" "$D/$BUNDLE_REL"
    chmod -R a+rX "$D/$BUNDLE_REL"
    chmod 755 "$D/$BUNDLE_REL/Contents/MacOS/lsm-guest-agent"
    ln -sfn "/$BUNDLE_REL/Contents/MacOS/lsm-guest-agent" \
      "$D/usr/local/bin/lsm-guest-agent"
    RESULT_AGENT_UPDATED=true
    log "new guest agent bundle installed system-wide"
    # The LaunchAgent may point at the per-user bundle instead of
    # the system one; replace that copy with the same signed bundle
    # too, or agent_updated=true still leaves the old agent running
    # (measured Tahoe 2026-12-08). Stage beside it and swap only
    # after a successful copy, then hand ownership back to the user
    # (Recovery runs as root).
    USER_BUNDLE="$H/.local/share/lsm/lsm-guest-agent.app"
    if [ -d "$USER_BUNDLE" ]; then
      rm -rf "$USER_BUNDLE.new"
      if cp -R "$STAGE/lsm-guest-agent.app" "$USER_BUNDLE.new" 2>/dev/null; then
        chmod -R a+rX "$USER_BUNDLE.new" 2>/dev/null || true
        chmod 755 "$USER_BUNDLE.new/Contents/MacOS/lsm-guest-agent" 2>/dev/null || true
        rm -rf "$USER_BUNDLE"
        mv "$USER_BUNDLE.new" "$USER_BUNDLE"
        chown -R "$UID_:20" "$USER_BUNDLE" 2>/dev/null || true
        log "user guest agent bundle replaced with the signed bundle: $USER_BUNDLE"
      else
        rm -rf "$USER_BUNDLE.new"
        log "user guest agent bundle replacement FAILED (copy); old bundle kept: $USER_BUNDLE"
      fi
    fi
  else
    log "codesign present but bundle signing failed; keeping existing agent"
  fi
  rm -rf "$STAGE"
fi

if [ ! -f "$TCC_DB" ]; then
  log "system TCC.db not found yet (created after first login)"
  RESULT_TCC=no-tcc-db; write_result; exit 3
fi
if [ -n "$BACKUP" ]; then
  cp "$TCC_DB" "$BACKUP/TCC.db" 2>/dev/null && chmod 600 "$BACKUP/TCC.db" 2>/dev/null || true
  log "TCC.db backup: $BACKUP/TCC.db"
fi
NOW=$(date +%s)
SQLITE=${LSM_REPAIR_SQLITE3:-$(find_tool sqlite3 || true)}
log "tools: sqlite3=${SQLITE:-none} codesign=${CODESIGN:-none} csreq=${CSREQ:-none}"
if [ -z "$SQLITE" ] || [ ! -x "$SQLITE" ]; then
  log "sqlite3 not available in Recovery or on the system volume"
  ls -1 /Volumes 2>/dev/null || true
  diskutil apfs list 2>/dev/null \
    | grep -E 'APFS Volume Disk|Name:|Mount Point:' || true
  RESULT_TCC=no-sqlite3; write_result; exit 3
fi

# Detect the access-table schema generation. Both grant paths below
# (fresh rows for a newly signed bundle, and copying the csreq from the
# existing ScreenCapture row) share the column list built here; only
# the value expressions differ (fixed values vs copied from the source
# row). GRANT_COLUMNS is service,client,client_type,<grant columns>,
# csreq,<trailing optional columns>; FRESH_VALUES/COPY_VALUES cover the
# grant columns and FRESH_SUFFIX/COPY_SUFFIX the trailing ones.
COLUMNS=$("$SQLITE" "$TCC_DB" "PRAGMA table_info(access);" 2>/dev/null || true)
COLUMN_NAMES=" $(printf '%s\n' "$COLUMNS" | cut -d'|' -f2 | tr '\n' ' ')"
has_column() { case "$COLUMN_NAMES" in *" $1 "*) return 0 ;; *) return 1 ;; esac; }
TCC_SCHEMA=unsupported
GRANT_COLUMNS="service,client,client_type"
FRESH_VALUES=""; COPY_VALUES=""; FRESH_SUFFIX=""; COPY_SUFFIX=""
FRESH_UPDATE="csreq=excluded.csreq"; COPY_UPDATE="csreq=excluded.csreq"
GRANTED_PREDICATE="1=0"; VERIFY_INDIRECT=""
for required in service client client_type csreq; do
  has_column "$required" || TCC_SCHEMA=missing-required
done
if [ "$TCC_SCHEMA" != missing-required ]; then
  if has_column auth_value; then
    TCC_SCHEMA=modern; GRANTED_PREDICATE="auth_value=2"
    GRANT_COLUMNS="$GRANT_COLUMNS,auth_value"
    FRESH_VALUES="$FRESH_VALUES,2"; COPY_VALUES="$COPY_VALUES,2"
    FRESH_UPDATE="auth_value=2,$FRESH_UPDATE"
    COPY_UPDATE="auth_value=2,$COPY_UPDATE"
    if has_column auth_reason; then
      GRANT_COLUMNS="$GRANT_COLUMNS,auth_reason"
      FRESH_VALUES="$FRESH_VALUES,4"; COPY_VALUES="$COPY_VALUES,auth_reason"
      FRESH_UPDATE="$FRESH_UPDATE,auth_reason=4"
    fi
    if has_column auth_version; then
      GRANT_COLUMNS="$GRANT_COLUMNS,auth_version"
      FRESH_VALUES="$FRESH_VALUES,1"; COPY_VALUES="$COPY_VALUES,auth_version"
      FRESH_UPDATE="$FRESH_UPDATE,auth_version=1"
    fi
  elif has_column allowed; then
    TCC_SCHEMA=legacy; GRANTED_PREDICATE="allowed=1"
    GRANT_COLUMNS="$GRANT_COLUMNS,allowed"
    FRESH_VALUES="$FRESH_VALUES,1"; COPY_VALUES="$COPY_VALUES,1"
    FRESH_UPDATE="allowed=1,$FRESH_UPDATE"
    COPY_UPDATE="allowed=1,$COPY_UPDATE"
    if has_column prompt_count; then
      GRANT_COLUMNS="$GRANT_COLUMNS,prompt_count"
      FRESH_VALUES="$FRESH_VALUES,1"; COPY_VALUES="$COPY_VALUES,1"
      FRESH_UPDATE="$FRESH_UPDATE,prompt_count=1"
      COPY_UPDATE="$COPY_UPDATE,prompt_count=1"
    fi
  fi
fi
if [ "$TCC_SCHEMA" = modern ] || [ "$TCC_SCHEMA" = legacy ]; then
  GRANT_COLUMNS="$GRANT_COLUMNS,csreq"
  if has_column flags; then
    GRANT_COLUMNS="$GRANT_COLUMNS,flags"
    FRESH_SUFFIX="$FRESH_SUFFIX,0"; COPY_SUFFIX="$COPY_SUFFIX,flags"
    FRESH_UPDATE="$FRESH_UPDATE,flags=0"
  fi
  if has_column last_modified; then
    GRANT_COLUMNS="$GRANT_COLUMNS,last_modified"
    FRESH_SUFFIX="$FRESH_SUFFIX,$NOW"; COPY_SUFFIX="$COPY_SUFFIX,$NOW"
    FRESH_UPDATE="$FRESH_UPDATE,last_modified=$NOW"
    COPY_UPDATE="$COPY_UPDATE,last_modified=$NOW"
  fi
  CONFLICT_TARGET="service,client,client_type"
  if has_column indirect_object_identifier; then
    # Explicit 'UNUSED', never NULL/default: tccd ignores NULL rows.
    GRANT_COLUMNS="$GRANT_COLUMNS,indirect_object_identifier"
    FRESH_SUFFIX="$FRESH_SUFFIX,'UNUSED'"
    COPY_SUFFIX="$COPY_SUFFIX,'UNUSED'"
    CONFLICT_TARGET="$CONFLICT_TARGET,indirect_object_identifier"
    VERIFY_INDIRECT=" AND indirect_object_identifier='UNUSED'"
  fi
  log "tcc schema: $TCC_SCHEMA"
else
  log "tcc access schema unsupported (neither auth_value nor allowed); leaving TCC.db untouched"
fi

grant_ok=false
if [ "$TCC_SCHEMA" = unsupported ] || [ "$TCC_SCHEMA" = missing-required ]; then
  : # grant_ok stays false; reported as grant-failed below.
elif [ "$RESULT_AGENT_UPDATED" = true ]; then
  # Fresh rows for the newly signed bundle, all services/clients.
  REQ=$("$CODESIGN" -d -r- "$D/$BUNDLE_REL" 2>/dev/null \
        | sed -n 's/^#* *designated => //p' | head -1)
  CSREQ_FILE=$(mktemp /tmp/lsm-csreq.XXXXXX)
  if [ -n "$REQ" ] && "$CSREQ" "-r=$REQ" -b "$CSREQ_FILE" >/dev/null 2>&1 && [ -s "$CSREQ_FILE" ]; then
    CSREQ_HEX=$(od -An -tx1 "$CSREQ_FILE" | tr -d ' \n')
    SQL="BEGIN IMMEDIATE;"
    for service in kTCCServiceScreenCapture kTCCServiceAccessibility kTCCServicePostEvent; do
      for client in "$IDENTIFIER|0" \
                    "/$BUNDLE_REL/Contents/MacOS/lsm-guest-agent|1" \
                    "/usr/local/bin/lsm-guest-agent|1"; do
        c=${client%|*}; t=${client#*|}
        SQL="$SQL INSERT INTO access ($GRANT_COLUMNS)
          VALUES ('$service','$c',$t$FRESH_VALUES,X'$CSREQ_HEX'$FRESH_SUFFIX)
          ON CONFLICT($CONFLICT_TARGET) DO UPDATE SET $FRESH_UPDATE;"
      done
    done
    SQL="$SQL COMMIT;"
    if "$SQLITE" "$TCC_DB" "$SQL" >/dev/null 2>&1; then grant_ok=true; fi
  fi
  rm -f "$CSREQ_FILE"
fi
if [ "$grant_ok" != true ] && \
   { [ "$TCC_SCHEMA" = modern ] || [ "$TCC_SCHEMA" = legacy ]; }; then
  # Copy the csreq from the agent's existing ScreenCapture row: the same
  # signed identity then holds Accessibility + PostEvent too. This is the
  # path when Recovery has no codesign (the usual case).
  ROWS=$("$SQLITE" "$TCC_DB" \
    "SELECT count(*) FROM access WHERE service='kTCCServiceScreenCapture' AND $GRANTED_PREDICATE AND (client='$IDENTIFIER' OR client LIKE '%lsm-guest-agent%');" \
    2>/dev/null || echo 0)
  case "$ROWS" in ''|*[!0-9]*) ROWS=0 ;; esac
  if [ "$ROWS" -gt 0 ]; then
    SQL="BEGIN IMMEDIATE;
      INSERT INTO access ($GRANT_COLUMNS)
        SELECT 'kTCCServiceAccessibility',client,client_type$COPY_VALUES,csreq$COPY_SUFFIX
        FROM access WHERE service='kTCCServiceScreenCapture' AND $GRANTED_PREDICATE
          AND (client='$IDENTIFIER' OR client LIKE '%lsm-guest-agent%')
        ON CONFLICT($CONFLICT_TARGET) DO UPDATE SET $COPY_UPDATE;
      INSERT INTO access ($GRANT_COLUMNS)
        SELECT 'kTCCServicePostEvent',client,client_type$COPY_VALUES,csreq$COPY_SUFFIX
        FROM access WHERE service='kTCCServiceScreenCapture' AND $GRANTED_PREDICATE
          AND (client='$IDENTIFIER' OR client LIKE '%lsm-guest-agent%')
        ON CONFLICT($CONFLICT_TARGET) DO UPDATE SET $COPY_UPDATE;
      COMMIT;"
    if "$SQLITE" "$TCC_DB" "$SQL" >/dev/null 2>&1; then grant_ok=true; fi
  else
    log "no granted ScreenCapture row for lsm-guest-agent to copy csreq from"
  fi
fi

if [ "$grant_ok" = true ]; then
  AX=$("$SQLITE" "$TCC_DB" \
    "SELECT count(*) FROM access WHERE service='kTCCServiceAccessibility' AND $GRANTED_PREDICATE$VERIFY_INDIRECT AND (client='$IDENTIFIER' OR client LIKE '%lsm-guest-agent%');" \
    2>/dev/null || echo 0)
  PE=$("$SQLITE" "$TCC_DB" \
    "SELECT count(*) FROM access WHERE service='kTCCServicePostEvent' AND $GRANTED_PREDICATE$VERIFY_INDIRECT AND (client='$IDENTIFIER' OR client LIKE '%lsm-guest-agent%');" \
    2>/dev/null || echo 0)
  log "tcc rows granted: accessibility=$AX post_event=$PE"
  case "$AX" in ''|*[!0-9]*) AX=0 ;; esac
  case "$PE" in ''|*[!0-9]*) PE=0 ;; esac
  if [ "$AX" -gt 0 ] && [ "$PE" -gt 0 ]; then
    RESULT_TCC=granted
  else
    RESULT_TCC=verify-failed
  fi
else
  RESULT_TCC=grant-failed
fi

# arm64 watcher + privileged preparer (GoldenGate; no-op without hao).
# Same layout as lsm-offline-setup.sh: watcher in the user home,
# preparer daemon + hao-embed toolchain root-owned on the Data volume.
if [ -f "$H/.local/share/lsm/guest-agent/lsm-arm64-fixer.sh" ]; then
  chmod 755 "$H/.local/share/lsm/guest-agent/lsm-arm64-fixer.sh" \
            "$H/.local/share/lsm/guest-agent/lsm-arm64-launcher" \
            "$H/.local/share/lsm/guest-agent/lsm-arm64-preparer.py" \
            "$H/.local/share/lsm/guest-agent/lsm-arm64-watcher.py" 2>/dev/null || true
  mkdir -p "$D/usr/local/lib/lsm" "$D/Library/Application Support/LSM/requests" \
           "$D/Library/Application Support/LSM/results" \
           "$D/Library/Application Support/LSM/arm64-originals" \
           "$D/Library/LaunchDaemons"
  for f in lsm-arm64-preparer.py lsm-arm64-watcher.py lsm_arm64_common.py \
           lsm-arm64-launcher; do
    [ -f "$H/.local/share/lsm/guest-agent/$f" ] && \
      cp "$H/.local/share/lsm/guest-agent/$f" "$D/usr/local/lib/lsm/$f"
  done
  if [ -f "$H/.local/share/lsm/guest-agent/hao-embed-toolchain.tar.gz" ] && \
     [ ! -L "$D/usr/local/lib/lsm/hao-embed" ]; then
    rm -rf "$D/usr/local/lib/lsm/hao-embed.new"
    mkdir -p "$D/usr/local/lib/lsm/hao-embed.new"
    if tar --no-same-owner -xzf "$H/.local/share/lsm/guest-agent/hao-embed-toolchain.tar.gz" \
        -C "$D/usr/local/lib/lsm/hao-embed.new" 2>/dev/null; then
      # Tarball may wrap everything in one top directory
      # (ARM build-guest-toolchain.py output); unwrap it, as
      # install-arm64-preparer.sh does.
      if [ ! -f "$D/usr/local/lib/lsm/hao-embed.new/toolchain.json" ]; then
          inner=$(find "$D/usr/local/lib/lsm/hao-embed.new" -maxdepth 2 -name toolchain.json | head -1)
          if [ -n "$inner" ]; then
              mv "$(dirname "$inner")" "$D/usr/local/lib/lsm/hao-embed.tmp"
              rm -rf "$D/usr/local/lib/lsm/hao-embed.new"
              mv "$D/usr/local/lib/lsm/hao-embed.tmp" "$D/usr/local/lib/lsm/hao-embed.new"
          fi
      fi
      if [ -f "$D/usr/local/lib/lsm/hao-embed.new/python.tar.gz" ] && \
         [ ! -x "$D/usr/local/lib/lsm/hao-embed.new/python/bin/python3" ]; then
        mkdir -p "$D/usr/local/lib/lsm/hao-embed.new/python"
        tar --no-same-owner -xzf "$D/usr/local/lib/lsm/hao-embed.new/python.tar.gz" \
            -C "$D/usr/local/lib/lsm/hao-embed.new/python" --strip-components=1 2>/dev/null || true
        rm -f "$D/usr/local/lib/lsm/hao-embed.new/python.tar.gz"
      fi
      rm -rf "$D/usr/local/lib/lsm/hao-embed"
      mv "$D/usr/local/lib/lsm/hao-embed.new" "$D/usr/local/lib/lsm/hao-embed"
      chmod -R go-w "$D/usr/local/lib/lsm" 2>/dev/null || true
      find "$D/usr/local/lib/lsm" -perm -6000 -exec chmod a-s {} + 2>/dev/null || true
    else
      log "hao-embed toolchain extract failed; preparer held"
    fi
  fi
  chmod 1777 "$D/Library/Application Support/LSM/requests" 2>/dev/null || true
  chmod 700 "$D/Library/Application Support/LSM/arm64-originals" 2>/dev/null || true
  if [ -x "$D/usr/local/lib/lsm/hao-embed/python/bin/python3" ]; then
    cat > "$D/Library/LaunchDaemons/com.lsm.arm64-preparer.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>Label</key><string>com.lsm.arm64-preparer</string>
  <key>ProgramArguments</key><array>
    <string>/usr/local/lib/lsm/hao-embed/python/bin/python3</string>
    <string>/usr/local/lib/lsm/lsm-arm64-preparer.py</string>
    <string>serve</string>
  </array>
  <key>RunAtLoad</key><true/>
  <!-- Poll the request queue. WatchPaths can miss events and changes
       to the directory's permissions can repeatedly trigger it. -->
  <key>StartInterval</key><integer>30</integer>
  <key>ThrottleInterval</key><integer>5</integer>
  <key>StandardOutPath</key><string>/var/log/lsm-arm64-preparer.log</string>
  <key>StandardErrorPath</key><string>/var/log/lsm-arm64-preparer.log</string>
</dict></plist>
PLIST
    chown 0:0 "$D/Library/LaunchDaemons/com.lsm.arm64-preparer.plist" 2>/dev/null || true
    chmod 644 "$D/Library/LaunchDaemons/com.lsm.arm64-preparer.plist"
    log "arm64 preparer daemon + hao-embed toolchain installed"
  else
    log "hao-embed toolchain absent; arm64 preparer held (no rename fallback)"
  fi
  cat > "$H/Library/LaunchAgents/com.lsm.arm64-fixer.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>Label</key><string>com.lsm.arm64-fixer</string>
  <key>ProgramArguments</key><array>
    <string>/bin/sh</string>
    <string>/Users/$U/.local/share/lsm/guest-agent/lsm-arm64-fixer.sh</string>
  </array>
  <key>RunAtLoad</key><true/>
  <key>WatchPaths</key><array>
    <string>/Applications</string>
    <string>/Users/$U/Applications</string>
  </array>
  <!-- WatchPaths can miss a Finder copy into /Applications
       (measured 2026-12-22); poll every minute as well. -->
  <key>StartInterval</key><integer>60</integer>
  <key>ThrottleInterval</key><integer>10</integer>
</dict></plist>
EOF
  log "arm64 watcher installed"
fi
chown -R "$UID_:20" "$H/.local/share/lsm" 2>/dev/null || true
write_result
log "repair done: user=$RESULT_USER agent_updated=$RESULT_AGENT_UPDATED tcc=$RESULT_TCC ssh=$RESULT_SSH btm_mcx=$RESULT_BTM_MCX"
[ "$RESULT_TCC" = granted ]
