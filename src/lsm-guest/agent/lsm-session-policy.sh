#!/bin/sh
# LSM macOS guest session policy.
#
# Purpose: a macOS app launched from a Linux shortcut must not stop at the
# login window, a screen saver, or a locked/sleeping display.
#
#   lsm-session-policy.sh status [--user USER]
#   lsm-session-policy.sh enable [--user USER] [--replace-existing]
#   lsm-session-policy.sh disable [--user USER]
#   lsm-session-policy.sh verify-session [--user USER]
#
# Run enable/disable inside macOS after Setup Assistant, as the account that
# should be logged in automatically. The account password is prompted for on
# the guest terminal and is never accepted from argv/environment, printed, or
# stored in plaintext. macOS itself stores only its obfuscated /etc/kcpassword
# representation (root-only, mode 600). Automatic login is impossible while
# FileVault is on; enable fails explicitly in that case.
#
# disable restores the non-secret settings captured by the first enable. If an
# existing kcpassword had to be replaced, its root-only backup is restored.
set -eu

CMD=${1:-status}
[ $# -gt 0 ] && shift || true
TARGET_USER=${LSM_SESSION_POLICY_USER:-}
REPLACE_EXISTING=0
PASSWORD_STDIN=0
while [ $# -gt 0 ]; do
  case "$1" in
    --user) [ $# -ge 2 ] || { echo "error: --user requires a value" >&2; exit 2; }; TARGET_USER=$2; shift 2 ;;
    --replace-existing) REPLACE_EXISTING=1; shift ;;
    --password-stdin) PASSWORD_STDIN=1; shift ;; # tests / an already-private stdin only
    -h|--help) CMD=help; shift ;;
    *) echo "error: unknown argument: $1" >&2; exit 2 ;;
  esac
done

if [ "$CMD" = help ]; then
  cat <<'EOF'
Usage:
  lsm-session-policy.sh status [--user USER]
  lsm-session-policy.sh enable [--user USER] [--replace-existing]
  lsm-session-policy.sh disable [--user USER]
  lsm-session-policy.sh verify-session [--user USER]

enable prompts inside macOS for the account password. It does not accept a
password from argv or the environment and does not store it in plaintext.
Automatic login cannot be enabled while FileVault is on.
EOF
  exit 0
fi
case "$CMD" in status|enable|disable|verify-session) ;; *)
  echo "error: command must be status, enable, disable, or verify-session" >&2; exit 2 ;;
esac

if [ "${LSM_SESSION_POLICY_SKIP_DARWIN_CHECK:-0}" != 1 ] && [ "$(uname -s 2>/dev/null || true)" != Darwin ]; then
  echo "error: this script must run inside the macOS guest" >&2
  exit 3
fi

HOME_DIR=${LSM_SESSION_POLICY_HOME:-$HOME}
STATE_DIR=${LSM_SESSION_POLICY_STATE_DIR:-/Library/LSM}
STATE_FILE="$STATE_DIR/session-policy.state"
KCPASSWORD=${LSM_SESSION_POLICY_KCPASSWORD:-/etc/kcpassword}
KCPASSWORD_BACKUP="$STATE_DIR/kcpassword.pre-lsm"
LOGINWINDOW_PLIST=${LSM_SESSION_POLICY_LOGINWINDOW_PLIST:-/Library/Preferences/com.apple.loginwindow}
SCREENSAVER_PLIST=${LSM_SESSION_POLICY_SCREENSAVER_PLIST:-/Library/Preferences/com.apple.screensaver}
KEEP_AWAKE_LABEL=com.lsm.keepawake
KEEP_AWAKE_PLIST="$HOME_DIR/Library/LaunchAgents/$KEEP_AWAKE_LABEL.plist"
POWER_DAEMON=${LSM_SESSION_POLICY_POWER_DAEMON:-/Library/LaunchDaemons/com.lsm.powerpolicy.plist}
SUDO=${LSM_SESSION_POLICY_SUDO-sudo}

if [ -z "$TARGET_USER" ]; then
  TARGET_USER=$(id -un 2>/dev/null || true)
fi
case "$TARGET_USER" in ''|root|loginwindow|_mbsetupuser)
  echo "error: run as, or pass --user for, the macOS account to log in automatically" >&2; exit 3 ;;
