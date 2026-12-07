#!/bin/sh
# Install the LSM guest agent inside macOS for the Linux host.
# Run after Setup Assistant, as the account that will use macOS apps.
# sudo prompts in this terminal; no password is stored by LSM.
#
# One identity everywhere: fresh install, agent ISO and SSH install all end
# with the same .app bundle (/usr/local/lib/lsm/lsm-guest-agent.app),
# CFBundleIdentifier com.lsm.guestagent and the same signing policy, so the
# Screen Recording TCC row keyed on that identity stays valid. The bare
# /usr/local/bin/lsm-guest-agent binary an older offline setup installed is
# replaced by a symlink into the bundle.
set -eu
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
BUNDLE=${LSM_AGENT_BUNDLE:-/usr/local/lib/lsm/lsm-guest-agent.app}
BIN_LINK=${LSM_AGENT_BIN_LINK:-/usr/local/bin/lsm-guest-agent}
IDENTIFIER=com.lsm.guestagent
SUDO=${LSM_AGENT_SUDO-sudo}
CODESIGN=${LSM_AGENT_CODESIGN:-codesign}
PMSET=${LSM_AGENT_PMSET:-pmset}
LAUNCHCTL=${LSM_AGENT_LAUNCHCTL:-launchctl}
POWER_DAEMON=${LSM_AGENT_POWER_DAEMON:-/Library/LaunchDaemons/com.lsm.powerpolicy.plist}
STATE_DIR="$HOME/.local/share/lsm/guest-agent"
run_root() { if [ -n "$SUDO" ]; then "$SUDO" "$@"; else "$@"; fi; }
STAGE=$(mktemp -d /tmp/lsm-guest-agent.XXXXXX)
trap 'rm -rf "$STAGE"' EXIT

mkdir -p "$STAGE/lsm-guest-agent.app/Contents/MacOS" \
         "$STAGE/lsm-guest-agent.app/Contents/Resources"
if [ -f "$SCRIPT_DIR/lsm-guest-agent" ]; then
  echo "==> Using prebuilt lsm-guest-agent (Command Line Tools not required)..."
  cp "$SCRIPT_DIR/lsm-guest-agent" \
    "$STAGE/lsm-guest-agent.app/Contents/MacOS/lsm-guest-agent"
else
  echo "==> Building lsm-guest-agent..."
  clang -O2 -Wall -fobjc-arc "$SCRIPT_DIR/lsm_guest_agent.m" \
    -o "$STAGE/lsm-guest-agent.app/Contents/MacOS/lsm-guest-agent" \
    -framework Foundation -framework AppKit -framework ApplicationServices -framework CoreGraphics -framework ScreenCaptureKit -framework CoreMedia -framework CoreVideo -framework QuartzCore -lz
fi
chmod 755 "$STAGE/lsm-guest-agent.app/Contents/MacOS/lsm-guest-agent"

if [ -f "$SCRIPT_DIR/Info.plist" ]; then
  cp "$SCRIPT_DIR/Info.plist" "$STAGE/lsm-guest-agent.app/Contents/Info.plist"
else
  cat > "$STAGE/lsm-guest-agent.app/Contents/Info.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleExecutable</key><string>lsm-guest-agent</string>
<key>CFBundleIdentifier</key><string>com.lsm.guestagent</string>
<key>CFBundleName</key><string>lsm-guest-agent</string>
<key>CFBundleDisplayName</key><string>lsm-guest-agent</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleShortVersionString</key><string>0.3.11</string>
<key>CFBundleVersion</key><string>1</string>
<key>LSUIElement</key><true/>
<key>NSScreenCaptureUsageDescription</key><string>Linux Subsystem for macOS captures Mac app windows so they can appear as Linux windows.</string>
</dict></plist>
EOF
fi
if [ -f "$SCRIPT_DIR/lsm.png" ]; then
  cp "$SCRIPT_DIR/lsm.png" \
    "$STAGE/lsm-guest-agent.app/Contents/Resources/lsm.png"
