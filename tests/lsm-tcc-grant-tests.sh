#!/bin/sh
# lsm-tcc-grant.sh: csreq-carrying ScreenCapture row create/update,
# idempotency, missing-DB and identity-mismatch fallbacks. Uses a real
# sqlite3 TCC.db fixture with mocked codesign/csreq/launchctl.
set -eu
SCRIPT=${1:?usage: lsm-tcc-grant-tests.sh <lsm-tcc-grant.sh>}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }
command -v sqlite3 >/dev/null 2>&1 || { echo "sqlite3 missing; skipping"; exit 0; }

mkdir -p "$TMP/bin" "$TMP/bundle.app/Contents/MacOS" "$TMP/backup"
cat > "$TMP/bin/codesign" <<'EOF'
#!/bin/sh
case "$*" in
  *--verify*) exit 0 ;;
  *"-d -r-"*)
    if [ "${MOCK_IDENTITY:-ok}" = mismatch ]; then
      echo '# designated => identifier "com.example.other" and cdhash H"00"'
    else
      echo '# designated => identifier "com.lsm.guestagent" and cdhash H"abcd"'
    fi ;;
  *) exit 1 ;;
esac
EOF
cat > "$TMP/bin/csreq" <<'EOF'
#!/bin/sh
# csreq -r <requirement> -b <file>: write a known blob.
out=""
while [ $# -gt 0 ]; do case "$1" in -b) out=$2; shift 2 ;; *) shift ;; esac; done
[ -n "$out" ] || exit 1
printf '\001\002\003\004' > "$out"
EOF
cat > "$TMP/bin/launchctl" <<'EOF'
#!/bin/sh
echo "launchctl $*" >> "$MOCK_LOG"
exit 0
EOF
cat > "$TMP/bin/id" <<'EOF'
#!/bin/sh
case "$*" in "-u alice") echo 501 ;; "-un") echo alice ;; *) exit 1 ;; esac
EOF
chmod +x "$TMP/bin/"*
export MOCK_LOG="$TMP/calls.log"; : > "$MOCK_LOG"

DB="$TMP/TCC.db"
sqlite3 "$DB" "CREATE TABLE access (service TEXT, client TEXT, client_type INTEGER,
  auth_value INTEGER, auth_reason INTEGER, auth_version INTEGER, csreq BLOB,
  flags INTEGER, last_modified INTEGER,
  indirect_object_identifier TEXT NOT NULL DEFAULT 'UNUSED',
  PRIMARY KEY (service, client, client_type, indirect_object_identifier));
  INSERT INTO access (service,client,client_type,auth_value,auth_reason,auth_version,csreq,flags,last_modified)
  VALUES ('kTCCServiceScreenCapture','com.lsm.guestagent',0,0,4,1,X'FF',0,1);"

run_grant() {
  LSM_TCC_BUNDLE="$TMP/bundle.app" LSM_TCC_DB="$DB" LSM_TCC_SUDO= \
  LSM_TCC_CODESIGN="$TMP/bin/codesign" LSM_TCC_CSREQ="$TMP/bin/csreq" \
  LSM_TCC_LAUNCHCTL="$TMP/bin/launchctl" LSM_TCC_BACKUP_DIR="$TMP/backup" \
  PATH="$TMP/bin:$PATH" sh "$SCRIPT" --user alice
}

out=$(run_grant)
echo "$out" | grep -q 'screen_recording_grant=granted' || fail "grant output: $out"
[ "$(sqlite3 "$DB" "SELECT auth_value FROM access WHERE service='kTCCServiceScreenCapture' AND client='com.lsm.guestagent' AND client_type=0;")" = 2 ] \
  || fail "bundle-id row not granted"
[ "$(sqlite3 "$DB" "SELECT hex(csreq) FROM access WHERE service='kTCCServiceScreenCapture' AND client='com.lsm.guestagent' AND client_type=0;")" = 01020304 ] \
  || fail "csreq blob not stored"
[ "$(sqlite3 "$DB" "SELECT count(*) FROM access WHERE service='kTCCServiceScreenCapture' AND auth_value=2;")" = 3 ] \
  || fail "expected bundle-id + bundle-path + symlink-path rows"
[ "$(sqlite3 "$DB" "SELECT count(*) FROM access WHERE service='kTCCServiceAccessibility' AND auth_value=2;")" = 3 ] \
  || fail "expected accessibility rows for input injection"
[ -f "$TMP/backup/TCC.db.pre-lsm-grant" ] || fail "pre-grant TCC backup missing"
grep -q 'kickstart' "$MOCK_LOG" || fail "agent not restarted after grant"

# Idempotent re-run (update path) keeps exactly the same rows.
out=$(run_grant)
echo "$out" | grep -q 'screen_recording_grant=granted' || fail "re-grant output: $out"
[ "$(sqlite3 "$DB" "SELECT count(*) FROM access;")" = 9 ] || fail "re-grant duplicated rows"

# Missing TCC.db (offline stage): needs_user, exit 3, nothing created.
DB="$TMP/missing/TCC.db"
if out=$(run_grant 2>&1); then fail "missing DB unexpectedly succeeded"; fi
echo "$out" | grep -q 'screen_recording_grant=needs_user reason=tcc-db-missing' \
  || fail "missing DB output: $out"
[ ! -e "$DB" ] || fail "missing DB was created"

# Identity mismatch: refuse to grant a different bundle.
DB="$TMP/TCC.db"
if out=$(MOCK_IDENTITY=mismatch run_grant 2>&1); then fail "mismatch unexpectedly succeeded"; fi
echo "$out" | grep -q 'reason=identifier-mismatch' || fail "mismatch output: $out"

echo "lsm-tcc-grant-tests: all checks passed"
