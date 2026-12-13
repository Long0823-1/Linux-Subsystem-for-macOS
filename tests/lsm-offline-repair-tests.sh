#!/bin/sh
# Mocked-Recovery tests for lsm-offline-repair.sh. Synthetic Data volume,
# real sqlite3 TCC.db fixtures (modern auth_value, Catalina
# allowed/prompt_count with explicit indirect_object_identifier='UNUSED'
# on both grant paths, legacy-minimal, unsupported schema), PATH mocks
# for diskutil/dscl/defaults/chown.
set -eu
SCRIPT=${1:?usage: lsm-offline-repair-tests.sh /path/to/lsm-offline-repair.sh}
command -v sqlite3 >/dev/null 2>&1 || { echo "sqlite3 missing; skipping"; exit 0; }
command -v python3 >/dev/null 2>&1 || { echo "python3 missing; skipping"; exit 0; }
TMP=$(mktemp -d "${TMPDIR:-/tmp}/lsm-repair-test.XXXXXX")
trap 'rm -rf "$TMP"' EXIT INT TERM
BIN="$TMP/bin"; DATA="$TMP/Data"; PAYLOAD="$TMP/payload"
mkdir -p "$BIN" "$DATA/private/var/db/dslocal/nodes/Default" \
  "$DATA/private/var/db/com.apple.xpc.launchd" \
  "$DATA/Library/Preferences" "$DATA/Library/Application Support/com.apple.TCC" \
  "$DATA/Users/hirata/Library/LaunchAgents" "$PAYLOAD"
export MOCK_LOG="$TMP/calls.log"; : >"$MOCK_LOG"
for cmd in diskutil chown; do
  printf '#!/bin/sh\necho "%s $*" >>"$MOCK_LOG"\nexit 0\n' "$cmd" >"$BIN/$cmd"
  chmod +x "$BIN/$cmd"
done
cat >"$BIN/dscl" <<'EOF'
#!/bin/sh
echo "dscl $*" >>"$MOCK_LOG"
case "$*" in
  *"-mcximport "*)
    for a in "$@"; do last=$a; done
    echo "mcximport-plist-begin" >>"$MOCK_LOG"
    cat "$last" >>"$MOCK_LOG" 2>/dev/null
    echo "mcximport-plist-end" >>"$MOCK_LOG"
    [ -n "${MOCK_MCX_ALL_FAIL:-}" ] && { echo "mock mcximport failure" >&2; exit 1; }
    ;;
  *"-mcxset "*)
    if [ -n "${MOCK_MCX_ALL_FAIL:-}" ] || [ -n "${MOCK_MCX_FAIL:-}" ]; then
      echo "mock mcxset failure" >&2; exit 1
    fi
    if [ -n "${MOCK_MCX_FAIL_RECORD:-}" ]; then
      case " $* " in *" $MOCK_MCX_FAIL_RECORD "*)
        echo "mock mcxset failure for record $MOCK_MCX_FAIL_RECORD" >&2; exit 1 ;;
      esac
    fi
    ;;
esac
exit 0
EOF
chmod +x "$BIN/dscl"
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
  python3 - "$DSLOCAL" hirata <<'PYEOF'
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

TCC="$DATA/Library/Application Support/com.apple.TCC/TCC.db"
sqlite3 "$TCC" "CREATE TABLE access (service TEXT, client TEXT, client_type INTEGER,
  auth_value INTEGER, auth_reason INTEGER, auth_version INTEGER, csreq BLOB,
  policy_id INTEGER, indirect_object_identifier_type INTEGER,
  indirect_object_identifier TEXT DEFAULT 'UNUSED', indirect_object_code_identity BLOB,
  flags INTEGER, last_modified INTEGER,
  PRIMARY KEY (service, client, client_type, indirect_object_identifier));
  INSERT INTO access (service,client,client_type,auth_value,auth_reason,auth_version,csreq,flags,last_modified)
  VALUES ('kTCCServiceScreenCapture','com.lsm.guestagent',0,2,4,1,X'01020304',0,1);"

