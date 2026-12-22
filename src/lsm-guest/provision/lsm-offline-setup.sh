#!/bin/sh
# Runs in macOS Recovery against the installed system's Data volume. Prepares a fresh macOS so it
# boots straight to an auto-logged-in session with remote login on, without Setup Assistant.
# Writes only to the Data volume; the sealed system volume is never touched.
#
#   sh lsm-offline-setup.sh <payload dir>
set -eu
P=${1:?payload dir}
log() { echo "lsm-setup: $*"; }
# Diagnostics that must survive the Recovery session: GGWORK when it
# is mounted (Golden Gate), else /tmp. Never the payload (read-only,
# and it holds the password).
DIAG_LOG=""
for d in /Volumes/GGWORK "${LSM_OFFLINE_VOLUMES_DIR:-/Volumes}/GGWORK"; do
    if [ -d "$d" ] && [ -w "$d" ]; then DIAG_LOG="$d/account-error.log"; break; fi
done
[ -n "$DIAG_LOG" ] || DIAG_LOG=/tmp/lsm-offline-error.log
diag() { log "$*"; echo "lsm-setup: $*" >> "$DIAG_LOG" 2>/dev/null || true; }

# The Data volume: the APFS volume with the Data role on the internal disk.
# LSM_OFFLINE_DATA_VOLUME is a test-only override (mocked fixture volume);
# LSM_OFFLINE_VOLUMES_DIR likewise overrides the /Volumes scan root.
D=${LSM_OFFLINE_DATA_VOLUME:-}
VOLUMES=${LSM_OFFLINE_VOLUMES_DIR:-/Volumes}
if [ -z "$D" ]; then
# Score Data-role candidates instead of taking the last one seen:
# Golden Gate assembly leaves GGKIT/GGWORK/LSMPAYLOAD mounted beside
# the target, and the installer Recovery may expose its own volumes.
# The target Data volume has a sibling System volume (same APFS
# volume group, "<name> - Data" next to "<name>") and a dslocal node.
# Already-mounted volumes are adopted as-is; one nested level is
# scanned too (a volume mounted under another volume's folder, or a
# nobrowse mount point created by an earlier attempt).
score_candidate() {
    v=$1
    case "$v" in */Installer|*/RECOVERY|*/LSMPAYLOAD|*/GGKIT|*/GGWORK|\
*"macOS Base System"|*"Base System") return 0 ;; esac
    [ -d "$v/private/var" ] || return 0
    score=0
    if diskutil info "$v" 2>/dev/null | grep -q "APFS Volume Role: *Data"; then score=$((score+2)); fi
    [ -d "$v/private/var/db/dslocal/nodes/Default" ] && score=$((score+2))
    # Golden Gate assembly installs the wphelper LaunchAgent on the
    # target Data volume before this script runs: a unique marker
    # that no installer/Recovery Data volume carries.
    [ -f "$v/Library/LaunchAgents/local.wphelper.plist" ] && score=$((score+8))
    case "$v" in *" - Data")
        [ -f "${v% - Data}/System/Library/CoreServices/SystemVersion.plist" ] && score=$((score+4)) ;;
    esac
    diag "data candidate: $v score=$score"
    if [ "$score" -gt "$best" ]; then best=$score; D=$v; fi
}
scan_data_volume() {
    D=""; best=-1
    for v in "$VOLUMES"/*; do
        [ -d "$v" ] || continue
        score_candidate "$v"
        for nested in "$v"/*; do
            [ -d "$nested/private/var" ] || continue
            score_candidate "$nested"
        done
    done
    # Accept only a convincing Data volume (Data role + dslocal, or a
    # sibling System volume). Anything weaker is probably Recovery.
    [ "$best" -ge 4 ] || D=""
}
scan_data_volume
attempt=0
while [ -z "$D" ] && [ "$attempt" -lt 3 ]; do
    attempt=$((attempt+1))
    # The target Data volume is likely unmounted (assembly fixup
    # unmounts it). Mount every APFS Data/System volume and rescan,
    # with retries: APFS containers can still be settling right
    # after assembly. diskutil mount alone does not mount these
    # volumes in Recovery (verified 2026-12-12: ACCOUNT_RC:2,
    # volumes stayed Not Mounted); the nobrowse APFS mount
    # recovery-install.sh itself uses works.
    diag "no mounted Data volume; mount attempt $attempt/3"
    for dev in $(diskutil apfs list 2>/dev/null | awk '/APFS Volume Disk \(Role\):/ && /\((Data|System)\)/ {print $5}'); do
        if diskutil mount "$dev" >>"$DIAG_LOG" 2>&1; then
            diag "diskutil mount $dev: ok"
        else
            diag "diskutil mount $dev: failed (rc=$?)"
        fi
        mp=$(diskutil info "$dev" 2>/dev/null | awk -F': *' '/Mount Point/ {print $2}')
        case "$mp" in ""|"Not Mounted")
            mkdir -p "$VOLUMES/lsm-$dev" 2>/dev/null || true
            if mount -o nobrowse -t apfs "/dev/$dev" "$VOLUMES/lsm-$dev" >>"$DIAG_LOG" 2>&1; then
                diag "nobrowse mount /dev/$dev -> $VOLUMES/lsm-$dev: ok"
            else
                diag "nobrowse mount /dev/$dev: failed (rc=$?)"
                # Last resort: explicit mount point via diskutil.
                diskutil mount -mountPoint "$VOLUMES/lsm-$dev" "$dev" >>"$DIAG_LOG" 2>&1 \
                    && diag "diskutil mount -mountPoint $dev: ok" \
                    || diag "diskutil mount -mountPoint $dev: failed (rc=$?)"
            fi
            ;;
        *) diag "$dev already mounted at $mp" ;;
        esac
    done
    scan_data_volume
    [ -n "$D" ] || sleep 2
done
fi
[ -n "$D" ] && [ -d "$D/private/var" ] || {
    diag "no Data volume after mount retries; mounted volumes and APFS layout follow"
    ls -1 "$VOLUMES" 2>/dev/null || true
    ls -1 "$VOLUMES" 2>/dev/null >> "$DIAG_LOG" || true
    diskutil apfs list 2>/dev/null | grep -E 'APFS Container|APFS Volume Disk|Name:|Mount Point:' || true
    diskutil apfs list >> "$DIAG_LOG" 2>&1 || true
    exit 2
}
log "data volume: $D"

DS="$D/private/var/db/dslocal/nodes/Default"
# User-chosen fresh-install settings (payload "settings", key=value). Absent
# settings keep the historical Windows runtime account as a fallback only.
U=lsm; DISPLAY_NAME=LSM; LANGUAGE=en-US; REGION=US
KEYBOARD=com.apple.keylayout.US; TIMEZONE=UTC
if [ -f "$P/settings" ]; then
    while IFS='=' read -r k v; do
        case "$k" in
            username) U=$v ;;
            display_name) DISPLAY_NAME=$v ;;
            language) LANGUAGE=$v ;;
            region) REGION=$v ;;
            keyboard) KEYBOARD=$v ;;
            timezone) TIMEZONE=$v ;;
        esac
    done < "$P/settings"
fi
case "$U" in ''|root|admin|daemon|nobody|loginwindow|_mbsetupuser|*[!a-z0-9_-]*)
    log "invalid account name in payload settings"; exit 2 ;;
esac
UID_=501
PW=$(cat "$P/password")

# 1. Account: dscl against the offline directory node.
# On a resume the account may already exist from the earlier attempt;
# dscl -passwd/-delete on an existing user demand the old password /
# fail with eDSPermissionError offline (verified 2026-12-12), so an
# existing record is kept as-is. Resume therefore expects the same
# password to be re-entered; kcpassword below is rewritten from the
# payload either way.
ACCOUNT_EXISTED=0
if dscl -f "$DS" localonly -read "/Local/Target/Users/$U" >/dev/null 2>&1; then
    ACCOUNT_EXISTED=1
else
    dscl -f "$DS" localonly -create "/Local/Target/Users/$U"
    dscl -f "$DS" localonly -create "/Local/Target/Users/$U" UserShell /bin/zsh
    dscl -f "$DS" localonly -create "/Local/Target/Users/$U" RealName "$DISPLAY_NAME"
    dscl -f "$DS" localonly -create "/Local/Target/Users/$U" UniqueID $UID_
    dscl -f "$DS" localonly -create "/Local/Target/Users/$U" PrimaryGroupID 20
    dscl -f "$DS" localonly -create "/Local/Target/Users/$U" NFSHomeDirectory "/Users/$U"
    dscl -f "$DS" localonly -passwd "/Local/Target/Users/$U" "$PW"
    dscl -f "$DS" localonly -append "/Local/Target/Groups/admin" GroupMembership "$U"
    dscl -f "$DS" localonly -append "/Local/Target/Groups/com.apple.access_ssh" GroupMembership "$U" 2>/dev/null || true
fi
H="$D/Users/$U"
mkdir -p "$H/.ssh" "$H/Library/Preferences" "$H/Library/LaunchAgents"
touch "$H/.ssh/authorized_keys"
while IFS= read -r key; do
    [ -n "$key" ] || continue
    grep -qxF "$key" "$H/.ssh/authorized_keys" || printf '%s\n' "$key" >> "$H/.ssh/authorized_keys"
done < "$P/authorized_keys"
chmod 700 "$H/.ssh"; chmod 600 "$H/.ssh/authorized_keys"
# LSM runs its maintenance (runtime profile, app installs) with sudo, without a prompt.
mkdir -p "$D/private/etc/sudoers.d"
rm -f "$D/private/etc/sudoers.d/$U"
echo "$U ALL=(ALL) NOPASSWD: ALL" > "$D/private/etc/sudoers.d/$U"
chown 0:0 "$D/private/etc/sudoers.d/$U"; chmod 440 "$D/private/etc/sudoers.d/$U"
log "account ready"

# 2. Skip Setup Assistant (system and per-user).
touch "$D/private/var/db/.AppleSetupDone"
touch "$D/private/var/db/.AppleDiagnosticsSetupDone" 2>/dev/null || true
SYS=${LSM_OFFLINE_SYSTEM_VOLUME:-}
if [ -z "$SYS" ]; then
    SYS="${D% - Data}"
    if [ ! -f "$SYS/System/Library/CoreServices/SystemVersion.plist" ]; then
        for v in /Volumes/*; do
            case "$v" in */Installer|*/RECOVERY|*/LSMPAYLOAD|*/GGKIT|*/GGWORK) continue ;; esac
            if [ -f "$v/System/Library/CoreServices/SystemVersion.plist" ]; then SYS=$v; break; fi
        done
    fi