esac
case "$TARGET_USER" in *[!A-Za-z0-9._-]*)
  echo "error: invalid macOS user name: $TARGET_USER" >&2; exit 2 ;;
esac
TARGET_UID=$(id -u "$TARGET_USER" 2>/dev/null || true)
[ -n "$TARGET_UID" ] || { echo "error: macOS user does not exist: $TARGET_USER" >&2; exit 3; }

run_root() {
  if [ -n "$SUDO" ]; then "$SUDO" "$@"; else "$@"; fi
}
read_default() {
  # $1=domain/path $2=key; prints value or empty. Never fails the caller.
  defaults read "$1" "$2" 2>/dev/null || true
}
read_current_host_default() {
  defaults -currentHost read "$1" "$2" 2>/dev/null || true
}
console_user() {
  stat -f %Su /dev/console 2>/dev/null || true
}
filevault_state() {
  out=$(fdesetup status 2>/dev/null || true)
  case "$out" in
    *"FileVault is On"*) echo on ;;
    *"FileVault is Off"*) echo off ;;
    *) echo unknown ;;
  esac
}
screen_lock_state() {
  out=$(sysadminctl -screenLock status 2>&1 || true)
  case "$out" in
    *"screenLock is off"*|*"screen lock is off"*) echo off ;;
    *"screenLock delay"*|*"screenLock is on"*|*"screen lock is on"*) echo on ;;
    *) echo unknown ;;
  esac
}
pmset_value() {
  # $1=key. pmset -g prints one " key value" line per setting.
  pmset -g 2>/dev/null | awk -v k="$1" '$1==k {print $2; exit}'
}
state_get() {
  [ -f "$STATE_FILE" ] || return 0
  awk -F= -v k="$1" '$1==k {sub(/^[^=]*=/,""); print; exit}' "$STATE_FILE" 2>/dev/null || true
}
session_ready() {
  cu=$(console_user)
  [ "$cu" = "$TARGET_USER" ] || return 1
  if pgrep -x ScreenSaverEngine >/dev/null 2>&1; then return 1; fi
  # Finder is the practical proof that Setup Assistant/loginwindow finished
  # and a normal Aqua session exists for app launches.
  pgrep -x Finder >/dev/null 2>&1 || return 1
  return 0
}
print_status() {
  auto_user=$(read_default "$LOGINWINDOW_PLIST" autoLoginUser)
  kc_present=false; [ -e "$KCPASSWORD" ] && kc_present=true
  fv=$(filevault_state)
  lock=$(screen_lock_state)
  idle=$(read_current_host_default com.apple.screensaver idleTime)
  cu=$(console_user)
  ready=false; session_ready && ready=true
  keepawake=false; [ -f "$KEEP_AWAKE_PLIST" ] && keepawake=true
  policy_enabled=false; [ -f "$STATE_FILE" ] && policy_enabled=true
  cat <<EOF
user=$TARGET_USER
console_user=$cu
session_ready=$ready
policy_enabled=$policy_enabled
auto_login_user=$auto_user
auto_login_configured=$([ "$auto_user" = "$TARGET_USER" ] && [ "$kc_present" = true ] && echo true || echo false)
kcpassword_present=$kc_present
filevault=$fv
screen_lock=$lock
screensaver_idle_time=${idle:-unknown}
sleep=$(pmset_value sleep)
display_sleep=$(pmset_value displaysleep)
disk_sleep=$(pmset_value disksleep)
powernap=$(pmset_value powernap)
power_policy_daemon=$([ -f "$POWER_DAEMON" ] && echo true || echo false)
keepawake_agent=$keepawake
state_file=$STATE_FILE
EOF
}