# A BTM profile staged by an earlier version must be removed.
mkdir -p "$DATA/private/var/db/ConfigurationProfiles/Setup"
echo stale > "$DATA/private/var/db/ConfigurationProfiles/Setup/com.lsm.btm-suppression.mobileconfig"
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
[ "$(sqlite3 "$TCC" "SELECT count(*) FROM access WHERE service IN ('kTCCServiceAccessibility','kTCCServicePostEvent') AND indirect_object_identifier='UNUSED';")" = 2 ] \
  || fail "modern copied rows must carry indirect_object_identifier='UNUSED'"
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
# No configuration profile may be staged: on Tahoe a profile with
# com.apple.servicemanagement is rejected without a user-approved
# MDM server and only leaves a "downloaded, not installed" entry.
# A profile staged by an earlier version must be removed.
PROFILE="$DATA/private/var/db/ConfigurationProfiles/Setup/com.lsm.btm-suppression.mobileconfig"
[ ! -e "$PROFILE" ] || fail "rejected BTM profile still staged"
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
grep -q '^user=hirata$' "$PAYLOAD/lsm-repair-result.txt" || fail "result user missing"
grep -q '^tcc=granted$' "$PAYLOAD/lsm-repair-result.txt" || fail "result tcc not granted"
[ -f "$DATA/Users/hirata/.local/share/lsm/guest-agent/lsm-guest-agent" ] \
  || fail "agent payload not staged"
ls "$DATA/Library/LSM"/repair-backup-*/TCC.db >/dev/null 2>&1 \
  || fail "TCC.db backup missing"
# No sudoers entry must be created for an existing user.
[ ! -e "$DATA/private/etc/sudoers.d/hirata" ] || fail "sudoers entry created"
# Direct dslocal plist edit (main route): both records merged,
# unrelated MCX domain and record identity preserved, read back.
assert_mcx_plist "$DSLOCAL/computers/localhost.plist" \
  || fail "computer record MCXSettings wrong"
assert_mcx_plist "$DSLOCAL/users/hirata.plist" \
  || fail "user record MCXSettings wrong"
grep -q '<string>AAAA-BBBB</string>' "$DSLOCAL/computers/localhost.plist" \
  || fail "computer record identity not preserved"
grep -q '<string>501</string>' "$DSLOCAL/users/hirata.plist" \
  || fail "user record identity not preserved"
grep -q 'PlistBuddy -c Print :MCXSettings:mcx_application_data:com.apple.notificationsettings:Forced:0:mcx_preference_settings:NotificationSettings:0:BundleIdentifier' "$MOCK_LOG" \
  || fail "MCX plist readback not done"
ls "$DATA/Library/LSM"/repair-backup-*/mcx-plist/computer.plist >/dev/null 2>&1 \
  || fail "computer record backup missing"
ls "$DATA/Library/LSM"/repair-backup-*/mcx-plist/user.plist >/dev/null 2>&1 \
  || fail "user record backup missing"
grep -q '^btm_mcx=notificationsettings=ok-plist,servicemanagement=ok-plist,plist_computer=ok,plist_user=ok$' \
  "$PAYLOAD/lsm-repair-result.txt" || fail "result btm_mcx not ok-plist"
grep -q '^btm_mcx=notificationsettings=ok-plist,servicemanagement=ok-plist,plist_computer=ok,plist_user=ok$' \
  "$DATA/Users/hirata/.local/share/lsm/repair-result.txt" \
  || fail "home repair-result btm_mcx not ok-plist"
# Record-path fallback: /Local/Target/... failing falls through to
# /Computers/localhost, with both dscl outputs in the log.
export MOCK_MCX_FAIL_RECORD=/Local/Target/Computers/localhost
out=$(run_repair) || fail "repair failed on first-record mcxset failure"
unset MOCK_MCX_FAIL_RECORD
echo "$out" | grep -q 'notificationsettings mcxset FAILED record=/Local/Target/Computers/localhost output=mock mcxset failure' \
  || fail "first-record mcxset failure not logged with output: $out"
echo "$out" | grep -q 'notificationsettings mcxset ok record=/Computers/localhost' \
  || fail "second-record mcxset fallback not used: $out"
grep -q '^btm_mcx=notificationsettings=ok-plist,servicemanagement=ok-plist,plist_computer=ok,plist_user=ok$' \
  "$PAYLOAD/lsm-repair-result.txt" || fail "result btm_mcx not ok-plist after record fallback"
# mcximport fallback: -mcxset failing on both records generates the
# Forced/mcx_preference_settings plist and imports it.
export MOCK_MCX_FAIL=1
out=$(run_repair) || fail "repair failed when dscl -mcxset failed"
unset MOCK_MCX_FAIL
echo "$out" | grep -q 'mcximport plist generated' \
  || fail "mcximport plist not generated: $out"
