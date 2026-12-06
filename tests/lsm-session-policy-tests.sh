#!/bin/sh
# Mocked-macOS tests for lsm-session-policy.sh. No real guest is touched.
set -eu
SCRIPT=${1:?usage: lsm-session-policy-tests.sh /path/to/lsm-session-policy.sh}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/lsm-session-policy-test.XXXXXX")
trap 'rm -rf "$TMP"' EXIT INT TERM
BIN="$TMP/bin"; STATE="$TMP/mock"; HOME_DIR="$TMP/home"
mkdir -p "$BIN" "$STATE/defaults" "$HOME_DIR"
export MOCK_STATE="$STATE"
printf 'alice\n' >"$STATE/console_user"
printf 'off\n' >"$STATE/filevault"
printf 'on\n' >"$STATE/screenlock"
printf '1\n' >"$STATE/finder"
printf '0\n' >"$STATE/screensaver"
for kv in 'sleep 10' 'displaysleep 5' 'disksleep 10' 'powernap 1'; do
  set -- $kv; printf '%s\n' "$2" >"$STATE/pmset-$1"
done
: >"$STATE/calls.log"

cat >"$BIN/id" <<'EOF'
#!/bin/sh
case "$*" in
  "-un") echo alice ;;
  "-u alice") echo 501 ;;
  "-u bob") echo 502 ;;
  *) exit 1 ;;
esac
EOF
cat >"$BIN/stat" <<'EOF'
#!/bin/sh
cat "$MOCK_STATE/console_user"
EOF
cat >"$BIN/defaults" <<'EOF'
#!/bin/sh
echo "defaults $*" >>"$MOCK_STATE/calls.log"
prefix=
if [ "$1" = -currentHost ]; then prefix=currenthost_; shift; fi
cmd=$1; domain=$2; key=$3
file="$MOCK_STATE/defaults/${prefix}$(printf %s "$domain.$key" | tr '/.' '__')"
case "$cmd" in
  read) [ -f "$file" ] && cat "$file" || exit 1 ;;
  write)
    shift 3
    # Drop type flags such as -bool/-int; stored value is the last argument.
    for v in "$@"; do :; done
    if [ "$v" = true ]; then v=1; elif [ "$v" = false ]; then v=0; fi
    printf '%s\n' "$v" >"$file" ;;
  delete) rm -f "$file" ;;
  *) exit 1 ;;
esac
EOF
cat >"$BIN/fdesetup" <<'EOF'
#!/bin/sh
if [ "$(cat "$MOCK_STATE/filevault")" = on ]; then echo "FileVault is On."; else echo "FileVault is Off."; fi
EOF
cat >"$BIN/sysadminctl" <<'EOF'
#!/bin/sh
echo "sysadminctl $*" >>"$MOCK_STATE/calls.log"
case "$*" in
  "-screenLock status")
    if [ "$(cat "$MOCK_STATE/screenlock")" = off ]; then echo "screenLock is off"; else echo "screenLock delay is immediate"; fi ;;
  "-screenLock off -password -") printf 'off\n' >"$MOCK_STATE/screenlock" ;;
  *) exit 1 ;;
esac
EOF
cat >"$BIN/pmset" <<'EOF'
#!/bin/sh
echo "pmset $*" >>"$MOCK_STATE/calls.log"
if [ "$1" = -g ]; then
  for k in sleep displaysleep disksleep powernap; do echo " $k $(cat "$MOCK_STATE/pmset-$k")"; done
  exit 0
fi
shift # -a
while [ $# -ge 2 ]; do printf '%s\n' "$2" >"$MOCK_STATE/pmset-$1"; shift 2; done
EOF
cat >"$BIN/dscl" <<'EOF'
#!/bin/sh
# Do not log stdin: it contains the test password by design.
input=$(cat)
case "$input" in
  *"authonly alice correct-password"*) exit 0 ;;
  *) exit 1 ;;