install_power_daemon() {
  # PowerManagement defaults alone left powernap=1 on the measured guest;
  # only pmset -a powernap 0 persisted. The daemon re-applies the policy
  # at every boot so a later defaults write cannot revive Power Nap.
  tmp=$(mktemp "${TMPDIR:-/tmp}/lsm-powerpolicy.XXXXXX")
  cat >"$tmp" <<'PLIST'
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
PLIST
  run_root mkdir -p "$(dirname "$POWER_DAEMON")"
  run_root cp "$tmp" "$POWER_DAEMON"
  run_root chown root:wheel "$POWER_DAEMON" 2>/dev/null || true
  run_root chmod 644 "$POWER_DAEMON"
  rm -f "$tmp"
  run_root launchctl bootstrap system "$POWER_DAEMON" >/dev/null 2>&1 || \
    run_root launchctl kickstart -k system/com.lsm.powerpolicy >/dev/null 2>&1 || true
}
apply_power_policy() {
  # Apply + verify: defaults do not move powernap, pmset does. Retry a
  # few times (pmset can race powerd at login) and report honestly.
  attempt=0
  while [ $attempt -lt 3 ]; do
    run_root pmset -a sleep 0 displaysleep 0 disksleep 0 powernap 0 standby 0 autopoweroff 0 ttyskeepawake 1
    [ "$(pmset_value powernap)" = 0 ] && return 0
    attempt=$((attempt + 1)); sleep 1
  done
  [ "$(pmset_value powernap)" = 0 ]
}
remove_power_daemon() {
  run_root launchctl bootout system/com.lsm.powerpolicy >/dev/null 2>&1 || true
  run_root rm -f "$POWER_DAEMON"
}

capture_state_once() {
  [ -f "$STATE_FILE" ] && return 0
  run_root mkdir -p "$STATE_DIR"
  tmp=$(mktemp "${TMPDIR:-/tmp}/lsm-session-policy.XXXXXX")
  # Only non-secret prior values are recorded. kcpassword itself is backed up
  # separately, root-only, and only when replacement was explicitly allowed.
  {
    printf 'version=1\n'
    printf 'user=%s\n' "$TARGET_USER"
    printf 'prior_auto_login_user=%s\n' "$(read_default "$LOGINWINDOW_PLIST" autoLoginUser)"
    printf 'prior_kcpassword_present=%s\n' "$([ -e "$KCPASSWORD" ] && echo 1 || echo 0)"
    printf 'prior_disable_screen_lock=%s\n' "$(read_default "$LOGINWINDOW_PLIST" DisableScreenLock)"
    printf 'prior_screensaver_idle_time=%s\n' "$(read_current_host_default com.apple.screensaver idleTime)"
    printf 'prior_loginwindow_screensaver_idle_time=%s\n' "$(read_default "$SCREENSAVER_PLIST" loginWindowIdleTime)"
    printf 'prior_sleep=%s\n' "$(pmset_value sleep)"
    printf 'prior_displaysleep=%s\n' "$(pmset_value displaysleep)"
    printf 'prior_disksleep=%s\n' "$(pmset_value disksleep)"
    printf 'prior_powernap=%s\n' "$(pmset_value powernap)"
    printf 'prior_keepawake_plist=%s\n' "$([ -f "$KEEP_AWAKE_PLIST" ] && echo 1 || echo 0)"
  } >"$tmp"
  run_root cp "$tmp" "$STATE_FILE"
  run_root chmod 600 "$STATE_FILE"
  rm -f "$tmp"
}