fi
VER=$(defaults read "$SYS/System/Library/CoreServices/SystemVersion" ProductVersion 2>/dev/null || true)
BLD=$(defaults read "$SYS/System/Library/CoreServices/SystemVersion" ProductBuildVersion 2>/dev/null || true)
# Per-user screens after the first login ("Update Mac Automatically", App Store, sync, …): every
# DidSee key Tahoe's Setup Assistant knows (grep -ao 'DidSee[A-Za-z0-9]*' on Setup Assistant.app),
# plus the older ones, and no reason for the per-user mini setup to launch.
SA="$H/Library/Preferences/com.apple.SetupAssistant.plist"
for k in DidSeeAccessibility DidSeeActivationLock DidSeeAgeRange DidSeeAnalytics DidSeeAppStore DidSeeAppearance \
         DidSeeAppearanceSetup DidSeeApplePaySetup DidSeeAutoUpdatePrompt DidSeeCloudSetup DidSeeCrashReporter \
         DidSeeDiagnostics DidSeeDiskEncryption DidSeeFileVault DidSeeLockdownMode DidSeePrivacy DidSeeSafety \
         DidSeeScreenTime DidSeeSiriSetup DidSeeSyncSetup DidSeeSyncSetup2 DidSeeTermsOfAddress DidSeeTouchIDSetup \
         DidSeeiCloudLoginForStorageServices DidSeeTrueTone DidSeeIntelligence DidSeeAvatarSetup DidSeeWallpaper; do
    defaults write "$SA" "$k" -bool true
