#!/bin/sh
# agent-iso.sh: atomic build, stale detection/rebuild, idempotent
# mount/unmount, failure cleanup. Uses fake bsdtar/xorriso/reims-ctl.
set -eu
SCRIPT=${1:?usage: lsm-agent-iso-tests.sh <agent-iso.sh>}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }

SHARE="$TMP/share"
mkdir -p "$SHARE/guest-agent" "$SHARE/guest" "$SHARE/manager" "$TMP/bin" "$TMP/root"
echo preparer-v1 > "$SHARE/guest/lsm-arm64-preparer.py"
echo preparer-install-v1 > "$SHARE/guest/install-arm64-preparer.sh"
echo agent-v1 > "$SHARE/guest-agent/lsm-guest-agent"
echo legacy-v1 > "$SHARE/guest-agent/lsm-guest-agent-legacy"
echo plist > "$SHARE/guest-agent/com.lsm.guestagent.plist"
echo policy > "$SHARE/guest-agent/lsm-session-policy.sh"
echo installer > "$SHARE/guest-agent/install-in-guest-linux.sh"
echo agent-source-v1 > "$SHARE/guest-agent/lsm_guest_agent.m"
echo tcc > "$SHARE/guest-agent/lsm-tcc-grant.sh"
echo plist > "$SHARE/guest-agent/Info.plist"
echo png > "$SHARE/manager/lsm.png"
echo 0.0.0-test > "$SHARE/VERSION"

# Fake ISO builder (both names; the script prefers bsdtar). Writes the
# staged agent content into the output so rebuilds are observable.
cat > "$TMP/bin/bsdtar" <<'EOF'
#!/bin/sh
out=""; stage=""
while [ $# -gt 0 ]; do
  case "$1" in
    -cf) out=$2; shift 2 ;;
    -C) stage=$2; shift 2 ;;
    *) shift ;;
  esac
done
[ -f "$stage/install.command" ] || { echo "no install.command" >&2; exit 1; }
if [ "${FAKE_ISO_FAIL:-0}" = 1 ]; then
  echo partial > "$out"; echo "fake builder failure" >&2; exit 1
fi
grep -q Accessibility "$stage/install.command" || { echo "install.command must mention Accessibility grant" >&2; exit 1; }
[ -f "$stage/LSM Guest Agent/lsm_guest_agent.m" ] || { echo "agent source missing from ISO" >&2; exit 1; }
[ -f "$stage/LSM Guest Agent/lsm-guest-agent-legacy" ] || { echo "legacy agent missing from ISO" >&2; exit 1; }
[ -f "$stage/LSM Guest Agent/lsm-arm64-preparer.py" ] || { echo "preparer missing from ISO" >&2; exit 1; }
[ -f "$stage/LSM Guest Agent/install-arm64-preparer.sh" ] || { echo "preparer installer missing from ISO" >&2; exit 1; }
cat "$stage/LSM Guest Agent/lsm-guest-agent" "$stage/LSM Guest Agent/lsm-arm64-preparer.py" "$stage/LSM Guest Agent/install-arm64-preparer.sh" > "$out"
EOF
cp "$TMP/bin/bsdtar" "$TMP/bin/xorriso"
chmod +x "$TMP/bin/bsdtar" "$TMP/bin/xorriso"

# Fake reims-ctl with persistent mount state; insert/eject fail when the
# VM is already in that state, so idempotency must come from the script.
cat > "$TMP/bin/reims-ctl" <<'EOF'
#!/bin/sh
state=${FAKE_REIMS_STATE:?}
log=${FAKE_REIMS_LOG:?}
[ "$XDG_CONFIG_HOME" = "$LSM_ROOT/xdg-config" ] || {
  echo "reims-ctl: no VM named $2 (wrong XDG_CONFIG_HOME: $XDG_CONFIG_HOME)" >&2
  exit 1
}
grep -Fq "\"$LSM_ROOT/runtime/reims-ctl/vms/$2\"" \
  "$XDG_CONFIG_HOME/reims-ctl/vms.toml" || {
  echo "reims-ctl: no VM named $2 (not registered)" >&2
  exit 1
}
case "$1" in
  show)
    echo "name: $2"
    if [ -f "$state" ]; then echo "installer: $(cat "$state")"; fi
    ;;
  insert)
    echo insert >> "$log"
    [ -f "$state" ] && { echo "already inserted" >&2; exit 1; }
    printf '%s\n' "$3" > "$state"
    mkdir -p "$(dirname "$FAKE_VM_TOML")"
    printf 'installer = "%s"\n' "$3" > "$FAKE_VM_TOML" ;;
  eject)
    echo eject >> "$log"
    [ -f "$state" ] || { echo "nothing inserted" >&2; exit 1; }
    rm -f "$state"
    printf 'installer = ""\n' > "$FAKE_VM_TOML" ;;
  *) exit 2 ;;
esac
EOF
chmod +x "$TMP/bin/reims-ctl"
: > "$TMP/reims.log"