read_password() {
  # Sets PW. Prompt only on the guest terminal; --password-stdin exists for
  # tests and for a caller that already owns a private stdin channel.
  PW=
  if [ "$PASSWORD_STDIN" = 1 ]; then
    IFS= read -r PW || true
    return 0
  fi
  if [ ! -r /dev/tty ] || [ ! -w /dev/tty ]; then
    echo "error: enable needs an interactive macOS terminal to prompt for the account password" >&2
    exit 3
  fi
  printf 'macOS account password for %s: ' "$TARGET_USER" >/dev/tty
  old_stty=$(stty -g </dev/tty 2>/dev/null || true)
  trap 'stty "$old_stty" </dev/tty 2>/dev/null || true; PW=; unset PW' EXIT INT TERM
  stty -echo </dev/tty 2>/dev/null || true
  IFS= read -r PW </dev/tty || true
  stty "$old_stty" </dev/tty 2>/dev/null || true
  printf '\n' >/dev/tty
  trap - EXIT INT TERM
}
verify_password() {
  # Password travels on dscl's stdin (interactive command), never argv/log.
  # A password containing a newline cannot be represented here; macOS account
  # passwords used for auto-login must not contain one for this flow.
  printf 'authonly %s %s\nquit\n' "$TARGET_USER" "$PW" | dscl . >/dev/null 2>&1
}
write_kcpassword() {
  tmp=$(mktemp "${TMPDIR:-/tmp}/lsm-kcpassword.XXXXXX")
  chmod 600 "$tmp"
  # Perl is part of macOS. Password arrives on stdin; output is macOS's
  # obfuscated kcpassword form (NUL-terminated, padded to 12 bytes, XOR key).
  printf %s "$PW" | perl -e '
    local $/; my $pw=<STDIN>; $pw="" unless defined $pw;
    my @key=(0x7D,0x89,0x52,0x23,0xD2,0xBC,0xDD,0xEA,0xA3,0xB9,0x1F);
    my $data=$pw."\0"; $data.="\0" while length($data)%12;
    for(my $i=0;$i<length($data);$i++){substr($data,$i,1)=chr(ord(substr($data,$i,1))^$key[$i%@key]);}
    binmode STDOUT; print $data;
  ' >"$tmp"
  dest_tmp="$KCPASSWORD.lsm-tmp.$$"
  run_root cp "$tmp" "$dest_tmp"
  run_root chmod 600 "$dest_tmp"
  run_root chown root:wheel "$dest_tmp" 2>/dev/null || run_root chown root "$dest_tmp"
  run_root mv -f "$dest_tmp" "$KCPASSWORD"
  rm -f "$tmp"
}
install_keepawake_agent() {
  mkdir -p "$(dirname "$KEEP_AWAKE_PLIST")"
  if [ ! -f "$KEEP_AWAKE_PLIST" ]; then
    cat >"$KEEP_AWAKE_PLIST" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key><string>$KEEP_AWAKE_LABEL</string>
  <key>ProgramArguments</key>
  <array>
    <string>/usr/bin/caffeinate</string>
    <string>-dimsu</string>
  </array>
  <key>RunAtLoad</key><true/>
  <key>KeepAlive</key><true/>
</dict>
</plist>
EOF
    chmod 644 "$KEEP_AWAKE_PLIST"
  fi
  launchctl bootout "gui/$TARGET_UID/$KEEP_AWAKE_LABEL" >/dev/null 2>&1 || true
  launchctl bootstrap "gui/$TARGET_UID" "$KEEP_AWAKE_PLIST" >/dev/null 2>&1 || \
    launchctl load -w "$KEEP_AWAKE_PLIST" >/dev/null 2>&1 || true
}
remove_keepawake_agent() {
  launchctl bootout "gui/$TARGET_UID/$KEEP_AWAKE_LABEL" >/dev/null 2>&1 || true
  launchctl unload "$KEEP_AWAKE_PLIST" >/dev/null 2>&1 || true
  if [ "$(state_get prior_keepawake_plist)" != 1 ]; then
    rm -f "$KEEP_AWAKE_PLIST"
  fi
}
restore_default() {
  # $1=domain/path $2=key $3=prior value (empty means delete)
  if [ -n "$3" ]; then
    run_root defaults write "$1" "$2" "$3" >/dev/null 2>&1 || true
  else
    run_root defaults delete "$1" "$2" >/dev/null 2>&1 || true
  fi
}
restore_current_host_default() {
  if [ -n "$3" ]; then
    defaults -currentHost write "$1" "$2" -int "$3" >/dev/null 2>&1 || true
  else
    defaults -currentHost delete "$1" "$2" >/dev/null 2>&1 || true
  fi
}

