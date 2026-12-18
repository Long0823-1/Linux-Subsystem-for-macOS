#!/bin/sh
# Mocked-Recovery tests for lsm-offline-setup.sh with user-chosen settings.
# No real guest/volume is touched: Data volume is a synthetic fixture and
# diskutil/dscl/defaults/chown are PATH mocks that only log.
set -eu
SCRIPT=${1:?usage: lsm-offline-setup-tests.sh /path/to/lsm-offline-setup.sh}
command -v python3 >/dev/null 2>&1 || { echo "python3 missing; skipping"; exit 0; }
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
  dscl) case "$*" in
    *"-read "*) exit 1 ;;
    *"-mcximport "*)
      for a in "$@"; do last=$a; done
      echo "mcximport-plist-begin" >>"$MOCK_LOG"
      cat "$last" >>"$MOCK_LOG" 2>/dev/null
      echo "mcximport-plist-end" >>"$MOCK_LOG"
      [ -n "${MOCK_MCX_ALL_FAIL:-}" ] && { echo "mock mcximport failure" >&2; exit 1; } ;;
    *"-mcxset "*)
      if [ -n "${MOCK_MCX_ALL_FAIL:-}" ] || [ -n "${MOCK_MCX_FAIL:-}" ]; then
        echo "mock mcxset failure" >&2; exit 1
      fi
      if [ -n "${MOCK_MCX_FAIL_RECORD:-}" ]; then
        case " $* " in *" $MOCK_MCX_FAIL_RECORD "*)
          echo "mock mcxset failure for record $MOCK_MCX_FAIL_RECORD" >&2; exit 1 ;;
        esac
      fi ;;
    esac ;;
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
DSLOCAL="$DATA/private/var/db/dslocal/nodes/Default"

# PlistBuddy mock (python3/plistlib): Add/Delete/Print with real
# plist types, so the direct dslocal MCX edit is verified on the
# actual record files, including bool-vs-integer types.
cat >"$BIN/PlistBuddy" <<'EOF'
#!/usr/bin/env python3
import os, plistlib, sys
log = os.environ.get("MOCK_LOG")
if log:
    with open(log, "a") as f:
        f.write("PlistBuddy " + " ".join(sys.argv[1:]) + "\n")
if os.environ.get("MOCK_PLISTBUDDY_FAIL"):
    print("mock PlistBuddy failure", file=sys.stderr); sys.exit(1)
args = sys.argv[1:]
if len(args) != 3 or args[0] != "-c":
    print("usage: PlistBuddy -c cmd file", file=sys.stderr); sys.exit(1)
cmd, path_file = args[1], args[2]
parts = cmd.split()
op = parts[0]
def fail(msg):
    print(msg, file=sys.stderr); sys.exit(1)
root = {}
if os.path.exists(path_file) and os.path.getsize(path_file) > 0:
    try:
        with open(path_file, "rb") as f:
            root = plistlib.load(f)
    except Exception as e:
        fail("cannot parse %s: %s" % (path_file, e))
elif op != "Add":
    fail("File Doesn't Exist, Will Create: %s" % path_file)
keys = [k for k in parts[1].split(":") if k != ""] if len(parts) > 1 else []
def parent():
    node = root
    for k in keys[:-1]:
        if isinstance(node, dict):
            if k not in node: fail("Entry Does Not Exist")
            node = node[k]
        elif isinstance(node, list):
            try: node = node[int(k)]
            except Exception: fail("index out of range")
        else:
            fail("not a container")
    return node
def get():
    if not keys: return root
    node = parent(); k = keys[-1]
    if isinstance(node, dict):
        if k not in node: fail("Entry Does Not Exist")
        return node[k]
    if isinstance(node, list):
        try: return node[int(k)]
        except Exception: fail("index out of range")
    fail("not a container")