done
[ -n "$VER" ] && defaults write "$SA" DidSeeNewFeaturesProductVersion -string "$VER"
# The installed version exactly: MiniBuddy (Setup Assistant -MiniBuddyYes) launches when these
# differ from the running system, and a fake "newer" 99Z999 differs too (it came up later and
# LSM hid every app window behind its setup guard).
defaults write "$SA" LastSeenCloudProductVersion -string "${VER:-99}"
defaults write "$SA" LastSeenSyncProductVersion -string "${VER:-99}"
defaults write "$SA" LastSeenDiagnosticsProductVersion -string "${VER:-99}"
defaults write "$SA" LastSeenSiriProductVersion -string "${VER:-99}"
defaults write "$SA" LastSeenBuddyBuildVersion -string "${BLD:-99Z999}"
defaults write "$SA" GestureMovieSeen none
defaults write "$SA" MiniBuddyLaunchReason -int 0
defaults write "$SA" MiniBuddyLaunchedPostMigration -bool true
defaults write "$SA" MiniBuddyShouldLaunchToResumeSetup -bool false
defaults write "$SA" SkipFirstLoginOptimization -bool true
# Opt out of macOS Analytics so MiniBuddy does not prompt to share diagnostics on Tahoe.
DIAG_DIR="$D/Library/Application Support/CrashReporter"
mkdir -p "$DIAG_DIR"
DIAG="$DIAG_DIR/DiagnosticMessagesHistory.plist"
defaults write "$DIAG" AutoSubmit -bool false
defaults write "$DIAG" AutoSubmitVersion -int 4
defaults write "$DIAG" ThirdPartyDataSubmit -bool false
defaults write "$DIAG" ThirdPartyDataSubmitVersion -int 4
defaults write "$DIAG" SeedOptOut -bool true
chmod 644 "$DIAG" 2>/dev/null || true
# Apple's license ("Terms and Conditions", then "welcome / Get Started"): Setup Assistant shows it
# while the installer's cookie exists ("Showing terms because cookie exists"); Agree deletes the
# cookie and records the first-run tasks as done. The user accepted the license with LSM's
# Install button, so do the same here.
rm -f "$D/private/var/db/.AppleSetupTermsOfService" "$D/private/var/db/.AppleSetupResume"
GSA="$D/Library/Preferences/com.apple.SetupAssistant"
defaults write "$GSA" DidRunFLO -bool true
defaults write "$GSA" DidSeeCloudSetup -bool true
defaults write "$GSA" MiniBuddyLaunchReason -int 0
defaults write "$GSA" MiniBuddyLaunchedPostMigration -bool true
defaults write "$GSA" MiniBuddyShouldLaunchToResumeMigration -bool false
defaults write "$GSA" MiniBuddyShouldLaunchToResumeSetup -bool false
defaults write "$GSA" PostMacBuddyCleanupCompleted -bool true
[ -n "$VER" ] && defaults write "$GSA" LastPreLoginTasksPerformedVersion -string "$VER"
[ -n "$BLD" ] && defaults write "$GSA" LastPreLoginTasksPerformedBuild -string "$BLD"
log "setup assistant skipped (license agreed${VER:+, macOS $VER $BLD})"
# MDM-style skip keys, as a device-management server would set them, so Setup Assistant has
# nothing left to show even if it starts once more (it came back on some Tahoe first boots):
#  - no device-enrollment record: no Remote Management screen and no network wait for one,
#  - SkipSetupItems for every pane, system-wide and for LSM's user.
CP="$D/private/var/db/ConfigurationProfiles/Settings"
mkdir -p "$CP"
touch "$CP/.cloudConfigProfileInstalled" "$CP/.cloudConfigRecordNotFound"
rm -f "$CP/.cloudConfigHasActivationRecord" "$CP/.cloudConfigRecordFound"
SKIP="Accessibility Appearance AppleID AppStore Biometric Diagnostics DisplayTone FileVault iCloudDiagnostics \
iCloudStorage Intelligence Keyboard Location Lockdown OSShowcase Payment Privacy Region Restore \
ScreenSaver ScreenTime Siri SoftwareUpdate TermsOfAddress TOS TouchIDSetup UnlockWithWatch Wallpaper \
Welcome AdditionalPrivacySettings Safety TapToSetup EnableLockdownMode Registration"
MP="$D/Library/Managed Preferences"
for plist in "$MP/com.apple.SetupAssistant.managed.plist" "$MP/$U/com.apple.SetupAssistant.managed.plist"; do
    mkdir -p "$(dirname "$plist")"
    rm -f "$plist"
    defaults write "$plist" SkipSetupItems -array $SKIP
    defaults write "$plist" SkipCloudSetup -bool true
    defaults write "$plist" SkipiCloudStorageSetup -bool true
    defaults write "$plist" SkipPrivacySetup -bool true
    defaults write "$plist" SkipSiriSetup -bool true
    defaults write "$plist" SkipTrueTone -bool true
    defaults write "$plist" SkipScreenTime -bool true
    defaults write "$plist" SkipTouchIDSetup -bool true
    defaults write "$plist" SkipFirstLoginOptimization -bool true
    chmod 644 "$plist"