echo "$out" | grep -q 'mcximport ok record=/Local/Target/Computers/localhost' \
  || fail "mcximport not attempted/succeeded: $out"
grep -q '<key>com.apple.notificationsettings</key>' "$MOCK_LOG" \
  || fail "mcximport plist missing notificationsettings domain"
grep -q '<key>com.apple.servicemanagement</key>' "$MOCK_LOG" \
  || fail "mcximport plist missing servicemanagement domain"
grep -q '<key>Forced</key>' "$MOCK_LOG" || fail "mcximport plist missing Forced"
grep -q '<key>mcx_preference_settings</key>' "$MOCK_LOG" \
  || fail "mcximport plist missing mcx_preference_settings"
grep -q '^btm_mcx=notificationsettings=ok-plist,servicemanagement=ok-plist,plist_computer=ok,plist_user=ok$' \
  "$PAYLOAD/lsm-repair-result.txt" || fail "result btm_mcx not ok-plist after mcximport fallback"
# Every dscl stage failing is logged with its output and must not
# fail repair; the direct plist edit (main route) still lands.
export MOCK_MCX_ALL_FAIL=1
out=$(run_repair) || fail "repair failed when all dscl MCX stages failed"
unset MOCK_MCX_ALL_FAIL
echo "$out" | grep -q 'mcximport FAILED record=/Computers/localhost output=mock mcximport failure' \
  || fail "mcximport failure not logged with output: $out"
echo "$out" | grep -q 'plist computer readback .*NotificationSettings\[0\]=com.apple.btmnotificationagent NotificationsEnabled=false' \
  || fail "plist readback not logged: $out"
grep -q '^btm_mcx=notificationsettings=ok-plist,servicemanagement=ok-plist,plist_computer=ok,plist_user=ok$' \
  "$PAYLOAD/lsm-repair-result.txt" || fail "result btm_mcx not ok-plist when dscl failed"
# Missing computer record is created (minimal localhost record);
# a missing user record is skipped, never created as a bare account.
rm -f "$DSLOCAL/computers/localhost.plist"
out=$(run_repair) || fail "repair failed with missing computer record"
echo "$out" | grep -q 'plist computer record missing, creating' \
  || fail "computer record creation not logged: $out"
grep -q '<string>localhost</string>' "$DSLOCAL/computers/localhost.plist" \
  || fail "created computer record has no name"
grep -q 'com.apple.btmnotificationagent' "$DSLOCAL/computers/localhost.plist" \
  || fail "created computer record has no MCXSettings"
make_mcx_fixtures
mv "$DSLOCAL/users/hirata.plist" "$TMP/hirata.plist.saved"
out=$(run_repair) || fail "repair failed with missing user record"
[ ! -e "$DSLOCAL/users/hirata.plist" ] || fail "bare user record was created"
grep -q '^btm_mcx=notificationsettings=ok-plist-partial,servicemanagement=ok-plist-partial,plist_computer=ok,plist_user=skipped-missing-record$' \
  "$PAYLOAD/lsm-repair-result.txt" || fail "result btm_mcx not ok-plist-partial"
mv "$TMP/hirata.plist.saved" "$DSLOCAL/users/hirata.plist"
# PlistBuddy failing: the dscl result stands, the plist failure is
# recorded, and repair still succeeds. Both routes failing is
# recorded as failed and is still not fatal.
export MOCK_PLISTBUDDY_FAIL=1
out=$(run_repair) || fail "repair failed when PlistBuddy failed"
unset MOCK_PLISTBUDDY_FAIL
echo "$out" | grep -q 'plist computer=failed user=failed' \
  || fail "plist failure not logged: $out"
grep -q '^btm_mcx=notificationsettings=ok,servicemanagement=ok,plist_computer=failed,plist_user=failed$' \
  "$PAYLOAD/lsm-repair-result.txt" || fail "result btm_mcx not dscl-ok/plist-failed"
export MOCK_PLISTBUDDY_FAIL=1 MOCK_MCX_ALL_FAIL=1
out=$(run_repair) || fail "repair failed when both MCX routes failed"
unset MOCK_PLISTBUDDY_FAIL MOCK_MCX_ALL_FAIL
grep -q '^btm_mcx=notificationsettings=failed,servicemanagement=failed,plist_computer=failed,plist_user=failed$' \
  "$PAYLOAD/lsm-repair-result.txt" || fail "result btm_mcx not failed on both routes"