def fmt(v):
    if isinstance(v, dict):
        return "Dict {\n" + "\n".join("    %s = %s" % (k, fmt(x)) for k, x in v.items()) + "\n}"
    if isinstance(v, list):
        return "Array {\n" + "\n".join("    " + fmt(x) for x in v) + "\n}"
    if isinstance(v, bool):
        return "true" if v else "false"
    return str(v)
if op == "Print":
    print(fmt(get())); sys.exit(0)
if op == "Delete":
    node = parent(); k = keys[-1]
    try:
        if isinstance(node, dict): del node[k]
        else: del node[int(k)]
    except Exception:
        fail("Delete: Entry Does Not Exist")
elif op == "Add":
    if len(parts) < 3: fail("Add needs a type")
    typ = parts[2]; val = " ".join(parts[3:])
    if typ == "dict": value = {}
    elif typ == "array": value = []
    elif typ == "string": value = val
    elif typ == "bool": value = val.lower() in ("true", "yes", "1")
    elif typ == "integer": value = int(val) if val else 0
    elif typ == "real": value = float(val) if val else 0.0
    else: fail("unknown type %s" % typ)
    node = parent(); k = keys[-1]
    if isinstance(node, dict):
        if k in node: fail('Add: "%s" Entry Already Exists' % k)
        node[k] = value
    elif isinstance(node, list):
        i = int(k)
        if i < 0 or i > len(node): fail("index out of range")
        node.insert(i, value)
    else:
        fail("not a container")
else:
    fail("unsupported command %s" % op)
parent_dir = os.path.dirname(os.path.abspath(path_file))
os.makedirs(parent_dir, exist_ok=True)
with open(path_file, "wb") as f:
    plistlib.dump(root, f)
EOF
chmod +x "$BIN/PlistBuddy"
export LSM_PLISTBUDDY="$BIN/PlistBuddy"
# Verify a dslocal record after the direct MCX plist edit: both LSM
# domains exact (bool false, integer AlertType, rule order), and a
# pre-existing unrelated MCX domain preserved (merge, not replace).
assert_mcx_plist() {
  python3 - "$1" <<'PYEOF'
import plistlib, sys
with open(sys.argv[1], "rb") as f:
    root = plistlib.load(f)
app = root["MCXSettings"]["mcx_application_data"]
assert app["com.example.keep"]["Forced"][0]["mcx_preference_settings"]["KeepMe"] == "yes", \
    "unrelated MCX domain not preserved"
ns = app["com.apple.notificationsettings"]["Forced"][0]["mcx_preference_settings"]["NotificationSettings"]
assert [e["BundleIdentifier"] for e in ns] == [
    "com.apple.btmnotificationagent", "com.apple.BTMNotificationAgent"], ns
for e in ns:
    for k in ("NotificationsEnabled", "CriticalAlertEnabled", "ShowInLockScreen",
              "ShowInNotificationCenter", "BadgesEnabled", "SoundsEnabled"):
        assert e[k] is False, (k, e[k])
    assert e["AlertType"] == 0 and not isinstance(e["AlertType"], bool)
rules = app["com.apple.servicemanagement"]["Forced"][0]["mcx_preference_settings"]["Rules"]
assert [(r["RuleType"], r["RuleValue"]) for r in rules] == [
    ("Label", "com.lsm.guestagent"), ("Label", "com.lsm.keepawake"),
    ("Label", "com.lsm.powerpolicy"),
    ("BundleIdentifier", "com.lsm.guestagent")], rules
PYEOF
}