done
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
MCX_PLIST_BACKUP_DIR="$D/Library/LSM/mcx-plist-backup"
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
log "btm_mcx=notificationsettings=$mcx_notifications,servicemanagement=$mcx_servicemanagement,plist_computer=$mcx_plist_computer,plist_user=$mcx_plist_user"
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
touch "$H/.skipbuddy"
log "setup assistant skip keys written"

# 3. Automatic login (kcpassword holds the password, obfuscated as macOS expects).
# Existing account (resume): keep the kcpassword written when the
# account was created, since its password cannot be reset offline
# and a re-entered payload password may differ.
if [ "$ACCOUNT_EXISTED" -eq 1 ] && [ -f "$D/private/etc/kcpassword" ]; then
    log "existing account: keeping original kcpassword"
else
    cp "$P/kcpassword" "$D/private/etc/kcpassword" 2>/dev/null || cp "$P/kcpassword" "$D/private/var/db/kcpassword"
fi
chmod 600 "$D/private/etc/kcpassword" 2>/dev/null || true
defaults write "$D/Library/Preferences/com.apple.loginwindow" autoLoginUser "$U"
defaults write "$D/Library/Preferences/com.apple.loginwindow" DisableScreenLock -bool true
log "auto login on"

# 4. Remote login (sshd) for the host's runtime service; reached only through 127.0.0.1 forwarding.
OVR="$D/private/var/db/com.apple.xpc.launchd/disabled.plist"
mkdir -p "$(dirname "$OVR")"
[ -f "$OVR" ] || defaults write "$OVR" _lsm -bool true
defaults write "$OVR" com.openssh.sshd -bool false
log "ssh enabled"

# 5. Runtime profile: per-user settings that cut background work and keep the display awake.
#    System daemons on the sealed volume stay as Apple ships them (the volume can't be modified);
#    they are disabled through the launchd override database, which lives on the Data volume.
for svc in com.apple.photoanalysisd com.apple.mediaanalysisd com.apple.photolibraryd com.apple.suggestd \
           com.apple.knowledge-agent com.apple.siriknowledged com.apple.assistantd com.apple.Siri.agent \
           com.apple.tipsd com.apple.gamed com.apple.newsd com.apple.weatherd com.apple.ScreenTimeAgent \
           com.apple.findmy.findmylocateagent com.apple.familycircled com.apple.followupd com.apple.parsecd \
           com.apple.intelligenceplatformd com.apple.generativeexperiencesd com.apple.spotlightknowledged; do
    defaults write "$D/private/var/db/com.apple.xpc.launchd/disabled.$UID_.plist" "$svc" -bool true
done
# Keep com.apple.mds enabled (as lsm-trim.sh does): disabling mds before first login deadlocks
# SettingsUAUPlugin/IndexSettings inside UserAccountUpdater and blocks Finder from starting.
for svc in com.apple.backupd-helper com.apple.backupd com.apple.metadata.mds.spindump \
           com.apple.softwareupdated com.apple.mobile.softwareupdated com.apple.analyticsd \
           com.apple.ReportCrash.Root com.apple.diagnosticd.osactivity; do
    defaults write "$OVR" "$svc" -bool true
