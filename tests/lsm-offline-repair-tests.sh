#!/bin/sh
# Mocked-Recovery tests for lsm-offline-repair.sh. Synthetic Data volume,
# real sqlite3 TCC.db fixture, PATH mocks for diskutil/dscl/defaults/chown.
set -eu
SCRIPT=${1:?usage: lsm-offline-repair-tests.sh /path/to/lsm-offline-repair.sh}
command -v sqlite3 >/dev/null 2>&1 || { echo "sqlite3 missing; skipping"; exit 0; }
TMP=$(mktemp -d "${TMPDIR:-/tmp}/lsm-repair-test.XXXXXX")
trap 'rm -rf "$TMP"' EXIT INT TERM
BIN="$TMP/bin"; DATA="$TMP/Data"; PAYLOAD="$TMP/payload"
mkdir -p "$BIN" "$DATA/private/var/db/dslocal/nodes/Default" \
  "$DATA/private/var/db/com.apple.xpc.launchd" \
  "$DATA/Library/Preferences" "$DATA/Library/Application Support/com.apple.TCC" \
  "$DATA/Users/hirata/Library/LaunchAgents" "$PAYLOAD"
export MOCK_LOG="$TMP/calls.log"; : >"$MOCK_LOG"
for cmd in diskutil dscl chown; do
  printf '#!/bin/sh\necho "%s $*" >>"$MOCK_LOG"\nexit 0\n' "$cmd" >"$BIN/$cmd"
  chmod +x "$BIN/$cmd"
done
cat >"$BIN/defaults" <<'EOF'
#!/bin/sh
echo "defaults $*" >>"$MOCK_LOG"
case "$*" in
  *"read"*"autoLoginUser"*) echo hirata ;;
  write) mkdir -p "$(dirname "$2")"; touch "$2" ;;
esac
exit 0
EOF
chmod +x "$BIN/defaults"
# No codesign/csreq in Recovery (the usual case): hide them if present by
# pointing PATH at mocks first is not enough, so the script must still pass
# via the csreq-copy path when signing is unavailable or fails.
printf 'ssh-ed25519 AAAATEST lsm\n' >"$PAYLOAD/authorized_keys"
printf 'fake-agent\n' >"$PAYLOAD/lsm-guest-agent"
printf '<plist/>\n' >"$PAYLOAD/Info.plist"
printf '#!/bin/sh\n' >"$PAYLOAD/install-in-guest-linux.sh"
printf '#!/bin/sh\n' >"$PAYLOAD/lsm-tcc-grant.sh"
printf '#!/bin/sh\n' >"$PAYLOAD/lsm-session-policy.sh"
printf '<plist/>\n' >"$DATA/Users/hirata/Library/LaunchAgents/com.lsm.guestagent.plist"

TCC="$DATA/Library/Application Support/com.apple.TCC/TCC.db"
sqlite3 "$TCC" "CREATE TABLE access (service TEXT, client TEXT, client_type INTEGER,
  auth_value INTEGER, auth_reason INTEGER, auth_version INTEGER, csreq BLOB,
  policy_id INTEGER, indirect_object_identifier_type INTEGER,
  indirect_object_identifier TEXT DEFAULT 'UNUSED', indirect_object_code_identity BLOB,
  flags INTEGER, last_modified INTEGER,
  PRIMARY KEY (service, client, client_type, indirect_object_identifier));
  INSERT INTO access (service,client,client_type,auth_value,auth_reason,auth_version,csreq,flags,last_modified)
  VALUES ('kTCCServiceScreenCapture','com.lsm.guestagent',0,2,4,1,X'01020304',0,1);"

run_repair() {
  PATH="$BIN:$PATH" LSM_OFFLINE_DATA_VOLUME="$DATA" sh "$SCRIPT" "$PAYLOAD"
}
run_repair
run_repair

fail() { echo "FAIL: $1" >&2; exit 1; }
[ "$(sqlite3 "$TCC" "SELECT auth_value FROM access WHERE service='kTCCServiceAccessibility' AND client='com.lsm.guestagent';")" = 2 ] \
  || fail "accessibility row not granted"
[ "$(sqlite3 "$TCC" "SELECT auth_value FROM access WHERE service='kTCCServicePostEvent' AND client='com.lsm.guestagent';")" = 2 ] \
  || fail "post_event row not granted"
[ "$(sqlite3 "$TCC" "SELECT hex(csreq) FROM access WHERE service='kTCCServiceAccessibility' AND client='com.lsm.guestagent';")" = "01020304" ] \
  || fail "csreq not copied from ScreenCapture row"
[ "$(grep -c AAAATEST "$DATA/Users/hirata/.ssh/authorized_keys")" = 1 ] \
  || fail "authorized key duplicated"
grep -q 'com.openssh.sshd -bool false' "$MOCK_LOG" || fail "sshd override missing"
# BTM Managed Preferences must keep MDM payload types (<false/>, not
# integer 0) and auto-approve the agent label.
grep -q 'com.apple.notificationsettings NotificationSettings' "$MOCK_LOG" \
  || fail "notificationsettings managed preference missing"
grep -q '<key>NotificationsEnabled</key><false/>' "$MOCK_LOG" \
  || fail "NotificationsEnabled is not a bool false"
grep -q 'NotificationsEnabled = 0' "$MOCK_LOG" \
  && fail "NotificationsEnabled written as integer 0"
grep -q '<string>com.lsm.guestagent</string>' "$MOCK_LOG" \
  || fail "servicemanagement rule for agent missing"
# Direct Managed Preferences are removed on boot without a backing
# profile, so a real configuration profile must be staged in
# ConfigurationProfiles/Setup for next-boot install.
PROFILE="$DATA/private/var/db/ConfigurationProfiles/Setup/com.lsm.btm-suppression.mobileconfig"
[ -f "$PROFILE" ] || fail "BTM suppression profile not staged"
grep -q '<string>com.lsm.btm-suppression</string>' "$PROFILE" \
  || fail "profile identifier missing"
grep -q '<string>com.apple.notificationsettings</string>' "$PROFILE" \
  || fail "profile notifications payload missing"
grep -q '<string>com.apple.servicemanagement</string>' "$PROFILE" \
  || fail "profile servicemanagement payload missing"
grep -q '<key>RuleValue</string>' "$PROFILE" \
  && fail "profile has mismatched RuleValue tag"
grep -q '^user=hirata$' "$PAYLOAD/lsm-repair-result.txt" || fail "result user missing"
grep -q '^tcc=granted$' "$PAYLOAD/lsm-repair-result.txt" || fail "result tcc not granted"
[ -f "$DATA/Users/hirata/.local/share/lsm/guest-agent/lsm-guest-agent" ] \
  || fail "agent payload not staged"
ls "$DATA/Library/LSM"/repair-backup-*/TCC.db >/dev/null 2>&1 \
  || fail "TCC.db backup missing"
# No sudoers entry must be created for an existing user.
[ ! -e "$DATA/private/etc/sudoers.d/hirata" ] || fail "sudoers entry created"
echo "lsm-offline-repair-tests: all checks passed"
