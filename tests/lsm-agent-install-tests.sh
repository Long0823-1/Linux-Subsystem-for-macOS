#!/bin/sh
# install-in-guest-linux.sh: one .app bundle identity, stable-identifier
# signing with ad-hoc fallback, pmset powernap 0 verified, power daemon,
# identity marker + re-grant attempt. Mocked codesign/pmset/launchctl.
set -eu
SCRIPT=${1:?usage: lsm-agent-install-tests.sh <install-in-guest-linux.sh>}
command -v python3 >/dev/null 2>&1 || { echo "python3 missing; skipping"; exit 0; }
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }

SRC="$TMP/src"; BIN="$TMP/bin"; HOME_DIR="$TMP/home"
mkdir -p "$SRC" "$BIN" "$HOME_DIR"
echo fake-agent > "$SRC/lsm-guest-agent"
printf '<plist/>\n' > "$SRC/Info.plist"
echo policy > "$SRC/lsm-session-policy.sh"
cat > "$SRC/lsm-tcc-grant.sh" <<'EOF'
#!/bin/sh
echo "screen_recording_grant=granted client=com.lsm.guestagent"
EOF
cp "$SCRIPT" "$SRC/install-in-guest-linux.sh"

cat > "$BIN/codesign" <<'EOF'
#!/bin/sh
# Records the designated requirement inside the staged bundle.
last=""
for a in "$@"; do last=$a; done
case "$*" in
  *--verify*) exit 0 ;;
  *"-d -r-"*) echo "# designated => $(cat "$last/.mock-req")" ;;
  *"-r=designated"*)
    [ "${MOCK_STABLE:-1}" = 1 ] || exit 1
    printf 'identifier "com.lsm.guestagent"' > "$last/.mock-req" ;;
  *--sign*) printf 'identifier "com.lsm.guestagent" and cdhash H"beef"' > "$last/.mock-req" ;;
  *) exit 1 ;;
esac
EOF
cat > "$BIN/pmset" <<'EOF'
#!/bin/sh
if [ "$1" = -g ]; then echo " powernap $(cat "$MOCK_STATE/powernap")"; exit 0; fi
shift
while [ $# -ge 2 ]; do
  [ "$1" = powernap ] && printf '%s\n' "$2" > "$MOCK_STATE/powernap"
  shift 2
done
EOF
cat > "$BIN/launchctl" <<'EOF'
#!/bin/sh
exit 0
EOF
cat > "$BIN/dscl" <<'EOF'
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
export MOCK_LOG="$TMP/calls.log"; : >"$MOCK_LOG"
chmod +x "$BIN/"*
export MOCK_STATE="$TMP"; printf '1\n' > "$TMP/powernap"
DSLOCAL="$TMP/dslocal"
export LSM_AGENT_DSLOCAL_NODE="$DSLOCAL"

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
  python3 - "$DSLOCAL" "$(id -un)" <<'PYEOF'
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

run_install() {
  PATH="$BIN:$PATH" HOME="$HOME_DIR" LSM_AGENT_SUDO= \
  LSM_AGENT_BUNDLE="$TMP/lib/lsm-guest-agent.app" \
  LSM_AGENT_BIN_LINK="$TMP/bin-link/lsm-guest-agent" \
  LSM_AGENT_CODESIGN="$BIN/codesign" LSM_AGENT_PMSET="$BIN/pmset" \
  LSM_AGENT_LAUNCHCTL="$BIN/launchctl" \
  LSM_AGENT_POWER_DAEMON="$TMP/daemons/com.lsm.powerpolicy.plist" \
  sh "$SRC/install-in-guest-linux.sh"
}

# Pre-existing bare binary at the link path must be replaced by a symlink.
mkdir -p "$TMP/bin-link"; echo bare > "$TMP/bin-link/lsm-guest-agent"
out=$(run_install)
echo "$out" | grep -q 'signing=stable-identifier' || fail "stable signing not used: $out"
echo "$out" | grep -q 'powernap=0' || fail "powernap not verified 0: $out"
echo "$out" | grep -q 'screen_recording_grant=granted' || fail "grant not attempted: $out"
[ -x "$TMP/lib/lsm-guest-agent.app/Contents/MacOS/lsm-guest-agent" ] || fail "bundle missing"
[ -L "$TMP/bin-link/lsm-guest-agent" ] || fail "bin path is not a symlink into the bundle"
case "$(readlink "$TMP/bin-link/lsm-guest-agent")" in
  *lsm-guest-agent.app/Contents/MacOS/lsm-guest-agent) ;;
  *) fail "symlink target wrong: $(readlink "$TMP/bin-link/lsm-guest-agent")" ;;
esac
grep -q 'lsm-guest-agent.app/Contents/MacOS/lsm-guest-agent' \
  "$HOME_DIR/Library/LaunchAgents/com.lsm.guestagent.plist" || fail "LaunchAgent not bundle path"
grep -q 'powernap' "$TMP/daemons/com.lsm.powerpolicy.plist" || fail "power daemon missing"
# Local MCX layer: dscl -mcxset into /Computers/localhost, both
# domains, BTM bundle disabled and agent label approved.
grep -q 'dscl \. -mcxset /Computers/localhost com.apple.notificationsettings NotificationSettings always' "$MOCK_LOG" \
  || fail "local MCX notificationsettings not written"
grep -q 'dscl \. -mcxset /Computers/localhost com.apple.servicemanagement Rules always' "$MOCK_LOG" \
  || fail "local MCX servicemanagement not written"