done
defaults write "$D/Library/Preferences/com.apple.SoftwareUpdate" AutomaticCheckEnabled -bool false
defaults write "$D/Library/Preferences/com.apple.SoftwareUpdate" AutomaticDownload -bool false
# "Install macOS updates" on, while checks and downloads stay off: nothing is ever downloaded,
# so nothing installs. With it off, Tahoe's MiniBuddy ran its "Update Mac Automatically" upsell
# (MBTargetUserAutoUpdateEnrollmentUpsell) at every login, covering the session.
defaults write "$D/Library/Preferences/com.apple.SoftwareUpdate" AutomaticallyInstallMacOSUpdates -bool true
defaults write "$D/Library/Preferences/com.apple.TimeMachine" AutoBackup -bool false
defaults write "$D/Library/Preferences/com.apple.TimeMachine" DoNotOfferNewDisksForBackup -bool true
defaults write "$H/Library/Preferences/com.apple.screensaver" idleTime -int 0
defaults write "$D/Library/Preferences/com.apple.PowerManagement" "AC Power" -dict "Display Sleep Timer" -int 0 "System Sleep Timer" -int 0 "Disk Sleep Timer" -int 0 "Power Nap" -int 0 "Standby" -int 0 "AutoPowerOff" -int 0
# Dock stays visible: desktop mode must show it (rootless windows are
# captured per-window, so a visible Dock does not leak into app windows).
defaults write "$H/Library/Preferences/com.apple.dock" autohide -bool false
defaults write "$H/Library/Preferences/com.apple.dock" no-bouncing -bool true
defaults write "$H/Library/Preferences/com.apple.dock" launchanim -bool false
# Full visual effects by default (Liquid Glass / Metal): the guest
# agent applies the per-VM guest-performance mode at runtime, so
# fresh installs must not hardcode reduced transparency/motion
# (measured 2026-12-15: Golden Gate looked non-Metal, solid Dock).
defaults write "$H/Library/Preferences/com.apple.universalaccess" reduceMotion -bool false
defaults write "$H/Library/Preferences/com.apple.universalaccess" reduceTransparency -bool false
defaults write "$H/Library/Preferences/com.apple.Accessibility" ReduceMotionEnabled -bool false
defaults write "$H/Library/Preferences/com.apple.Accessibility" ReduceTransparencyEnabled -bool false
defaults write "$H/Library/Preferences/NSGlobalDomain" NSAutomaticWindowAnimationsEnabled -bool false
defaults write "$H/Library/Preferences/com.apple.loginwindow" TALLogoutSavesState -bool false
# Record the current macOS build/version for UserAccountUpdater so loginwindow launches Dock and
# Finder directly instead of stalling on first-login UserAccountUpdater/IndexSettings plugins.
if [ -n "$VER" ] && [ -n "$BLD" ]; then
    defaults write "$H/Library/Preferences/com.apple.loginwindow" BuildVersionStampAsString -string "$BLD"
    defaults write "$H/Library/Preferences/com.apple.loginwindow" SystemVersionStampAsString -string "$VER"
    defaults write "$H/Library/Preferences/com.apple.loginwindow" lastUpdatedBuildVersion -string "$BLD"
    defaults write "$H/Library/Preferences/com.apple.loginwindow" lastUpdatedSystemVersion -string "$VER"
    defaults write "$H/Library/Preferences/com.apple.UserAccountUpdater" lastUpdatedBuildVersion -string "$BLD"
    defaults write "$H/Library/Preferences/com.apple.UserAccountUpdater" lastUpdatedSystemVersion -string "$VER"
fi
touch "$H/.hushlogin"
# Spotlight indexing off for the system volume (index lives on Data).
touch "$D/.metadata_never_index" 2>/dev/null || true
log "runtime profile applied"

# 5b. User-chosen language/region/keyboard/time zone. Any combination is
# allowed: the locale is language(+script) with the chosen region (a region
# already inside the language tag is replaced, never duplicated), English is
# added as the fallback preferred language so an unlocalized choice still
# boots to a usable desktop, and ABC is always enabled next to the chosen
# keyboard/input method so typing can never be stranded.
LOCALE_BASE=$(printf %s "$LANGUAGE" | awk -F- '{print $1 (length($2)==4 ? "-" $2 : "")}')
LOCALE="${LOCALE_BASE}_${REGION}"
for gp in "$H/Library/Preferences/.GlobalPreferences.plist" \
          "$D/Library/Preferences/.GlobalPreferences.plist"; do
    mkdir -p "$(dirname "$gp")"
    case "$LANGUAGE" in
        en|en-*) defaults write "$gp" AppleLanguages -array "$LANGUAGE" ;;
        *)       defaults write "$gp" AppleLanguages -array "$LANGUAGE" "en" ;;
    esac
    defaults write "$gp" AppleLocale -string "$LOCALE"
done
ABC_ENTRY="{ InputSourceKind = 'Keyboard Layout'; 'KeyboardLayout ID' = 0; 'KeyboardLayout Name' = 'com.apple.keylayout.ABC'; }"
case "$KEYBOARD" in
    com.apple.inputmethod.*)
        IM_BUNDLE=$(printf %s "$KEYBOARD" | awk -F. '{if (NF>4) print $1"."$2"."$3"."$4; else print $0}')
        defaults write "$H/Library/Preferences/com.apple.HIToolbox" AppleEnabledInputSources -array \
            "{ 'Bundle ID' = '$IM_BUNDLE'; InputSourceKind = 'Keyboard Input Method'; }" \
            "{ 'Input Mode' = '$KEYBOARD'; InputSourceKind = 'Input Mode'; }" \
            "$ABC_ENTRY" 2>/dev/null || true
        defaults write "$H/Library/Preferences/com.apple.HIToolbox" AppleSelectedInputSources -array \
            "{ 'Input Mode' = '$KEYBOARD'; InputSourceKind = 'Input Mode'; }" 2>/dev/null || true
        defaults write "$H/Library/Preferences/com.apple.HIToolbox" AppleCurrentKeyboardLayoutInputSourceID \
            -string "com.apple.keylayout.ABC" 2>/dev/null || true
        ;;
    *)
        KB_ENTRY="{ InputSourceKind = 'Keyboard Layout'; 'KeyboardLayout ID' = 0; 'KeyboardLayout Name' = '$KEYBOARD'; }"
        if [ "$KEYBOARD" = "com.apple.keylayout.ABC" ]; then
            defaults write "$H/Library/Preferences/com.apple.HIToolbox" AppleEnabledInputSources -array \
                "$KB_ENTRY" 2>/dev/null || true
        else
            defaults write "$H/Library/Preferences/com.apple.HIToolbox" AppleEnabledInputSources -array \
                "$KB_ENTRY" "$ABC_ENTRY" 2>/dev/null || true
        fi
        defaults write "$H/Library/Preferences/com.apple.HIToolbox" AppleSelectedInputSources -array \
            "$KB_ENTRY" 2>/dev/null || true
        defaults write "$H/Library/Preferences/com.apple.HIToolbox" AppleCurrentKeyboardLayoutInputSourceID \
            -string "$KEYBOARD" 2>/dev/null || true
        ;;