export PATH="$TMP/bin:$PATH"
export LSM_ROOT="$TMP/root" LSM_VM_NAME=testvm
export LSM_AGENT_SHARE="$SHARE" LSM_REIMS_CTL="$TMP/bin/reims-ctl"
export FAKE_REIMS_STATE="$TMP/reims.state" FAKE_REIMS_LOG="$TMP/reims.log"
export XDG_CONFIG_HOME="$TMP/stale-config"
export FAKE_VM_TOML="$TMP/root/runtime/reims-ctl/vms/testvm/vm.toml"
mkdir -p "$(dirname "$FAKE_VM_TOML")"
printf 'installer = "/images/original-installer.img"\n' > "$FAKE_VM_TOML"
printf '/images/original-installer.img\n' > "$FAKE_REIMS_STATE"
ISO="$TMP/root/agent/lsm-guest-agent.iso"
run() { sh "$SCRIPT" "$@"; }
no_temps() {
  # No build temporaries may survive in the agent directory.
  for f in "$TMP/root/agent"/.lsm-guest-agent.iso.tmp.* \
           "$TMP/root/agent"/.lsm-guest-agent.iso.manifest.tmp.*; do
    [ -e "$f" ] && fail "temporary left behind: $f"
  done
  return 0
}

rm -f "$FAKE_REIMS_STATE"
out=$(run status)
echo "$out" | grep -q "state: not-built" || fail "status before build: $out"
echo "$out" | grep -q "auto-run in macOS: no" || fail "status must state no auto-run: $out"

out=$(run mount)
[ -f "$ISO" ] || fail "mount did not build the ISO"
grep -q agent-v1 "$ISO" || fail "ISO content wrong"
echo "$out" | grep -q "mounted" || fail "mount output: $out"
echo "$out" | grep -q "install.command" || fail "mount must name install routes: $out"
no_temps
[ "$(grep -c insert "$TMP/reims.log")" = 1 ] || fail "insert count after first mount"

out=$(run status)
echo "$out" | grep -q "state: fresh" || fail "status after build: $out"
echo "$out" | grep -q "mounted: mounted" || fail "status mounted: $out"

# Idempotent mount: no second insert.
out=$(run mount)
echo "$out" | grep -q "already mounted" || fail "second mount: $out"
[ "$(grep -c insert "$TMP/reims.log")" = 1 ] || fail "second mount re-inserted"

# Stale input: status reports it, mount rebuilds instead of reusing.
echo agent-v2 > "$SHARE/guest-agent/lsm-guest-agent"
out=$(run status)
echo "$out" | grep -q "state: stale" || fail "status after input change: $out"
run mount >/dev/null
grep -q agent-v2 "$ISO" || fail "mount did not rebuild stale ISO"
out=$(run status)
echo "$out" | grep -q "state: fresh" || fail "status after rebuild: $out"
no_temps

# The ARM preparer must be copied into the ISO and trigger a rebuild.
echo preparer-v2 > "$SHARE/guest/lsm-arm64-preparer.py"
out=$(run status)
echo "$out" | grep -q "state: stale" || fail "preparer change must mark ISO stale: $out"
run mount >/dev/null
grep -q preparer-v2 "$ISO" || fail "rebuilt ISO must contain current preparer"

# The preparer installer must also refresh the ISO.
echo preparer-install-v2 > "$SHARE/guest/install-arm64-preparer.sh"
out=$(run status)
echo "$out" | grep -q "state: stale" || fail "preparer installer change must mark ISO stale: $out"
run mount >/dev/null
grep -q preparer-install-v2 "$ISO" || fail "rebuilt ISO must contain current preparer installer"

# Agent source change also marks the ISO stale (fresh-install payload parity).
echo agent-source-v2 > "$SHARE/guest-agent/lsm_guest_agent.m"
out=$(run status)
echo "$out" | grep -q "state: stale" || fail "agent source change must mark ISO stale: $out"
run mount >/dev/null
out=$(run status)
echo "$out" | grep -q "state: fresh" || fail "status after source rebuild: $out"

# Legacy agent change also marks the ISO stale.
echo legacy-v2 > "$SHARE/guest-agent/lsm-guest-agent-legacy"
out=$(run status)
echo "$out" | grep -q "state: stale" || fail "legacy agent change must mark ISO stale: $out"
run mount >/dev/null

# Failed build: previous ISO byte-identical, no temporaries.
cp "$ISO" "$TMP/iso.before"
echo agent-v3 > "$SHARE/guest-agent/lsm-guest-agent"
if FAKE_ISO_FAIL=1 run build 2>/dev/null; then
  fail "failing builder must make build fail"
fi
cmp -s "$ISO" "$TMP/iso.before" || fail "failed build clobbered the old ISO"
no_temps
out=$(run status)
echo "$out" | grep -q "state: stale" || fail "ISO must stay stale after failed build: $out"

# Unmount restores the installer that mount displaced.
out=$(run unmount)
echo "$out" | grep -q "ejected" || fail "unmount: $out"
echo "$out" | grep -q "restored previous installer" || fail "installer not restored: $out"
[ "$(cat "$FAKE_REIMS_STATE")" = "/images/original-installer.img" ] \
  || fail "restored installer state wrong: $(cat "$FAKE_REIMS_STATE")"
grep -q 'installer = "/images/original-installer.img"' "$FAKE_VM_TOML" \
  || fail "vm.toml installer not restored"
[ ! -f "$TMP/root/agent/installer-before-agent-iso.testvm" ] \
  || fail "saved-installer state not cleaned up"
# Second unmount: ISO already ejected; the restored installer stays put
# and no further eject/insert happens.
inserts=$(grep -c insert "$TMP/reims.log")
out=$(run unmount)
echo "$out" | grep -q "already ejected" || fail "second unmount: $out"
[ "$(grep -c eject "$TMP/reims.log")" = 1 ] || fail "second unmount re-ejected"
[ "$(grep -c insert "$TMP/reims.log")" = "$inserts" ] || fail "second unmount re-inserted"

echo "lsm-agent-iso-tests: all checks passed"