grep -q 'mcxset.*com.apple.btmnotificationagent.*<key>NotificationsEnabled</key><false/>' "$MOCK_LOG" \
  || fail "local MCX does not disable btmnotificationagent"
grep -q 'mcxset.*<key>RuleType</key><string>Label</string><key>RuleValue</key><string>com.lsm.guestagent</string>' "$MOCK_LOG" \
  || fail "local MCX does not approve the agent label"
echo "$out" | grep -q 'BTM local MCX: notificationsettings=ok-plist servicemanagement=ok-plist plist_computer=ok plist_user=ok' \
  || fail "local MCX result not logged ok-plist: $out"
# Direct dslocal plist edit (main route, online + sudo): both
# records merged, unrelated MCX domain preserved, read back.
assert_mcx_plist "$DSLOCAL/computers/localhost.plist" \
  || fail "computer record MCXSettings wrong"
assert_mcx_plist "$DSLOCAL/users/$(id -un).plist" \
  || fail "user record MCXSettings wrong"
echo "$out" | grep -q 'plist computer readback .*NotificationSettings\[0\]=com.apple.btmnotificationagent NotificationsEnabled=false' \
  || fail "plist readback not logged: $out"
grep -q '^signing=stable-identifier$' \
  "$HOME_DIR/.local/share/lsm/guest-agent/identity.txt" || fail "identity marker wrong"
[ "$(cat "$TMP/powernap")" = 0 ] || fail "pmset powernap state not 0"

# codesign refusing the stable requirement falls back to ad-hoc cdhash and
# reports the identity change (host then re-grants automatically).
out=$(MOCK_STABLE=0 run_install)
echo "$out" | grep -q 'signing=adhoc-cdhash' || fail "adhoc fallback missing: $out"
echo "$out" | grep -q 'agent_identity_changed=true' || fail "identity change not reported: $out"

echo "$out" | grep -q 'btm_mcx=notificationsettings=ok-plist,servicemanagement=ok-plist,plist_computer=ok,plist_user=ok' \
  || fail "btm_mcx not logged ok-plist: $out"
# Record-path fallback: /Computers/localhost failing falls through
# to /Local/Target/Computers/localhost, outputs logged.
export MOCK_MCX_FAIL_RECORD=/Computers/localhost
out=$(run_install) || fail "install failed on first-record mcxset failure"
unset MOCK_MCX_FAIL_RECORD
echo "$out" | grep -q 'notificationsettings mcxset FAILED record=/Computers/localhost output=mock mcxset failure' \
  || fail "first-record mcxset failure not logged with output: $out"
echo "$out" | grep -q 'notificationsettings mcxset ok record=/Local/Target/Computers/localhost' \
  || fail "second-record mcxset fallback not used: $out"
# mcximport fallback when -mcxset fails on both records.
export MOCK_MCX_FAIL=1
out=$(run_install) || fail "install failed when dscl -mcxset failed"
unset MOCK_MCX_FAIL
echo "$out" | grep -q 'mcximport ok record=/Computers/localhost' \
  || fail "mcximport fallback not used: $out"
echo "$out" | grep -q 'btm_mcx=notificationsettings=ok-plist,servicemanagement=ok-plist,plist_computer=ok,plist_user=ok' \
  || fail "btm_mcx not logged ok-plist after mcximport fallback: $out"
grep -q '<key>Forced</key>' "$MOCK_LOG" || fail "mcximport plist missing Forced"
grep -q '<key>mcx_preference_settings</key>' "$MOCK_LOG" \
  || fail "mcximport plist missing mcx_preference_settings"
# Every dscl stage failing is logged and must not fail the
# install (set -eu); the direct plist edit (main route) lands.
export MOCK_MCX_ALL_FAIL=1
out=$(run_install) || fail "install failed when all dscl MCX stages failed"
unset MOCK_MCX_ALL_FAIL
echo "$out" | grep -q 'btm_mcx=notificationsettings=ok-plist,servicemanagement=ok-plist,plist_computer=ok,plist_user=ok' \
  || fail "btm_mcx not logged ok-plist when dscl failed: $out"
echo "$out" | grep -q 'mcximport FAILED record=/Local/Target/Computers/localhost output=mock mcximport failure' \
  || fail "mcximport failure not logged with output: $out"
echo "$out" | grep -q 'screen_recording_grant=granted' \
  || fail "install did not complete after MCX failure: $out"
# PlistBuddy failing online is log-only: dscl result stands, the
# plist failure is recorded, install completes. Both routes
# failing likewise.
export MOCK_PLISTBUDDY_FAIL=1
out=$(run_install) || fail "install failed when PlistBuddy failed"
unset MOCK_PLISTBUDDY_FAIL
echo "$out" | grep -q 'btm_mcx=notificationsettings=ok,servicemanagement=ok,plist_computer=failed,plist_user=failed' \
  || fail "btm_mcx not logged dscl-ok/plist-failed: $out"
echo "$out" | grep -q 'screen_recording_grant=granted' \
  || fail "install did not complete after plist failure: $out"
export MOCK_PLISTBUDDY_FAIL=1 MOCK_MCX_ALL_FAIL=1
out=$(run_install) || fail "install failed when both MCX routes failed"
unset MOCK_PLISTBUDDY_FAIL MOCK_MCX_ALL_FAIL
echo "$out" | grep -q 'BTM local MCX: notificationsettings=failed servicemanagement=failed plist_computer=failed plist_user=failed' \
  || fail "local MCX failure not logged: $out"
echo "$out" | grep -q 'screen_recording_grant=granted' \
  || fail "install did not complete after both MCX routes failed: $out"

echo "lsm-agent-install-tests: all checks passed"