esac
mkdir -p "$D/private/etc"
ln -sfn "/usr/share/zoneinfo/$TIMEZONE" "$D/private/etc/localtime"
defaults write "$H/Library/Preferences/com.apple.datetime" TimeZoneName -string "$TIMEZONE" 2>/dev/null || true
defaults write "$D/Library/Preferences/com.apple.datetime" TimeZoneName -string "$TIMEZONE" 2>/dev/null || true
log "locale applied: $LOCALE keyboard=$KEYBOARD timezone=$TIMEZONE"

# Keep-awake LaunchAgent (caffeinate) so sleep/display-off never blocks a
# Linux-shortcut app launch; session-policy script rides along for disable.
cat > "$H/Library/LaunchAgents/com.lsm.keepawake.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>Label</key><string>com.lsm.keepawake</string>
  <key>ProgramArguments</key><array><string>/usr/bin/caffeinate</string><string>-dimsu</string></array>
  <key>RunAtLoad</key><true/><key>KeepAlive</key><true/>
</dict></plist>
EOF
mkdir -p "$H/.local/share/lsm/guest-agent"
for f in lsm-session-policy.sh lsm-tcc-grant.sh lsm_guest_agent.m com.lsm.guestagent.plist install-in-guest-linux.sh lsm-guest-agent lsm-guest-agent-legacy Info.plist lsm.png lsm-arm64-fixer.sh lsm-arm64-launcher lsm-arm64-preparer.py lsm-arm64-watcher.py lsm_arm64_common.py install-arm64-preparer.sh hao-embed-toolchain.tar.gz; do
    [ -f "$P/$f" ] && cp "$P/$f" "$H/.local/share/lsm/guest-agent/$f"
done
[ -f "$P/lsm-session-policy.sh" ] && cp "$P/lsm-session-policy.sh" "$H/.local/share/lsm/lsm-session-policy.sh"
[ -f "$P/lsm-tcc-grant.sh" ] && cp "$P/lsm-tcc-grant.sh" "$H/.local/share/lsm/lsm-tcc-grant.sh"
# Prebuilt guest agent (no CLT needed): install it offline when the payload
# carries one, in the same .app bundle layout the ISO/SSH installer uses
# (/usr/local/lib/lsm/lsm-guest-agent.app, identifier com.lsm.guestagent),
# and register its LaunchAgent for the new account. A bare binary at
# /usr/local/bin would have a different TCC identity (cdhash only) than the
# bundle, so that path is a symlink into the bundle, never a copy.
# Signing is finalized at first login by install-in-guest-linux.sh (the
# identity marker it writes is what the host checks before granting TCC).
AGENT_BIN="$P/lsm-guest-agent"
VER_MAJOR=$(printf '%s' "$VER" | cut -d. -f1)
case "$VER_MAJOR" in ''|*[!0-9]*) VER_MAJOR=14 ;; esac
if [ "$VER_MAJOR" -lt 14 ] && [ -f "$P/lsm-guest-agent-legacy" ]; then
    AGENT_BIN="$P/lsm-guest-agent-legacy"
fi
if [ -f "$AGENT_BIN" ]; then
    BUNDLE="$D/usr/local/lib/lsm/lsm-guest-agent.app"
    mkdir -p "$BUNDLE/Contents/MacOS" "$BUNDLE/Contents/Resources" "$D/usr/local/bin"
    cp "$AGENT_BIN" "$BUNDLE/Contents/MacOS/lsm-guest-agent"
    chmod 755 "$BUNDLE/Contents/MacOS/lsm-guest-agent"
    if [ -f "$P/Info.plist" ]; then
        cp "$P/Info.plist" "$BUNDLE/Contents/Info.plist"
    else
        cat > "$BUNDLE/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleExecutable</key><string>lsm-guest-agent</string>