fi
# Payload files can arrive mode 600 (offline provisioning payload). The
# bundle must stay world-readable after the root-owned copy, or the
# user-run TCC grant script cannot verify the signature
# (bundle-signature-invalid) and Screen Recording is never granted.
chmod 644 "$STAGE/lsm-guest-agent.app/Contents/Info.plist"
[ -f "$STAGE/lsm-guest-agent.app/Contents/Resources/lsm.png" ] && \
  chmod 644 "$STAGE/lsm-guest-agent.app/Contents/Resources/lsm.png"

# Signing policy: ad-hoc, but with an identifier-only designated
# requirement when codesign accepts it. The default ad-hoc requirement is
# "identifier ... and cdhash ...", so every agent rebuild changed the
# identity TCC had granted and rootless windows went black again. An
# identifier-only requirement keeps the grant across updates. If codesign
# refuses it, fall back to the default requirement; the host then re-grants
# automatically after an update (temporary csr-active-config=0x02 boot).
SIGNING=adhoc-cdhash
# NB: codesign -r takes a file path; the inline form needs -r=...
if "$CODESIGN" --force --deep --sign - --identifier "$IDENTIFIER" \
     "-r=designated => identifier \"$IDENTIFIER\"" \
     "$STAGE/lsm-guest-agent.app" >/dev/null 2>&1; then
  REQ=$("$CODESIGN" -d -r- "$STAGE/lsm-guest-agent.app" 2>/dev/null \
        | sed -n 's/^#* *designated => //p' | head -1)
  case "$REQ" in
    *"identifier \"$IDENTIFIER\""*)
      case "$REQ" in *cdhash*) ;; *) SIGNING=stable-identifier ;; esac ;;
  esac
fi
if [ "$SIGNING" != stable-identifier ]; then
  "$CODESIGN" --force --deep --sign - --identifier "$IDENTIFIER" \
    "$STAGE/lsm-guest-agent.app"
  REQ=$("$CODESIGN" -d -r- "$STAGE/lsm-guest-agent.app" 2>/dev/null \
        | sed -n 's/^#* *designated => //p' | head -1)
fi
"$CODESIGN" --verify --deep --strict "$STAGE/lsm-guest-agent.app"
echo "==> Agent identity: $IDENTIFIER signing=$SIGNING requirement=$REQ"

echo "==> Installing $BUNDLE (sudo prompt follows)..."
run_root mkdir -p "$(dirname "$BUNDLE")" "$(dirname "$BIN_LINK")"
run_root rm -rf "$BUNDLE"
run_root cp -R "$STAGE/lsm-guest-agent.app" "$BUNDLE"
run_root chmod -R a+rX "$BUNDLE"
run_root chmod 755 "$BUNDLE/Contents/MacOS/lsm-guest-agent"
# Replace any bare binary from an older install with a symlink into the
# bundle, so every launch path resolves to the same TCC identity.
run_root ln -sfn "$BUNDLE/Contents/MacOS/lsm-guest-agent" "$BIN_LINK"