# Pre-existing dslocal records: an unrelated MCX domain that must
# survive the merge, plus a stale notificationsettings domain that
# must be replaced.
make_mcx_fixtures() {
  mkdir -p "$DSLOCAL/computers" "$DSLOCAL/users"
  python3 - "$DSLOCAL" taro <<'PYEOF'
import os, plistlib, sys
base, user = sys.argv[1], sys.argv[2]
keep = {"Forced": [{"mcx_preference_settings": {"KeepMe": "yes"}}]}
stale = {"Forced": [{"mcx_preference_settings": {
    "NotificationSettings": [{"BundleIdentifier": "stale"}]}}]}
computer = {"name": ["localhost"], "generateduid": ["AAAA-BBBB"],
            "MCXSettings": {"mcx_application_data": {
                "com.example.keep": keep,
                "com.apple.notificationsettings": stale}}}
account = {"name": [user], "uid": ["501"],
           "MCXSettings": {"mcx_application_data": {"com.example.keep": keep}}}
for rel, obj in [("computers/localhost.plist", computer),
                 ("users/%s.plist" % user, account)]:
    with open(os.path.join(base, rel), "wb") as f:
        plistlib.dump(obj, f)
PYEOF
}
make_mcx_fixtures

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
# Local MCX layer: dscl -mcxset into the offline computer record,
# both domains, with the BTM bundle disabled and the agent approved.
grep -q 'dscl -f .* localonly -mcxset /Local/Target/Computers/localhost com.apple.notificationsettings NotificationSettings always' "$MOCK_LOG" \
  || fail "local MCX notificationsettings not written"
grep -q 'dscl -f .* localonly -mcxset /Local/Target/Computers/localhost com.apple.servicemanagement Rules always' "$MOCK_LOG" \
  || fail "local MCX servicemanagement not written"
grep -q 'mcxset.*com.apple.btmnotificationagent.*<key>NotificationsEnabled</key><false/>' "$MOCK_LOG" \
  || fail "local MCX does not disable btmnotificationagent"
grep -q 'mcxset.*<key>RuleType</key><string>Label</string><key>RuleValue</key><string>com.lsm.guestagent</string>' "$MOCK_LOG" \
  || fail "local MCX does not approve the agent label"
# Direct dslocal plist edit (main route): both records merged,
# unrelated MCX domain preserved, read back, backed up.
assert_mcx_plist "$DSLOCAL/computers/localhost.plist" \
  || fail "computer record MCXSettings wrong"
assert_mcx_plist "$DSLOCAL/users/taro.plist" \
  || fail "user record MCXSettings wrong"
grep -q 'PlistBuddy -c Print :MCXSettings:mcx_application_data:com.apple.servicemanagement:Forced:0:mcx_preference_settings:Rules:0:RuleValue' "$MOCK_LOG" \
  || fail "MCX plist readback not done"
[ -f "$DATA/Library/LSM/mcx-plist-backup/computer.plist" ] \
  || fail "computer record backup missing"
[ -f "$DATA/Library/LSM/mcx-plist-backup/user.plist" ] \
  || fail "user record backup missing"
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

# Record-path fallback + mcximport fallback, outputs logged.
export MOCK_MCX_FAIL_RECORD=/Local/Target/Computers/localhost
out=$(run_setup) || fail "setup failed on first-record mcxset failure"
unset MOCK_MCX_FAIL_RECORD
echo "$out" | grep -q 'notificationsettings mcxset FAILED record=/Local/Target/Computers/localhost output=mock mcxset failure' \
  || fail "first-record mcxset failure not logged with output: $out"
echo "$out" | grep -q 'notificationsettings mcxset ok record=/Computers/localhost' \
  || fail "second-record mcxset fallback not used: $out"
echo "$out" | grep -q 'btm_mcx=notificationsettings=ok-plist,servicemanagement=ok-plist,plist_computer=ok,plist_user=ok' \
  || fail "btm_mcx not logged ok-plist: $out"
export MOCK_MCX_FAIL=1
out=$(run_setup) || fail "setup failed when dscl -mcxset failed"
unset MOCK_MCX_FAIL
echo "$out" | grep -q 'mcximport ok record=/Local/Target/Computers/localhost' \
  || fail "mcximport fallback not used: $out"
echo "$out" | grep -q 'btm_mcx=notificationsettings=ok-plist,servicemanagement=ok-plist,plist_computer=ok,plist_user=ok' \
  || fail "btm_mcx not logged ok-plist after mcximport fallback: $out"