case "$CMD" in
  status)
    print_status
    ;;
  verify-session)
    print_status
    if session_ready; then
      echo "result=ready"
    else
      echo "result=not_ready"
      echo "error: macOS is not in a logged-in Finder session for $TARGET_USER (Setup Assistant, login window, screen saver, or another user may be active)" >&2
      exit 4
    fi
    ;;
  enable)
    if [ "$(filevault_state)" = on ]; then
      echo "error: automatic login cannot be enabled while FileVault is on; turn FileVault off in macOS first, wait for decryption, then run enable again" >&2
      exit 3
    fi
    existing_auto=$(read_default "$LOGINWINDOW_PLIST" autoLoginUser)
    if [ -n "$existing_auto" ] && [ "$existing_auto" != "$TARGET_USER" ] && [ "$REPLACE_EXISTING" != 1 ]; then
      echo "error: automatic login is already configured for $existing_auto; re-run with --replace-existing to replace it" >&2
      exit 3
    fi
    if [ -e "$KCPASSWORD" ] && [ "$existing_auto" != "$TARGET_USER" ] && [ "$REPLACE_EXISTING" != 1 ]; then
      echo "error: $KCPASSWORD already exists for another automatic-login setup; re-run with --replace-existing to back it up and replace it" >&2
      exit 3
    fi
    # Authenticate sudo before prompting for the account password, so a
    # failure does not leave a half-applied policy.
    run_root true
    capture_state_once
    if [ -e "$KCPASSWORD" ] && [ "$existing_auto" != "$TARGET_USER" ]; then
      run_root cp "$KCPASSWORD" "$KCPASSWORD_BACKUP"
      run_root chmod 600 "$KCPASSWORD_BACKUP"
    fi
    read_password
    if [ -z "$PW" ]; then
      echo "error: empty account password; automatic login was not changed" >&2
      exit 3
    fi
    if ! verify_password; then
      PW=; unset PW
      echo "error: macOS did not accept that password for $TARGET_USER; automatic login was not changed" >&2
      exit 3
    fi
    write_kcpassword
    PW=; unset PW
    run_root defaults write "$LOGINWINDOW_PLIST" autoLoginUser "$TARGET_USER"
    run_root defaults write "$LOGINWINDOW_PLIST" DisableScreenLock -bool true
    run_root defaults write "$SCREENSAVER_PLIST" loginWindowIdleTime -int 0
    defaults -currentHost write com.apple.screensaver idleTime -int 0
    # Legacy keys are harmless and help older macOS releases; current macOS
    # screen-lock enforcement is handled by sysadminctl below.
    defaults write com.apple.screensaver askForPassword -int 0 >/dev/null 2>&1 || true
    defaults write com.apple.screensaver askForPasswordDelay -int 0 >/dev/null 2>&1 || true
    install_power_daemon
    if ! apply_power_policy; then
      echo "error: powernap is still $(pmset_value powernap) after pmset -a powernap 0; Power Nap suppression is not effective" >&2
      print_status
      exit 4
    fi
    install_keepawake_agent
    if [ "$(screen_lock_state)" != off ]; then
      echo "macOS will prompt again to turn the screen lock off for $TARGET_USER." >&2
      # -password - prompts on the guest terminal; no password in argv/log.
      sysadminctl -screenLock off -password -
    fi
    print_status
    echo "result=enabled"
    echo "note=automatic login applies at the next macOS boot; verify-session checks the current Finder session"
    ;;
  disable)
    run_root true
    prior_auto=$(state_get prior_auto_login_user)
    prior_kc=$(state_get prior_kcpassword_present)
    if [ -n "$prior_auto" ]; then
      run_root defaults write "$LOGINWINDOW_PLIST" autoLoginUser "$prior_auto"
    else
      run_root defaults delete "$LOGINWINDOW_PLIST" autoLoginUser >/dev/null 2>&1 || true
    fi
    if [ "$prior_kc" = 1 ] && [ -e "$KCPASSWORD_BACKUP" ]; then
      run_root cp "$KCPASSWORD_BACKUP" "$KCPASSWORD"
      run_root chmod 600 "$KCPASSWORD"
      run_root rm -f "$KCPASSWORD_BACKUP"
    elif [ "$prior_kc" != 1 ]; then
      run_root rm -f "$KCPASSWORD"
    fi
    restore_default "$LOGINWINDOW_PLIST" DisableScreenLock "$(state_get prior_disable_screen_lock)"
    restore_default "$SCREENSAVER_PLIST" loginWindowIdleTime "$(state_get prior_loginwindow_screensaver_idle_time)"
    restore_current_host_default com.apple.screensaver idleTime "$(state_get prior_screensaver_idle_time)"
    # Restore captured power timers when present; otherwise use conservative
    # macOS-like defaults rather than leaving every timer at zero forever.
    run_root pmset -a \
      sleep "$(state_get prior_sleep | grep -E '^[0-9]+$' || echo 10)" \
      displaysleep "$(state_get prior_displaysleep | grep -E '^[0-9]+$' || echo 10)" \
      disksleep "$(state_get prior_disksleep | grep -E '^[0-9]+$' || echo 10)" \
      powernap "$(state_get prior_powernap | grep -E '^[0-9]+$' || echo 1)"
    remove_power_daemon
    remove_keepawake_agent
    if [ -f "$STATE_FILE" ]; then
      run_root rm -f "$STATE_FILE"
    fi
    print_status
    echo "result=disabled"
    echo "note=screen-lock password requirement is not re-enabled automatically; use System Settings > Lock Screen or sysadminctl -screenLock immediate -password - if wanted"
    ;;
esac
