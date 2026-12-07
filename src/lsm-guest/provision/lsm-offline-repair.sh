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
write_result() {
  out="user=$RESULT_USER
agent_updated=$RESULT_AGENT_UPDATED
codesign_in_recovery=$RESULT_CODESIGN
tcc=$RESULT_TCC
ssh_enabled=$RESULT_SSH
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
         lsm-guest-agent Info.plist lsm.png VERSION.txt; do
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
# Managed Preferences are read by backgroundtaskmanagement (mcx) and
# usernotificationsd without an MDM profile: notificationsettings
# disables com.apple.btmnotificationagent banners, servicemanagement
# auto-approves the agent label/bundle. Written system-wide and for
# the LSM user; existing files are merged by defaults write.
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

# Direct Managed Preferences files are removed by the profile daemon on
# boot when no configuration profile backs them (measured Tahoe
# 2026-12-07: /Library/Managed Preferences was empty after the repair
# reboot and the BTM advisory returned). Stage a real configuration
# profile in ConfigurationProfiles/Setup instead: macOS installs
# profiles found there on the next boot, which then materialises the
# notificationsettings/servicemanagement Managed Preferences itself.
# Clearing .profileSetupDone makes an already-booted system process
# the Setup folder again.
CPSETUP="$D/private/var/db/ConfigurationProfiles/Setup"
mkdir -p "$CPSETUP"
cat >"$CPSETUP/com.lsm.btm-suppression.mobileconfig" <<'LSM_PROFILE'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>PayloadContent</key>
	<array>
		<dict>
			<key>NotificationSettings</key>
			<array>
				<dict>
					<key>AlertType</key>
					<integer>0</integer>
					<key>BadgesEnabled</key>
					<false/>
					<key>BundleIdentifier</key>
					<string>com.apple.btmnotificationagent</string>
					<key>CriticalAlertEnabled</key>
					<false/>
					<key>NotificationsEnabled</key>
					<false/>
					<key>ShowInLockScreen</key>
					<false/>
					<key>ShowInNotificationCenter</key>
					<false/>
					<key>SoundsEnabled</key>
					<false/>
				</dict>
				<dict>
					<key>AlertType</key>
					<integer>0</integer>
					<key>BadgesEnabled</key>
					<false/>
					<key>BundleIdentifier</key>
					<string>com.apple.BTMNotificationAgent</string>
					<key>CriticalAlertEnabled</key>
					<false/>
					<key>NotificationsEnabled</key>
					<false/>
					<key>ShowInLockScreen</key>
					<false/>
					<key>ShowInNotificationCenter</key>
					<false/>
					<key>SoundsEnabled</key>
					<false/>
				</dict>
			</array>
			<key>PayloadDisplayName</key>
			<string>Notifications</string>
			<key>PayloadIdentifier</key>
			<string>com.lsm.btm-suppression.notifications</string>
			<key>PayloadType</key>
			<string>com.apple.notificationsettings</string>
			<key>PayloadUUID</key>
			<string>4D6AD8A3-D87F-4A0A-97C1-792760217A7F</string>
			<key>PayloadVersion</key>
			<integer>1</integer>
		</dict>
		<dict>
			<key>PayloadDisplayName</key>
			<string>Service Management - Managed Login Items</string>
			<key>PayloadIdentifier</key>
			<string>com.lsm.btm-suppression.servicemanagement</string>
			<key>PayloadType</key>
			<string>com.apple.servicemanagement</string>
			<key>PayloadUUID</key>
			<string>3B4D9E37-7AF2-4CF3-9EC2-21FA249F2B03</string>
			<key>PayloadVersion</key>
			<integer>1</integer>
			<key>Rules</key>
			<array>
				<dict>
					<key>RuleType</key>
					<string>Label</string>
					<key>RuleValue</key>
					<string>com.lsm.guestagent</string>
				</dict>
				<dict>
					<key>RuleType</key>
					<string>Label</string>
					<key>RuleValue</key>
					<string>com.lsm.keepawake</string>
				</dict>
				<dict>
					<key>RuleType</key>
					<string>Label</string>
					<key>RuleValue</key>
					<string>com.lsm.powerpolicy</string>
				</dict>
				<dict>
					<key>RuleType</key>
					<string>BundleIdentifier</string>
					<key>RuleValue</key>
					<string>com.lsm.guestagent</string>
				</dict>
			</array>
		</dict>
	</array>
	<key>PayloadDescription</key>
	<string>Suppresses the background-item advisory for the LSM guest agent and approves its login item.</string>
	<key>PayloadDisplayName</key>
	<string>Linux Subsystem for macOS Background Items</string>
	<key>PayloadIdentifier</key>
	<string>com.lsm.btm-suppression</string>
	<key>PayloadOrganization</key>
	<string>Linux Subsystem for macOS</string>
	<key>PayloadRemovalDisallowed</key>
	<false/>
	<key>PayloadScope</key>
	<string>System</string>
	<key>PayloadType</key>
	<string>Configuration</string>
	<key>PayloadUUID</key>
	<string>2CB05D74-E4FD-440E-8A61-AF1C49E30E2B</string>
	<key>PayloadVersion</key>
	<integer>1</integer>
</dict>
</plist>
LSM_PROFILE
chmod 644 "$CPSETUP/com.lsm.btm-suppression.mobileconfig"
rm -f "$D/private/var/db/ConfigurationProfiles/.profileSetupDone" \
      "$CPSETUP/.profileSetupDone"
log "BTM suppression profile staged for next-boot install"

# User-level notification prefs (see install-in-guest-linux.sh):
# usernoted honours com.apple.ncprefs per-bundle flags, and flags
# must be an INTEGER 0; a string "0" is ignored (measured on Tahoe).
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
CODESIGN=$(find_tool codesign || true)
CSREQ=$(find_tool csreq || true)
if [ -n "$CODESIGN" ] && [ -n "$CSREQ" ]; then
  RESULT_CODESIGN=true
  log "codesign/csreq: $CODESIGN"
fi

# If Recovery can sign, install the new bundle system-wide first so its
# final identity is what the TCC rows below key on.
if [ "$RESULT_CODESIGN" = true ] && [ -f "$P/lsm-guest-agent" ]; then
  STAGE=$(mktemp -d /tmp/lsm-repair.XXXXXX)
  mkdir -p "$STAGE/lsm-guest-agent.app/Contents/MacOS" \
           "$STAGE/lsm-guest-agent.app/Contents/Resources"
  cp "$P/lsm-guest-agent" "$STAGE/lsm-guest-agent.app/Contents/MacOS/lsm-guest-agent"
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

grant_ok=false
if [ "$RESULT_AGENT_UPDATED" = true ]; then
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
        SQL="$SQL INSERT INTO access (service,client,client_type,auth_value,auth_reason,auth_version,csreq,flags,last_modified)
          VALUES ('$service','$c',$t,2,4,1,X'$CSREQ_HEX',0,$NOW)
          ON CONFLICT(service,client,client_type,indirect_object_identifier) DO UPDATE SET
            auth_value=2,auth_reason=4,auth_version=1,csreq=excluded.csreq,flags=0,last_modified=$NOW;"
      done
    done
    SQL="$SQL COMMIT;"
    if "$SQLITE" "$TCC_DB" "$SQL" >/dev/null 2>&1; then grant_ok=true; fi
  fi
  rm -f "$CSREQ_FILE"
fi
if [ "$grant_ok" != true ]; then
  # Copy the csreq from the agent's existing ScreenCapture row: the same
  # signed identity then holds Accessibility + PostEvent too. This is the
  # path when Recovery has no codesign (the usual case).
  ROWS=$("$SQLITE" "$TCC_DB" \
    "SELECT count(*) FROM access WHERE service='kTCCServiceScreenCapture' AND auth_value=2 AND (client='$IDENTIFIER' OR client LIKE '%lsm-guest-agent%');" \
    2>/dev/null || echo 0)
  case "$ROWS" in ''|*[!0-9]*) ROWS=0 ;; esac
  if [ "$ROWS" -gt 0 ]; then
    SQL="BEGIN IMMEDIATE;
      INSERT INTO access (service,client,client_type,auth_value,auth_reason,auth_version,csreq,flags,last_modified)
        SELECT 'kTCCServiceAccessibility',client,client_type,2,auth_reason,auth_version,csreq,flags,$NOW
        FROM access WHERE service='kTCCServiceScreenCapture' AND auth_value=2
          AND (client='$IDENTIFIER' OR client LIKE '%lsm-guest-agent%')
        ON CONFLICT(service,client,client_type,indirect_object_identifier) DO UPDATE SET
          auth_value=2,csreq=excluded.csreq,last_modified=$NOW;
      INSERT INTO access (service,client,client_type,auth_value,auth_reason,auth_version,csreq,flags,last_modified)
        SELECT 'kTCCServicePostEvent',client,client_type,2,auth_reason,auth_version,csreq,flags,$NOW
        FROM access WHERE service='kTCCServiceScreenCapture' AND auth_value=2
          AND (client='$IDENTIFIER' OR client LIKE '%lsm-guest-agent%')
        ON CONFLICT(service,client,client_type,indirect_object_identifier) DO UPDATE SET
          auth_value=2,csreq=excluded.csreq,last_modified=$NOW;
      COMMIT;"
    if "$SQLITE" "$TCC_DB" "$SQL" >/dev/null 2>&1; then grant_ok=true; fi
  else
    log "no granted ScreenCapture row for lsm-guest-agent to copy csreq from"
  fi
fi

if [ "$grant_ok" = true ]; then
  AX=$("$SQLITE" "$TCC_DB" \
    "SELECT count(*) FROM access WHERE service='kTCCServiceAccessibility' AND auth_value=2 AND (client='$IDENTIFIER' OR client LIKE '%lsm-guest-agent%');" \
    2>/dev/null || echo 0)
  PE=$("$SQLITE" "$TCC_DB" \
    "SELECT count(*) FROM access WHERE service='kTCCServicePostEvent' AND auth_value=2 AND (client='$IDENTIFIER' OR client LIKE '%lsm-guest-agent%');" \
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

chown -R "$UID_:20" "$H/.local/share/lsm" 2>/dev/null || true
write_result
log "repair done: user=$RESULT_USER agent_updated=$RESULT_AGENT_UPDATED tcc=$RESULT_TCC ssh=$RESULT_SSH"
[ "$RESULT_TCC" = granted ]