<key>CFBundleIdentifier</key><string>com.lsm.guestagent</string>
<key>CFBundleName</key><string>lsm-guest-agent</string>
<key>CFBundleDisplayName</key><string>lsm-guest-agent</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>LSUIElement</key><true/>
<key>NSScreenCaptureUsageDescription</key><string>Linux Subsystem for macOS captures Mac app windows so they can appear as Linux windows.</string>
</dict></plist>
PLIST
    fi
    [ -f "$P/lsm.png" ] && cp "$P/lsm.png" "$BUNDLE/Contents/Resources/lsm.png"
    ln -sfn /usr/local/lib/lsm/lsm-guest-agent.app/Contents/MacOS/lsm-guest-agent \
        "$D/usr/local/bin/lsm-guest-agent"
    # BTM advisory: rewriting an identical LaunchAgent plist invalidates
    # the background-item registration and macOS re-posts the
    # background-activity notification. Only write on real change.
    if [ -f "$P/com.lsm.guestagent.plist" ] && \
       ! cmp -s "$P/com.lsm.guestagent.plist" "$H/Library/LaunchAgents/com.lsm.guestagent.plist" 2>/dev/null; then
        cp "$P/com.lsm.guestagent.plist" "$H/Library/LaunchAgents/com.lsm.guestagent.plist"
    fi
    log "prebuilt guest agent installed as .app bundle (CLT not required)"
    # Screen Recording is NOT granted here. Measured 2026-12-06: the system
    # TCC.db does not exist yet at this offline stage (macOS creates it
    # after first login), and a row written without the csreq compiled from
    # the final signed bundle does not match the agent. The host grants it
    # after first boot instead: identity finalized by the installer, one
    # temporary csr-active-config=0x02 boot, lsm-tcc-grant.sh writes the
    # row with the correct csreq, csr restored. See lsm-tcc-grant.sh.
    log "screen recording grant deferred to host TCC auto-grant after first boot"
fi
# arm64-only app support (GoldenGate): LaunchServices refuses
# arm64-only bundles on this x86_64 guest even though HaoExec runs
# them. The user watcher (com.lsm.arm64-fixer) requests in-place
# hao-embed from the privileged preparer daemon
# (com.lsm.arm64-preparer), preserving entitlements/identity; the
# old rename方式 is retired. Both are no-ops without /usr/libexec/hao,
# so this is safe on Tahoe. Without the hao-embed toolchain tarball
# the daemon is not installed and entitlement apps are held, never
# silently rename-fallback'ed.
if [ -f "$P/lsm-arm64-fixer.sh" ]; then
    for f in lsm-arm64-fixer.sh lsm-arm64-launcher lsm-arm64-preparer.py \
             lsm-arm64-watcher.py lsm_arm64_common.py install-arm64-preparer.sh; do
        [ -f "$P/$f" ] && cp "$P/$f" "$H/.local/share/lsm/guest-agent/$f"
    done
    chmod 755 "$H/.local/share/lsm/guest-agent/lsm-arm64-fixer.sh" \
              "$H/.local/share/lsm/guest-agent/lsm-arm64-launcher" \
              "$H/.local/share/lsm/guest-agent/lsm-arm64-preparer.py" \
              "$H/.local/share/lsm/guest-agent/lsm-arm64-watcher.py" 2>/dev/null || true
    # Privileged preparer + toolchain, root-owned on the Data volume.
    mkdir -p "$D/usr/local/lib/lsm" "$D/Library/Application Support/LSM/requests" \
             "$D/Library/Application Support/LSM/results" \
             "$D/Library/Application Support/LSM/arm64-originals" \
             "$D/Library/LaunchDaemons"
    for f in lsm-arm64-preparer.py lsm-arm64-watcher.py lsm_arm64_common.py \
             lsm-arm64-launcher; do
        if [ -f "$P/$f" ]; then
            cp "$P/$f" "$D/usr/local/lib/lsm/$f"
            chown 0:0 "$D/usr/local/lib/lsm/$f"
            chmod 644 "$D/usr/local/lib/lsm/$f"
        fi
    done
    # Recovery uses a restrictive umask. The user LaunchAgent must be able
    # to traverse this root-owned directory and read its Python modules.
    chown 0:0 "$D/usr/local/lib/lsm"
    chmod 755 "$D/usr/local/lib/lsm"
    [ ! -f "$D/usr/local/lib/lsm/lsm-arm64-launcher" ] || chmod 755 "$D/usr/local/lib/lsm/lsm-arm64-launcher"
    # The watcher must traverse the state directory to submit requests.
    # Keep the directory root-owned and non-writable by ordinary users.
    chown 0:0 "$D/Library/Application Support/LSM" "$D/Library/Application Support/LSM/requests" \
              "$D/Library/Application Support/LSM/results" "$D/Library/Application Support/LSM/arm64-originals"
    chmod 755 "$D/Library/Application Support/LSM" "$D/Library/Application Support/LSM/results"
    if [ -f "$P/hao-embed-toolchain.tar.gz" ] && \
       [ ! -L "$D/usr/local/lib/lsm/hao-embed" ]; then
        # Replace whole: never merge a new toolchain into a stale one.
        rm -rf "$D/usr/local/lib/lsm/hao-embed.new"
        mkdir -p "$D/usr/local/lib/lsm/hao-embed.new"
        if tar --no-same-owner -xzf "$P/hao-embed-toolchain.tar.gz" \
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
            chmod -R a+rX "$D/usr/local/lib/lsm/hao-embed" 2>/dev/null || true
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
    chmod 644 "$H/Library/LaunchAgents/com.lsm.arm64-fixer.plist"
    log "arm64 watcher installed"
