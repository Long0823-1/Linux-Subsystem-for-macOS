#!/bin/sh
# Mocked-Recovery tests for lsm-offline-setup.sh with user-chosen settings.
# No real guest/volume is touched: Data volume is a synthetic fixture and
# diskutil/dscl/defaults/chown are PATH mocks that only log.
set -eu
SCRIPT=${1:?usage: lsm-offline-setup-tests.sh /path/to/lsm-offline-setup.sh}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/lsm-offline-test.XXXXXX")
trap 'rm -rf "$TMP"' EXIT INT TERM
BIN="$TMP/bin"; DATA="$TMP/Data"; PAYLOAD="$TMP/payload"
mkdir -p "$BIN" "$DATA/private/var/db/dslocal/nodes/Default" \
  "$DATA/private/etc" "$DATA/Library/Preferences" "$DATA/Users" "$PAYLOAD"
export MOCK_LOG="$TMP/calls.log"; : >"$MOCK_LOG"
for cmd in diskutil dscl defaults chown; do
  cat >"$BIN/$cmd" <<'EOF'
#!/bin/sh
# Never log a password argument.
out=""
n=$#; i=0
for a in "$@"; do
  i=$((i+1))
  case "$*" in *"-passwd"*) if [ "$i" = "$n" ]; then out="$out <redacted>"; continue; fi ;; esac
  out="$out $a"
done
echo "$(basename "$0")$out" >>"$MOCK_LOG"
case "$(basename "$0")" in
  defaults) case "$1" in write) case "$2" in /*) mkdir -p "$(dirname "$2")"; touch "$2" ;; esac ;; esac ;;
  dscl) case "$*" in *"-read "*) exit 1 ;; esac ;;
  defaults) case "$*" in *" read "*) exit 1 ;; esac ;;
esac
exit 0
EOF
  chmod +x "$BIN/$cmd"
done
cat >"$PAYLOAD/settings" <<'EOF'
username=taro
display_name=Taro Yamada
language=en-GB
region=GB
keyboard=com.apple.keylayout.British
timezone=Europe/London
EOF
printf 'test-password\n' >"$PAYLOAD/password"
printf 'kcbytes' >"$PAYLOAD/kcpassword"
printf 'ssh-ed25519 AAAATEST lsm\n' >"$PAYLOAD/authorized_keys"
printf '#!/bin/sh\n' >"$PAYLOAD/lsm-session-policy.sh"
printf '// agent\n' >"$PAYLOAD/lsm_guest_agent.m"
printf '<plist/>\n' >"$PAYLOAD/com.lsm.guestagent.plist"
printf '#!/bin/sh\n' >"$PAYLOAD/install-in-guest-linux.sh"
printf '#!/bin/sh\n' >"$PAYLOAD/lsm-tcc-grant.sh"
printf 'fake-agent\n' >"$PAYLOAD/lsm-guest-agent"
printf '<plist/>\n' >"$PAYLOAD/Info.plist"

run_setup() {
  PATH="$BIN:$PATH" LSM_OFFLINE_DATA_VOLUME="$DATA" sh "$SCRIPT" "$PAYLOAD"
}
run_setup
# Idempotent re-run must not duplicate the authorized key.
run_setup

fail() { echo "FAIL: $1" >&2; exit 1; }
grep -q 'Users/taro' "$MOCK_LOG" || fail "chosen username not used"
grep -q 'RealName Taro Yamada' "$MOCK_LOG" || fail "chosen display name not used"
grep -q 'autoLoginUser taro' "$MOCK_LOG" || fail "auto-login user not set"
grep -q 'com.openssh.sshd -bool false' "$MOCK_LOG" || fail "sshd override missing"
grep -q '<key>NotificationsEnabled</key><false/>' "$MOCK_LOG" \
  || fail "NotificationsEnabled is not a bool false"
grep -q 'NotificationsEnabled = 0' "$MOCK_LOG" \
  && fail "NotificationsEnabled written as integer 0"
# Locale is language + chosen region; a region inside the tag is not duplicated.
grep -q 'AppleLocale -string en_GB' "$MOCK_LOG" || fail "chosen locale not applied"
grep -q 'com.apple.keylayout.ABC' "$MOCK_LOG" || fail "ABC fallback keyboard not enabled"
grep -q 'com.apple.keylayout.British' "$MOCK_LOG" || fail "chosen keyboard not applied"
grep -q 'TimeZoneName -string Europe/London' "$MOCK_LOG" || fail "chosen timezone not applied"
grep -q 'test-password' "$MOCK_LOG" && fail "password leaked into mock log"
[ "$(readlink "$DATA/private/etc/localtime")" = "/usr/share/zoneinfo/Europe/London" ] \
  || fail "localtime symlink wrong"
[ "$(grep -c 'AAAATEST' "$DATA/Users/taro/.ssh/authorized_keys")" = 1 ] \
  || fail "authorized key duplicated"
[ -f "$DATA/Users/taro/.local/share/lsm/lsm-session-policy.sh" ] \
  || fail "session policy not staged"
[ -f "$DATA/Users/taro/.local/share/lsm/guest-agent/lsm_guest_agent.m" ] \
  || fail "guest agent not staged"
ls "$DATA/Users/taro/Library/LaunchAgents/"*.plist >/dev/null 2>&1 \
  || fail "keep-awake/agent LaunchAgent missing"
# Agent is a .app bundle (same identity as ISO/SSH install), bin path is a
# symlink into it, never a bare binary copy.
[ -f "$DATA/usr/local/lib/lsm/lsm-guest-agent.app/Contents/MacOS/lsm-guest-agent" ] \
  || fail "agent bundle missing"
[ -L "$DATA/usr/local/bin/lsm-guest-agent" ] || fail "agent bin path not a symlink"
[ -f "$DATA/Users/taro/.local/share/lsm/lsm-tcc-grant.sh" ] \
  || fail "tcc grant script not staged"
grep -q 'powernap' "$DATA/Library/LaunchDaemons/com.lsm.powerpolicy.plist" \
  || fail "power policy daemon missing"
[ -f "$DATA/private/var/db/.lsm-setup-done" ] || [ -f "$DATA/.lsm-setup-done" ] \
  || ls "$DATA/private/var/db/" | grep -q lsm || fail "setup-done marker missing"

# Invalid username is rejected.
printf 'username=Root\n' >"$PAYLOAD/settings"
if run_setup 2>/dev/null; then fail "invalid username accepted"; fi
echo "lsm-offline-setup-tests: all checks passed"