# User bundle: when Recovery can sign and installs the system
# bundle, an existing per-user bundle (the LaunchAgent target) is
# replaced with the same signed bundle and chowned back to the user.
USER_BUNDLE="$DATA/Users/hirata/.local/share/lsm/lsm-guest-agent.app"
mkdir -p "$USER_BUNDLE/Contents/MacOS"
printf 'old-agent\n' >"$USER_BUNDLE/Contents/MacOS/lsm-guest-agent"
printf 'stale\n' >"$USER_BUNDLE/Contents/stale-marker"
BIN2="$TMP/bin2"; mkdir -p "$BIN2"
cat >"$BIN2/codesign" <<'EOF'
#!/bin/sh
case "$*" in
  *"-d -r-"*) echo '# designated => identifier "com.lsm.guestagent"' ;;
esac
exit 0
EOF
cat >"$BIN2/csreq" <<'EOF'
#!/bin/sh
out=""
while [ $# -gt 0 ]; do
  if [ "$1" = -b ]; then shift; out=$1; fi
  shift
done
printf '\001\002\003\004' >"$out"
exit 0
EOF
chmod +x "$BIN2/codesign" "$BIN2/csreq"
export LSM_REPAIR_CODESIGN="$BIN2/codesign" LSM_REPAIR_CSREQ="$BIN2/csreq"
out=$(run_repair) || fail "repair with mock codesign failed"
unset LSM_REPAIR_CODESIGN LSM_REPAIR_CSREQ
grep -q '^agent_updated=true$' "$PAYLOAD/lsm-repair-result.txt" \
  || fail "agent_updated not true with mock codesign"
[ "$(cat "$USER_BUNDLE/Contents/MacOS/lsm-guest-agent")" = "fake-agent" ] \
  || fail "user bundle not replaced with the signed bundle"
[ ! -e "$USER_BUNDLE/Contents/stale-marker" ] \
  || fail "user bundle stale contents survived replacement"
[ "$(cat "$DATA/usr/local/lib/lsm/lsm-guest-agent.app/Contents/MacOS/lsm-guest-agent")" = "fake-agent" ] \
  || fail "system bundle not installed"
grep -q "chown -R .* $USER_BUNDLE" "$MOCK_LOG" \
  || fail "user bundle ownership not handed back"
echo "$out" | grep -q 'user guest agent bundle replaced' \
  || fail "user bundle replacement not logged: $out"
# Catalina (10.15) schema: allowed/prompt_count, no auth_value, and
# indirect_object_identifier defaults to NULL on purpose -- the repair
# must write 'UNUSED' explicitly (tccd ignores NULL rows) on both the
# csreq-copy path and the fresh-rows path. A pre-existing denied
# Accessibility row (allowed=0, prompt_count=5) must be updated to
# allowed=1/prompt_count=1, and a pre-existing NULL-indirect PostEvent
# row stays (ignored) beside the granted UNUSED row.
rm -f "$TCC"
sqlite3 "$TCC" "CREATE TABLE access (service TEXT NOT NULL, client TEXT NOT NULL,
  client_type INTEGER NOT NULL, allowed INTEGER NOT NULL,
  prompt_count INTEGER NOT NULL, csreq BLOB, policy_id INTEGER,
  indirect_object_identifier_type INTEGER,
  indirect_object_identifier TEXT DEFAULT NULL,
  indirect_object_code_identity BLOB, flags INTEGER,
  last_modified INTEGER NOT NULL DEFAULT 0,
  PRIMARY KEY (service, client, client_type, indirect_object_identifier));
  INSERT INTO access (service,client,client_type,allowed,prompt_count,csreq,flags,last_modified,indirect_object_identifier)
  VALUES ('kTCCServiceScreenCapture','com.lsm.guestagent',0,1,1,X'01020304',0,1,'UNUSED');
  INSERT INTO access (service,client,client_type,allowed,prompt_count,csreq,flags,last_modified,indirect_object_identifier)
  VALUES ('kTCCServiceAccessibility','com.lsm.guestagent',0,0,5,X'FF',0,1,'UNUSED');
  INSERT INTO access (service,client,client_type,allowed,prompt_count,csreq,flags,last_modified,indirect_object_identifier)
  VALUES ('kTCCServicePostEvent','com.lsm.guestagent',0,0,1,X'FF',0,1,NULL);"
out=$(run_repair) || fail "catalina csreq-copy repair failed: $out"
echo "$out" | grep -q 'tcc schema: legacy' \
  || fail "catalina schema not detected as legacy: $out"