echo "==> Registering LaunchAgent com.lsm.guestagent..."
# BTM first-registration advisory, several layers, all written
# before the LaunchAgent is first registered and all best effort
# (a failure here must not block the agent install). Measured on
# Tahoe (2026-12-07): direct Managed Preferences files are removed
# at boot, a profile staged in ConfigurationProfiles/Setup was not
# installed (profiles list: none), and ncprefs flags integer 0
# still showed the banner. Each layer is kept; local MCX below is
# the layer that is directory data rather than a removable file.
# Layer 1, direct Managed Preferences: what an MDM
# notificationsettings/servicemanagement payload would set.
for mpdir in "/Library/Managed Preferences" \
             "/Library/Managed Preferences/$(id -un)"; do
  run_root mkdir -p "$mpdir" 2>/dev/null || true
  # MDM payload types are exact: <false/>, not integer 0 (integer flags
  # are ignored and the BTM advisory still posts; Tahoe 2026-12-07).
  run_root defaults write "$mpdir/com.apple.notificationsettings" \
    NotificationSettings -array \
    '<dict><key>BundleIdentifier</key><string>com.apple.btmnotificationagent</string><key>NotificationsEnabled</key><false/><key>CriticalAlertEnabled</key><false/><key>ShowInLockScreen</key><false/><key>ShowInNotificationCenter</key><false/><key>AlertType</key><integer>0</integer><key>BadgesEnabled</key><false/><key>SoundsEnabled</key><false/></dict>' \
    '<dict><key>BundleIdentifier</key><string>com.apple.BTMNotificationAgent</string><key>NotificationsEnabled</key><false/><key>CriticalAlertEnabled</key><false/><key>ShowInLockScreen</key><false/><key>ShowInNotificationCenter</key><false/><key>AlertType</key><integer>0</integer><key>BadgesEnabled</key><false/><key>SoundsEnabled</key><false/></dict>' \
    2>/dev/null || true
  run_root defaults write "$mpdir/com.apple.servicemanagement" Rules -array \
    '<dict><key>RuleType</key><string>Label</string><key>RuleValue</key><string>com.lsm.guestagent</string></dict>' \
    '<dict><key>RuleType</key><string>Label</string><key>RuleValue</key><string>com.lsm.keepawake</string></dict>' \
    '<dict><key>RuleType</key><string>Label</string><key>RuleValue</key><string>com.lsm.powerpolicy</string></dict>' \
    '<dict><key>RuleType</key><string>BundleIdentifier</string><key>RuleValue</key><string>com.lsm.guestagent</string></dict>' \
    2>/dev/null || true
done
# Layer 2, configuration profile staged in
# ConfigurationProfiles/Setup. Measured on Tahoe (2026-12-07):
# macOS did not install it (profiles list: none, banner remained);
# kept as a layer in case another macOS version honours it.
CPSETUP="/private/var/db/ConfigurationProfiles/Setup"
run_root mkdir -p "$CPSETUP" 2>/dev/null || true
PROFILE_TMP=$(mktemp /tmp/lsm-btm-profile.XXXXXX)
cat >"$PROFILE_TMP" <<'LSM_PROFILE'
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
run_root cp "$PROFILE_TMP" "$CPSETUP/com.lsm.btm-suppression.mobileconfig" 2>/dev/null || true
run_root chmod 644 "$CPSETUP/com.lsm.btm-suppression.mobileconfig" 2>/dev/null || true
run_root rm -f "/private/var/db/ConfigurationProfiles/.profileSetupDone" \
  "$CPSETUP/.profileSetupDone" 2>/dev/null || true