esac
EOF
cat >"$BIN/launchctl" <<'EOF'
#!/bin/sh
echo "launchctl $*" >>"$MOCK_STATE/calls.log"
exit 0
EOF
cat >"$BIN/pgrep" <<'EOF'
#!/bin/sh
case "$2" in
  Finder) [ "$(cat "$MOCK_STATE/finder")" = 1 ] ;;
  ScreenSaverEngine) [ "$(cat "$MOCK_STATE/screensaver")" = 1 ] ;;
  *) exit 1 ;;
esac
EOF
cat >"$BIN/chown" <<'EOF'
#!/bin/sh
exit 0
EOF
chmod +x "$BIN"/*

run_policy() {
  PATH="$BIN:$PATH" \
  LSM_SESSION_POLICY_SKIP_DARWIN_CHECK=1 \
  LSM_SESSION_POLICY_HOME="$HOME_DIR" \
  LSM_SESSION_POLICY_STATE_DIR="$TMP/lsm-state" \
  LSM_SESSION_POLICY_KCPASSWORD="$TMP/kcpassword" \
  LSM_SESSION_POLICY_LOGINWINDOW_PLIST="$TMP/com.apple.loginwindow" \
  LSM_SESSION_POLICY_SCREENSAVER_PLIST="$TMP/com.apple.screensaver" \
  LSM_SESSION_POLICY_SUDO= \
  LSM_SESSION_POLICY_POWER_DAEMON="$TMP/daemons/com.lsm.powerpolicy.plist" \
  sh "$SCRIPT" "$@"
}
default_value() {
  file="$STATE/defaults/$(printf %s "$1.$2" | tr '/.' '__')"
  [ -f "$file" ] && cat "$file" || true
}
currenthost_value() {
  file="$STATE/defaults/currenthost_$(printf %s "$1.$2" | tr '/.' '__')"
  [ -f "$file" ] && cat "$file" || true
}
fail() { echo "FAIL: $*" >&2; exit 1; }
assert_contains() { case "$1" in *"$2"*) ;; *) fail "expected [$2] in [$1]" ;; esac; }
assert_eq() { [ "$1" = "$2" ] || fail "expected [$2], got [$1]"; }

# Prior user settings that disable must restore.
printf '300\n' >"$STATE/defaults/currenthost_$(printf %s 'com.apple.screensaver.idleTime' | tr '/.' '__')"

out=$(run_policy status --user alice)
assert_contains "$out" 'session_ready=true'
assert_contains "$out" 'filevault=off'
assert_contains "$out" 'auto_login_configured=false'
out=$(run_policy verify-session --user alice)
assert_contains "$out" 'result=ready'

# Wrong password: explicit failure, no auto-login change.
if printf 'wrong\n' | run_policy enable --user alice --password-stdin >"$TMP/out" 2>"$TMP/err"; then
  fail 'wrong password unexpectedly succeeded'
fi
assert_contains "$(cat "$TMP/err")" 'did not accept that password'
[ ! -e "$TMP/kcpassword" ] || fail 'kcpassword created after wrong password'
assert_eq "$(default_value "$TMP/com.apple.loginwindow" autoLoginUser)" ''

# Enable: auto-login + no sleep/display-off/screensaver/screen-lock.
out=$(printf 'correct-password\n' | run_policy enable --user alice --password-stdin)
assert_contains "$out" 'result=enabled'
assert_contains "$out" 'auto_login_configured=true'
assert_eq "$(default_value "$TMP/com.apple.loginwindow" autoLoginUser)" alice
assert_eq "$(currenthost_value com.apple.screensaver idleTime)" 0
assert_eq "$(cat "$STATE/pmset-sleep")" 0
assert_eq "$(cat "$STATE/pmset-displaysleep")" 0
assert_eq "$(cat "$STATE/pmset-powernap")" 0
assert_contains "$out" 'powernap=0'
assert_contains "$out" 'power_policy_daemon=true'
grep -q 'powernap' "$TMP/daemons/com.lsm.powerpolicy.plist" || fail 'power policy daemon missing'
assert_eq "$(cat "$STATE/screenlock")" off
[ -f "$TMP/kcpassword" ] || fail 'kcpassword missing'
assert_eq "$(stat -c %a "$TMP/kcpassword" 2>/dev/null || stat -f %Lp "$TMP/kcpassword")" 600
grep -q 'caffeinate' "$HOME_DIR/Library/LaunchAgents/com.lsm.keepawake.plist" || fail 'keep-awake agent missing'
# Plaintext password must not appear in kcpassword, state, or mock call log.
if grep -R -q 'correct-password' "$TMP/kcpassword" "$TMP/lsm-state" "$STATE/calls.log"; then
  fail 'plaintext password leaked into a file or log'
fi
grep -q 'prior_screensaver_idle_time=300' "$TMP/lsm-state/session-policy.state" || fail 'prior idle time not captured'

# Re-enable is idempotent and must not overwrite the original backup state.
printf 'correct-password\n' | run_policy enable --user alice --password-stdin >/dev/null
grep -q 'prior_screensaver_idle_time=300' "$TMP/lsm-state/session-policy.state" || fail 'backup state overwritten on re-enable'

# Disable restores prior non-secret settings and removes LSM additions.
out=$(run_policy disable --user alice)
assert_contains "$out" 'result=disabled'
assert_eq "$(default_value "$TMP/com.apple.loginwindow" autoLoginUser)" ''
assert_eq "$(currenthost_value com.apple.screensaver idleTime)" 300
assert_eq "$(cat "$STATE/pmset-sleep")" 10
assert_eq "$(cat "$STATE/pmset-displaysleep")" 5
[ ! -e "$TMP/kcpassword" ] || fail 'kcpassword not removed by disable'
[ ! -e "$HOME_DIR/Library/LaunchAgents/com.lsm.keepawake.plist" ] || fail 'keep-awake agent not removed'
[ ! -e "$TMP/daemons/com.lsm.powerpolicy.plist" ] || fail 'power policy daemon not removed'
assert_eq "$(cat "$STATE/pmset-powernap")" 1
[ ! -e "$TMP/lsm-state/session-policy.state" ] || fail 'state file not removed'

# FileVault on: explicit error, nothing applied.
printf 'on\n' >"$STATE/filevault"
if printf 'correct-password\n' | run_policy enable --user alice --password-stdin >"$TMP/out" 2>"$TMP/err"; then
  fail 'FileVault-on enable unexpectedly succeeded'
fi
assert_contains "$(cat "$TMP/err")" 'FileVault is on'
[ ! -e "$TMP/kcpassword" ] || fail 'kcpassword created while FileVault on'
printf 'off\n' >"$STATE/filevault"

# Existing different auto-login user: refuse without --replace-existing,
# back up kcpassword with it, and restore both on disable.
printf 'bob\n' >"$STATE/defaults/$(printf %s "$TMP/com.apple.loginwindow.autoLoginUser" | tr '/.' '__')"
printf 'bob-kcpassword-bytes' >"$TMP/kcpassword"; chmod 600 "$TMP/kcpassword"
if printf 'correct-password\n' | run_policy enable --user alice --password-stdin >"$TMP/out" 2>"$TMP/err"; then
  fail 'replacing another auto-login user unexpectedly succeeded'
fi
assert_contains "$(cat "$TMP/err")" '--replace-existing'
printf 'correct-password\n' | run_policy enable --user alice --replace-existing --password-stdin >/dev/null
assert_eq "$(default_value "$TMP/com.apple.loginwindow" autoLoginUser)" alice
run_policy disable --user alice >/dev/null
assert_eq "$(default_value "$TMP/com.apple.loginwindow" autoLoginUser)" bob
assert_eq "$(cat "$TMP/kcpassword")" 'bob-kcpassword-bytes'

# Login window / Setup Assistant is not a ready session.
printf 'loginwindow\n' >"$STATE/console_user"
if run_policy verify-session --user alice >"$TMP/out" 2>"$TMP/err"; then
  fail 'loginwindow unexpectedly reported ready'
fi
assert_contains "$(cat "$TMP/out")" 'result=not_ready'

echo 'lsm_session_policy_tests: all checks passed'