grep -q '^tcc=granted$' "$PAYLOAD/lsm-repair-result.txt" \
  || fail "catalina result tcc not granted"
for service in kTCCServiceAccessibility kTCCServicePostEvent; do
  [ "$(sqlite3 "$TCC" "SELECT count(*) FROM access WHERE service='$service' AND client='com.lsm.guestagent' AND allowed=1 AND prompt_count=1 AND indirect_object_identifier='UNUSED' AND hex(csreq)='01020304';")" = 1 ] \
    || fail "catalina $service row not granted by csreq copy"
done
[ "$(sqlite3 "$TCC" "SELECT count(*) FROM access WHERE indirect_object_identifier IS NULL;")" = 1 ] \
  || fail "catalina pre-existing NULL row should be left alone"
out=$(run_repair) || fail "catalina csreq-copy re-repair failed: $out"
[ "$(sqlite3 "$TCC" "SELECT count(*) FROM access;")" = 4 ] \
  || fail "catalina re-repair duplicated rows (3 UNUSED + 1 pre-existing NULL)"
# Fresh rows on Catalina: mock codesign installs the bundle and all
# 3 services x 3 client spellings land as allowed=1/prompt_count=1
# with explicit 'UNUSED'.
export LSM_REPAIR_CODESIGN="$BIN2/codesign" LSM_REPAIR_CSREQ="$BIN2/csreq"
out=$(run_repair) || fail "catalina fresh-rows repair failed: $out"
unset LSM_REPAIR_CODESIGN LSM_REPAIR_CSREQ
grep -q '^tcc=granted$' "$PAYLOAD/lsm-repair-result.txt" \
  || fail "catalina fresh-rows result tcc not granted"
[ "$(sqlite3 "$TCC" "SELECT count(*) FROM access WHERE allowed=1 AND prompt_count=1 AND indirect_object_identifier='UNUSED' AND hex(csreq)='01020304';")" = 9 ] \
  || fail "catalina fresh rows not granted for all services/clients"
[ "$(sqlite3 "$TCC" "SELECT count(*) FROM access WHERE indirect_object_identifier IS NULL;")" = 1 ] \
  || fail "catalina fresh rows overwrote the pre-existing NULL row"
# Older allowed-era table (pre-10.15 shape): no indirect/flags/
# last_modified columns at all. The csreq-copy path must still grant.
rm -f "$TCC"
sqlite3 "$TCC" "CREATE TABLE access (service TEXT NOT NULL, client TEXT NOT NULL,
  client_type INTEGER NOT NULL, allowed INTEGER NOT NULL,
  prompt_count INTEGER NOT NULL, csreq BLOB,
  PRIMARY KEY (service, client, client_type));
  INSERT INTO access (service,client,client_type,allowed,prompt_count,csreq)
  VALUES ('kTCCServiceScreenCapture','com.lsm.guestagent',0,1,1,X'01020304');"
out=$(run_repair) || fail "legacy-minimal repair failed: $out"
grep -q '^tcc=granted$' "$PAYLOAD/lsm-repair-result.txt" \
  || fail "legacy-minimal result tcc not granted"
[ "$(sqlite3 "$TCC" "SELECT count(*) FROM access WHERE allowed=1 AND prompt_count=1 AND hex(csreq)='01020304';")" = 3 ] \
  || fail "legacy-minimal rows not granted"
out=$(run_repair) || fail "legacy-minimal re-repair failed: $out"
[ "$(sqlite3 "$TCC" "SELECT count(*) FROM access;")" = 3 ] \
  || fail "legacy-minimal re-repair duplicated rows"
# Unsupported schema (neither auth_value nor allowed): repair reports
# grant-failed, exits non-zero, and writes nothing to the table.
rm -f "$TCC"
sqlite3 "$TCC" "CREATE TABLE access (service TEXT, client TEXT,
  client_type INTEGER, csreq BLOB);"
if out=$(run_repair 2>&1); then fail "unsupported schema unexpectedly succeeded"; fi
echo "$out" | grep -q 'tcc access schema unsupported' \
  || fail "unsupported schema not logged: $out"
grep -q '^tcc=grant-failed$' "$PAYLOAD/lsm-repair-result.txt" \
  || fail "unsupported schema result tcc not grant-failed"
[ "$(sqlite3 "$TCC" "SELECT count(*) FROM access;")" = 0 ] \
  || fail "unsupported schema was written to"
echo "lsm-offline-repair-tests: all checks passed"
