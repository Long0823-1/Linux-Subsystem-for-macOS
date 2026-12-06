#!/bin/sh
# install-in-guest-linux.sh: one .app bundle identity, stable-identifier
# signing with ad-hoc fallback, pmset powernap 0 verified, power daemon,
# identity marker + re-grant attempt. Mocked codesign/pmset/launchctl.
set -eu
SCRIPT=${1:?usage: lsm-agent-install-tests.sh <install-in-guest-linux.sh>}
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
chmod +x "$BIN/"*
export MOCK_STATE="$TMP"; printf '1\n' > "$TMP/powernap"

run_install() {
  HOME="$HOME_DIR" LSM_AGENT_SUDO= \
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
grep -q '^signing=stable-identifier$' \
  "$HOME_DIR/.local/share/lsm/guest-agent/identity.txt" || fail "identity marker wrong"
[ "$(cat "$TMP/powernap")" = 0 ] || fail "pmset powernap state not 0"

# codesign refusing the stable requirement falls back to ad-hoc cdhash and
# reports the identity change (host then re-grants automatically).
out=$(MOCK_STABLE=0 run_install)
echo "$out" | grep -q 'signing=adhoc-cdhash' || fail "adhoc fallback missing: $out"
echo "$out" | grep -q 'agent_identity_changed=true' || fail "identity change not reported: $out"

echo "lsm-agent-install-tests: all checks passed"