rm -f "$PROFILE_TMP"
# Layer 3, local MCX: write the same two domains into the local
# directory's computer record with dscl -mcxset, the pre-MDM way of
# delivering managed preferences. This is directory data, not a file
# under Managed Preferences, so the profile daemon has nothing to
# clean up at boot. Best effort, never fatal -- but every stage's
# dscl output is logged and the outcome recorded (Tahoe 2026-12-08:
# -mcxset left no MCXSettings behind and mcxquery showed no data,
# with no failure reason in the log/result to diagnose from).
# Fallback order per domain: -mcxset on each computer-record path
# (/Computers/localhost /Local/Target/Computers/localhost); if a domain still failed, generate an -mcximport
# plist (domain -> Forced -> mcx_preference_settings) and import it
# into each record path in turn. The direct dslocal plist edit
# (Layer 3b below) is the main route; dscl is a secondary layer.
mcx_notifications=failed; mcx_servicemanagement=failed
mcx_dscl() { run_root dscl . "$@"; }
mcx_log() { echo "    BTM local MCX: $*"; }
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
  for _mcx_record in /Computers/localhost /Local/Target/Computers/localhost; do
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
      for _mcx_record in /Computers/localhost /Local/Target/Computers/localhost; do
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
MCX_DSLOCAL_NODE=${LSM_AGENT_DSLOCAL_NODE:-/private/var/db/dslocal/nodes/Default}
MCX_USER=$(id -un)
MCX_PLIST_BACKUP_DIR=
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
mcx_root() { run_root "$@"; }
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
echo "btm_mcx=notificationsettings=$mcx_notifications,servicemanagement=$mcx_servicemanagement,plist_computer=$mcx_plist_computer,plist_user=$mcx_plist_user"
# Layer 4, user-level notification prefs: com.apple.ncprefs
# per-bundle flags, as an INTEGER 0 (a string "0" written by
# defaults is ignored). Measured on Tahoe (2026-12-07): integer 0
# alone still showed the BTM banner; kept as one layer of several.
# Rewrite the two BTM entries with PlistBuddy so the type is exact,
# preserving every other app entry.
NCPREFS="$HOME/Library/Preferences/com.apple.ncprefs.plist"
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
killall usernoted NotificationCenter 2>/dev/null || true
mkdir -p "$HOME/Library/LaunchAgents"
# BTM advisory notification: rewriting the LaunchAgent plist (even with
# identical content) or bootout/bootstrap on every update invalidates the
# background-item registration and macOS re-posts the "lsm-guest-agent can
# run in the background" notification each time (measured on Tahoe:
# invalidateLaunchItem -> "plist or executable is modified" -> disposition
# back to not-notified -> advisory re-posted). Only write the plist when
# its content actually changes; for a plain binary update, kickstart the
# already-registered job instead of re-registering it.
cat > "$STAGE/com.lsm.guestagent.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>com.lsm.guestagent</string>
    <key>ProgramArguments</key>
    <array>
        <string>$BUNDLE/Contents/MacOS/lsm-guest-agent</string>
        <string>4445</string>
    </array>
    <key>RunAtLoad</key>
    <true/>
    <key>KeepAlive</key>
    <true/>
    <key>StandardOutPath</key>
    <string>/tmp/lsm-guest-agent.log</string>
    <key>StandardErrorPath</key>
    <string>/tmp/lsm-guest-agent.err</string>
</dict>
</plist>
EOF
AGENT_PLIST="$HOME/Library/LaunchAgents/com.lsm.guestagent.plist"
if [ -f "$AGENT_PLIST" ] && cmp -s "$STAGE/com.lsm.guestagent.plist" "$AGENT_PLIST"; then
  echo "    LaunchAgent plist unchanged; restarting without re-registering"
  "$LAUNCHCTL" kickstart -k "gui/$(id -u)/com.lsm.guestagent" >/dev/null 2>&1 || \
    "$LAUNCHCTL" bootstrap "gui/$(id -u)" "$AGENT_PLIST" 2>/dev/null || \
    "$LAUNCHCTL" load -w "$AGENT_PLIST"
else
  cp "$STAGE/com.lsm.guestagent.plist" "$AGENT_PLIST"
  "$LAUNCHCTL" bootout "gui/$(id -u)/com.lsm.guestagent" >/dev/null 2>&1 || true
  "$LAUNCHCTL" bootstrap "gui/$(id -u)" "$AGENT_PLIST" 2>/dev/null || \
    "$LAUNCHCTL" load -w "$AGENT_PLIST"
fi

mkdir -p "$HOME/.local/share/lsm" "$STATE_DIR"
for f in lsm-session-policy.sh lsm-tcc-grant.sh; do
  if [ -f "$SCRIPT_DIR/$f" ]; then
    cp "$SCRIPT_DIR/$f" "$HOME/.local/share/lsm/$f"
    chmod +x "$HOME/.local/share/lsm/$f"
  fi
done