fi
# Power policy daemon: PowerManagement defaults alone left powernap=1 on
# the measured guest; only pmset -a powernap 0 persisted. This daemon
# re-applies the full policy at every boot, before any app launch.
mkdir -p "$D/Library/LaunchDaemons"
cat > "$D/Library/LaunchDaemons/com.lsm.powerpolicy.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>Label</key><string>com.lsm.powerpolicy</string>
  <key>ProgramArguments</key><array>
    <string>/usr/bin/pmset</string><string>-a</string>
    <string>sleep</string><string>0</string>
    <string>displaysleep</string><string>0</string>
    <string>disksleep</string><string>0</string>
    <string>powernap</string><string>0</string>
    <string>standby</string><string>0</string>
    <string>autopoweroff</string><string>0</string>
  </array>
  <key>RunAtLoad</key><true/>
</dict></plist>
EOF
chown 0:0 "$D/Library/LaunchDaemons/com.lsm.powerpolicy.plist" 2>/dev/null || true
chmod 644 "$D/Library/LaunchDaemons/com.lsm.powerpolicy.plist"
log "power policy daemon installed (pmset powernap 0 at boot)"
# First-login guest-agent build fallback: source is in the payload; building
# needs clang/CLT in the guest. Failure leaves SSH/app-sync working and
# retries at the next login instead of blocking the desktop.
cat > "$H/.local/share/lsm/guest-agent/first-login-agent.sh" <<'EOF'
#!/bin/sh
# Finalize the agent identity once: the offline bundle is unsigned, so run
# the same installer the ISO/SSH routes use (signs the bundle, registers
# the LaunchAgent, applies pmset powernap 0, attempts the TCC grant).
# The identity marker makes this a no-op on later logins; the host TCC
# auto-grant keys off that marker, so it must exist before granting.
DIR="$HOME/.local/share/lsm/guest-agent"
[ -f "$DIR/identity.txt" ] && exit 0
if [ -f "$DIR/install-in-guest-linux.sh" ] && \
   { [ -f "$DIR/lsm-guest-agent" ] || [ -f "$DIR/lsm-guest-agent-legacy" ] || [ -x /Library/Developer/CommandLineTools/usr/bin/clang ]; }; then
    sh "$DIR/install-in-guest-linux.sh" >>"$DIR/first-login-agent.log" 2>&1 || true
fi
EOF
chmod 755 "$H/.local/share/lsm/guest-agent/first-login-agent.sh"
cat > "$H/Library/LaunchAgents/com.lsm.firstlogin-agent.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>Label</key><string>com.lsm.firstlogin-agent</string>
  <key>ProgramArguments</key><array><string>/bin/sh</string><string>/Users/$U/.local/share/lsm/guest-agent/first-login-agent.sh</string></array>
  <key>RunAtLoad</key><true/>
</dict></plist>
EOF

# 6. Keyboard Setup Assistant: QEMU's USB keyboard (vendor 0x627, product 1) is unknown to
#    macOS, which opens a "cannot identify your keyboard" window on first login. Declare it ANSI.
defaults write "$D/Library/Preferences/com.apple.keyboardtype" keyboardtype -dict-add "1-1575-0" -int 40

# 7. First-login watchdog. On first login loginwindow waits for User Account Updater, whose
#    Settings plug-in (IndexSettings) can block for good on the trimmed runtime profile; the
#    desktop (Finder/Dock) never starts. The watchdog ends a stuck IndexSettings so login
#    continues, then removes itself once the runtime user's Finder is running.
mkdir -p "$D/Library/LSM" "$D/Library/LaunchDaemons"
cat > "$D/Library/LSM/first-login-watchdog.sh" <<EOF
#!/bin/sh
i=0
while [ \$i -lt 240 ]; do
    if pgrep -x Finder >/dev/null 2>&1 && [ "\$(stat -f %Su /dev/console)" = "$U" ]; then break; fi
    for pid in \$(pgrep -f SettingsUAUPlugin.bundle/Contents/Resources/IndexSettings); do
        et=\$(ps -o etime= -p "\$pid" | tr -d ' ')
        case "\$et" in *:*:*|[2-9]:*|1[0-9]:*) kill "\$pid" ;; esac
    done
    i=\$((i + 1)); sleep 5
done
launchctl bootout system/com.lsm.firstlogin 2>/dev/null
rm -f /Library/LaunchDaemons/com.lsm.firstlogin.plist
EOF
chmod 755 "$D/Library/LSM/first-login-watchdog.sh"
cat > "$D/Library/LaunchDaemons/com.lsm.firstlogin.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>Label</key><string>com.lsm.firstlogin</string>
  <key>ProgramArguments</key><array><string>/Library/LSM/first-login-watchdog.sh</string></array>
  <key>RunAtLoad</key><true/>
</dict></plist>
EOF
chown 0:0 "$D/Library/LaunchDaemons/com.lsm.firstlogin.plist"
chmod 644 "$D/Library/LaunchDaemons/com.lsm.firstlogin.plist"
log "first-login fixes installed"

chown -R $UID_:20 "$H"
# `defaults write` from Recovery creates these root-only (0600). macOS ships them 0644, and
# loginwindow's auto-login doesn't happen when it can't read com.apple.loginwindow.plist.
chmod 644 "$D/Library/Preferences/"*.plist 2>/dev/null || true
echo LSM-SETUP-OK > "$D/private/var/db/.lsm-setup-done"
# The host shuts Recovery down next: everything above must be on the disk first.
sync; sync
log "done"