grep -q '<key>Forced</key>' "$MOCK_LOG" || fail "mcximport plist missing Forced"
grep -q '<key>mcx_preference_settings</key>' "$MOCK_LOG" \
  || fail "mcximport plist missing mcx_preference_settings"
# Every dscl stage failing must not fail setup (set -eu); the
# direct plist edit (main route) still lands.
export MOCK_MCX_ALL_FAIL=1
out=$(run_setup) || fail "setup failed when all dscl MCX stages failed"
unset MOCK_MCX_ALL_FAIL
echo "$out" | grep -q 'mcximport FAILED record=/Computers/localhost output=mock mcximport failure' \
  || fail "mcximport failure not logged with output: $out"
echo "$out" | grep -q 'btm_mcx=notificationsettings=ok-plist,servicemanagement=ok-plist,plist_computer=ok,plist_user=ok' \
  || fail "btm_mcx not logged ok-plist when dscl failed: $out"
# Missing computer record is created; a missing user record is
# skipped, never created as a bare account.
rm -f "$DSLOCAL/computers/localhost.plist"
out=$(run_setup) || fail "setup failed with missing computer record"
grep -q '<string>localhost</string>' "$DSLOCAL/computers/localhost.plist" \
  || fail "created computer record has no name"
grep -q 'com.apple.btmnotificationagent' "$DSLOCAL/computers/localhost.plist" \
  || fail "created computer record has no MCXSettings"
make_mcx_fixtures
mv "$DSLOCAL/users/taro.plist" "$TMP/taro.plist.saved"
out=$(run_setup) || fail "setup failed with missing user record"
[ ! -e "$DSLOCAL/users/taro.plist" ] || fail "bare user record was created"
echo "$out" | grep -q 'btm_mcx=notificationsettings=ok-plist-partial,servicemanagement=ok-plist-partial,plist_computer=ok,plist_user=skipped-missing-record' \
  || fail "btm_mcx not logged ok-plist-partial: $out"
mv "$TMP/taro.plist.saved" "$DSLOCAL/users/taro.plist"
# PlistBuddy failing: dscl result stands, plist failure recorded,
# setup still succeeds; both routes failing likewise (set -eu).
export MOCK_PLISTBUDDY_FAIL=1
out=$(run_setup) || fail "setup failed when PlistBuddy failed"
unset MOCK_PLISTBUDDY_FAIL
echo "$out" | grep -q 'btm_mcx=notificationsettings=ok,servicemanagement=ok,plist_computer=failed,plist_user=failed' \
  || fail "btm_mcx not logged dscl-ok/plist-failed: $out"
export MOCK_PLISTBUDDY_FAIL=1 MOCK_MCX_ALL_FAIL=1
out=$(run_setup) || fail "setup failed when both MCX routes failed"
unset MOCK_PLISTBUDDY_FAIL MOCK_MCX_ALL_FAIL
echo "$out" | grep -q 'btm_mcx=notificationsettings=failed,servicemanagement=failed,plist_computer=failed,plist_user=failed' \
  || fail "btm_mcx not logged failed on both routes: $out"

# Nested already-mounted Data volume is adopted (no mount needed),
# and candidate diagnostics land in GGWORK/account-error.log.
VOL="$TMP/volumes"; NESTED="$VOL/Outer/Inner - Data"
mkdir -p "$NESTED/private/var/db/dslocal/nodes/Default" \
  "$NESTED/private/etc" "$NESTED/Library/LaunchAgents" \
  "$NESTED/Library/Preferences" "$NESTED/Users" "$VOL/GGWORK" \
  "$VOL/Outer/System/Library/CoreServices"
: > "$NESTED/Library/LaunchAgents/local.wphelper.plist"
: > "$VOL/Outer/System/Library/CoreServices/SystemVersion.plist"
out=$(PATH="$BIN:$PATH" LSM_OFFLINE_VOLUMES_DIR="$VOL" \
  sh "$SCRIPT" "$PAYLOAD") || fail "nested Data volume not adopted: $out"
