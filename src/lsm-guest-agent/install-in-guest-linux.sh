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
<key>CFBundleShortVersionString</key><string>0.3.10</string>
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
# BTM first-registration advisory: write Managed Preferences that
# disable btmnotificationagent banners and auto-approve the agent
# label/bundle, before the LaunchAgent is first registered. This is
# what an MDM notificationsettings/servicemanagement payload would
# set; backgroundtaskmanagement (mcx) and usernotificationsd read
# the managed-preference domains directly. Best effort: a failure
# here must not block the agent install.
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
# Direct Managed Preferences files are removed by the profile daemon
# on boot when no configuration profile backs them (Tahoe 2026-12-07).
# Stage a real configuration profile in ConfigurationProfiles/Setup;
# macOS installs it on the next boot. Best effort.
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
# User-level notification prefs: usernoted honours com.apple.ncprefs
# per-bundle flags. flags must be an INTEGER 0 (a string "0" written by
# defaults is ignored and the BTM banner still shows; measured on
# Tahoe 2026-12-07). Rewrite the two BTM entries with PlistBuddy so
# the type is exact, preserving every other app entry.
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