# Power policy: PowerManagement defaults alone left powernap=1 on the
# measured guest; only `pmset -a powernap 0` persisted. Apply it now,
# verify it stuck, and install a LaunchDaemon so every boot re-applies it
# (fresh installs get the same daemon from the offline setup).
echo "==> Applying power policy (sleep/display/disk/powernap off)..."
cat > "$STAGE/com.lsm.powerpolicy.plist" <<EOF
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
run_root mkdir -p "$(dirname "$POWER_DAEMON")"
# Same BTM rule as the agent LaunchAgent: do not rewrite an identical
# plist, or macOS re-posts the background-activity advisory.
if ! cmp -s "$STAGE/com.lsm.powerpolicy.plist" "$POWER_DAEMON" 2>/dev/null; then
  run_root cp "$STAGE/com.lsm.powerpolicy.plist" "$POWER_DAEMON"
  run_root chown root:wheel "$POWER_DAEMON" 2>/dev/null || true
  run_root chmod 644 "$POWER_DAEMON"
fi
run_root "$LAUNCHCTL" bootstrap system "$POWER_DAEMON" >/dev/null 2>&1 || \
  run_root "$LAUNCHCTL" kickstart -k system/com.lsm.powerpolicy >/dev/null 2>&1 || true
POWERNAP=failed
attempt=0
while [ $attempt -lt 3 ]; do
  run_root "$PMSET" -a sleep 0 displaysleep 0 disksleep 0 powernap 0 \
    standby 0 autopoweroff 0 >/dev/null 2>&1 || true
  value=$("$PMSET" -g 2>/dev/null | awk '$1=="powernap" {print $2; exit}')
  if [ "$value" = 0 ]; then POWERNAP=0; break; fi
  attempt=$((attempt + 1)); sleep 1
done
echo "powernap=$POWERNAP"
[ "$POWERNAP" = 0 ] || \
  echo "WARNING: powernap did not turn off; run: sudo pmset -a powernap 0" >&2

# Record the identity this install finalized. A changed requirement means
# any previous TCC grant no longer matches, so a re-grant is required.
PREV_REQ=
[ -f "$STATE_DIR/identity.txt" ] && \
  PREV_REQ=$(sed -n 's/^requirement=//p' "$STATE_DIR/identity.txt" | head -1)
{
  printf 'identifier=%s\n' "$IDENTIFIER"
  printf 'bundle=%s\n' "$BUNDLE"
  printf 'signing=%s\n' "$SIGNING"
  printf 'requirement=%s\n' "$REQ"
} > "$STATE_DIR/identity.txt"
if [ -n "$PREV_REQ" ] && [ "$PREV_REQ" != "$REQ" ]; then
  echo "agent_identity_changed=true (Screen Recording will be re-granted)"
else
  echo "agent_identity_changed=false"
fi

# Screen Recording: try the automatic grant now. It succeeds when this
# boot has filesystem protections relaxed (host csr cycle) or the row is
# already writable; under full SIP it reports needs_user and the host
# either runs the csr cycle or the Manager shows the manual toggle.
GRANT=unknown
if [ -f "$HOME/.local/share/lsm/lsm-tcc-grant.sh" ]; then
  set +e
  grant_out=$(LSM_TCC_BUNDLE="$BUNDLE" LSM_TCC_IDENTIFIER="$IDENTIFIER" \
    sh "$HOME/.local/share/lsm/lsm-tcc-grant.sh" 2>&1)
  grant_rc=$?
  set -e
  printf '%s\n' "$grant_out"
  case "$grant_out" in
    *screen_recording_grant=granted*) GRANT=granted ;;
    *screen_recording_grant=needs_user*) GRANT=needs_user ;;
    *) GRANT=failed ;;
  esac
  [ $grant_rc -eq 0 ] || true
fi
echo "screen_recording_grant=$GRANT"

echo "==> Guest agent installed. It listens on TCP 4445 for the Linux host."
if [ "$GRANT" != granted ]; then
  echo "    Screen Recording is not granted yet. LSM grants it automatically"
  echo "    during fresh install / 'lsm guest-agent install' (one temporary"
  echo "    csr-active-config=0x02 boot, restored afterwards). Otherwise allow"
  echo "    lsm-guest-agent in System Settings > Privacy & Security >"
  echo "    Screen & System Audio Recording if rootless windows stay black."
fi
echo "    Auto-login/keep-awake: sh ~/.local/share/lsm/lsm-session-policy.sh enable"