echo "$out" | grep -q "data volume: $NESTED" \
  || fail "nested Data volume not selected: $out"
grep -q 'data candidate:' "$VOL/GGWORK/account-error.log" \
  || fail "candidate diagnostics not recorded"
# No Data volume at all: mount retries are attempted and recorded,
# then exit 2 (never a silent wrong-volume pick).
EMPTY="$TMP/empty-volumes"; mkdir -p "$EMPTY/GGWORK"
if PATH="$BIN:$PATH" LSM_OFFLINE_VOLUMES_DIR="$EMPTY" \
   sh "$SCRIPT" "$PAYLOAD" >"$TMP/nodata.log" 2>&1; then
  fail "missing Data volume accepted"
fi
grep -q 'mount attempt 3/3' "$EMPTY/GGWORK/account-error.log" \
  || fail "mount retries not recorded"
grep -q 'no Data volume after mount retries' "$TMP/nodata.log" \
  || fail "no-Data error not reported"

# Recovery may run with umask 077 and a payload copied with mode 0700.
# The user watcher must still be able to read the root-owned modules.
for f in lsm-arm64-fixer.sh lsm-arm64-launcher lsm-arm64-preparer.py \
         lsm-arm64-watcher.py lsm_arm64_common.py install-arm64-preparer.sh; do
  printf '#!/bin/sh\n' >"$PAYLOAD/$f"
  chmod 700 "$PAYLOAD/$f"
done
mkdir -p "$TMP/toolchain/python/bin"
printf '{}\n' >"$TMP/toolchain/toolchain.json"
printf '#!/bin/sh\n' >"$TMP/toolchain/python/bin/python3"
chmod 700 "$TMP/toolchain/python/bin/python3"
chmod 700 "$TMP/toolchain" "$TMP/toolchain/python" "$TMP/toolchain/python/bin"
tar -czf "$PAYLOAD/hao-embed-toolchain.tar.gz" -C "$TMP" toolchain
mkdir -p "$DATA/Library/Application Support/LSM"
chmod 700 "$DATA/Library/Application Support/LSM"
(umask 077; run_setup) >/dev/null || fail "restrictive umask setup failed"
python3 - "$DATA" <<'PYEOF' || fail "ARM watcher installation permissions incorrect"
import os, stat, sys
root = sys.argv[1]
for path, mode in [
    ("usr/local/lib/lsm", 0o755),
    ("usr/local/lib/lsm/lsm-arm64-preparer.py", 0o644),
    ("usr/local/lib/lsm/lsm-arm64-watcher.py", 0o644),
    ("usr/local/lib/lsm/lsm_arm64_common.py", 0o644),
    ("usr/local/lib/lsm/lsm-arm64-launcher", 0o755),
    ("usr/local/lib/lsm/hao-embed", 0o755),
    ("Library/Application Support/LSM", 0o755),
    ("Library/Application Support/LSM/requests", 0o1777),
    ("Library/Application Support/LSM/results", 0o755),
    ("Library/Application Support/LSM/arm64-originals", 0o700),
    ("Users/taro/Library/LaunchAgents/com.lsm.arm64-fixer.plist", 0o644),
]:
    actual = stat.S_IMODE(os.stat(os.path.join(root, path)).st_mode)
    if actual != mode:
        raise SystemExit(f"{path}: {actual:o} != {mode:o}")
if os.stat(os.path.join(root, "usr/local/lib/lsm/hao-embed/python/bin/python3")).st_mode & 0o005 != 0o005:
    raise SystemExit("toolchain interpreter is not publicly executable")
PYEOF

# Invalid username is rejected.
printf 'username=Root\n' >"$PAYLOAD/settings"
if run_setup 2>/dev/null; then fail "invalid username accepted"; fi
echo "lsm-offline-setup-tests: all checks passed"
