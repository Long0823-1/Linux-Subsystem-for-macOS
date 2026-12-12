#!/bin/sh
# LSM Screen Recording (kTCCServiceScreenCapture) auto-grant, run inside macOS.
#
# Why this exists (measured 2026-12-06 on the Arch guest): with SIP fully on,
# the system TCC.db cannot be written even by root, and PPPC/MDM cannot grant
# ScreenCapture. The working sequence is: install the agent bundle first so
# its code-signing identity is final, boot once with
# csr-active-config=0x02 (CSR_ALLOW_UNRESTRICTED_FS only), write the
# ScreenCapture row with the csreq compiled from the bundle's designated
# requirement, restart the agent, then restore csr-active-config=0. The
# grant persists after SIP is re-enabled. This script is the in-guest half;
# the host (provisioner / `lsm guest-agent install`) owns the csr cycle.
#
# It is safe to run at any time: under full SIP the write is denied, nothing
# changes, and it reports screen_recording_grant=needs_user so the Manager
# can fall back to the manual Privacy & Security toggle.
#
# Schema generations (detected from the access table, never from the OS
# version): Big Sur and later carry auth_value/auth_reason/auth_version;
# Catalina (10.15, the first ScreenCapture TCC) and earlier carry
# allowed/prompt_count instead and have no auth_value column, so the modern
# INSERT fails there with tcc-write-denied. The legacy form writes
# allowed=1/prompt_count=1 with the same csreq, client spellings and
# services, then restarts tccd (killall) before the agent so the grant is
# re-read. indirect_object_identifier is always written explicitly as
# 'UNUSED' when the column exists: a NULL there is ignored by tccd
# (measured on Catalina), and relying on the column default is what
# produces that NULL on schemas without the default. Before 10.15 there is
# no ScreenCapture TCC gate (the agent reports granted itself); the same
# legacy rows still grant Accessibility/PostEvent where those services
# exist, and a missing TCC.db (not created yet, or no TCC at that DB
# location) keeps reporting needs_user exactly as before.
#
#   lsm-tcc-grant.sh [--user USER] [--wait-seconds N]
#
# Exit codes: 0 granted+verified, 3 needs_user (TCC.db missing, write
# denied, or access schema matches neither generation), 4 agent
# bundle/identity problem, 2 usage.
set -u

TARGET_USER=${LSM_TCC_USER:-}
WAIT_SECONDS=0
while [ $# -gt 0 ]; do
  case "$1" in
    --user) [ $# -ge 2 ] || { echo "error: --user requires a value" >&2; exit 2; }; TARGET_USER=$2; shift 2 ;;
    --wait-seconds) [ $# -ge 2 ] || { echo "error: --wait-seconds requires a value" >&2; exit 2; }; WAIT_SECONDS=$2; shift 2 ;;
    -h|--help) echo "usage: lsm-tcc-grant.sh [--user USER] [--wait-seconds N]"; exit 0 ;;
    *) echo "error: unknown argument: $1" >&2; exit 2 ;;
  esac
done
case "$WAIT_SECONDS" in ''|*[!0-9]*) echo "error: --wait-seconds must be a number" >&2; exit 2 ;; esac
[ -n "$TARGET_USER" ] || TARGET_USER=$(id -un 2>/dev/null || true)
case "$TARGET_USER" in ''|root|loginwindow|_mbsetupuser|*[!A-Za-z0-9._-]*)
  echo "screen_recording_grant=failed reason=invalid-user"; exit 4 ;;
esac

# Overridable for tests; production defaults are the real macOS locations.
BUNDLE=${LSM_TCC_BUNDLE:-/usr/local/lib/lsm/lsm-guest-agent.app}
IDENTIFIER=${LSM_TCC_IDENTIFIER:-com.lsm.guestagent}
TCC_DB=${LSM_TCC_DB:-"/Library/Application Support/com.apple.TCC/TCC.db"}
SUDO=${LSM_TCC_SUDO-sudo}
CODESIGN=${LSM_TCC_CODESIGN:-codesign}
CSREQ=${LSM_TCC_CSREQ:-csreq}
SQLITE3=${LSM_TCC_SQLITE3:-sqlite3}
LAUNCHCTL=${LSM_TCC_LAUNCHCTL:-launchctl}
KILLALL=${LSM_TCC_KILLALL:-killall}
BACKUP_DIR=${LSM_TCC_BACKUP_DIR:-/Library/LSM}
AGENT_LABEL=com.lsm.guestagent

needs_user() {
  echo "screen_recording_grant=needs_user reason=$1"
  echo "Allow lsm-guest-agent in System Settings > Privacy & Security > Screen & System Audio Recording, or re-run the LSM guest-agent install so LSM can grant it automatically."
  exit 3
}

[ -d "$BUNDLE" ] || { echo "screen_recording_grant=failed reason=bundle-missing bundle=$BUNDLE"; exit 4; }
command -v "$CODESIGN" >/dev/null 2>&1 || { echo "screen_recording_grant=failed reason=codesign-missing"; exit 4; }
command -v "$CSREQ" >/dev/null 2>&1 || { echo "screen_recording_grant=failed reason=csreq-missing"; exit 4; }
command -v "$SQLITE3" >/dev/null 2>&1 || { echo "screen_recording_grant=failed reason=sqlite3-missing"; exit 4; }

# Identity must be final before granting: verify the bundle signature and
# that its identifier is the one TCC will key the row on.
if ! "$CODESIGN" --verify --deep --strict "$BUNDLE" >/dev/null 2>&1; then
  echo "screen_recording_grant=failed reason=bundle-signature-invalid"
  exit 4
fi
REQ=$("$CODESIGN" -d -r- "$BUNDLE" 2>/dev/null | sed -n 's/^#* *designated => //p' | head -1)
[ -n "$REQ" ] || { echo "screen_recording_grant=failed reason=no-designated-requirement"; exit 4; }
case "$REQ" in
  *"identifier \"$IDENTIFIER\""*) ;;
  *) echo "screen_recording_grant=failed reason=identifier-mismatch requirement=$REQ"; exit 4 ;;
esac
# Compile the designated requirement into the binary csreq blob TCC stores.
# Omitting csreq (the old offline path) makes the row not match the agent.
CSREQ_FILE=$(mktemp "${TMPDIR:-/tmp}/lsm-csreq.XXXXXX") || exit 4
trap 'rm -f "$CSREQ_FILE"' EXIT INT TERM
# NB: csreq -r takes a file path; the inline form needs -r=...
if ! "$CSREQ" "-r=$REQ" -b "$CSREQ_FILE" >/dev/null 2>&1 || [ ! -s "$CSREQ_FILE" ]; then
  echo "screen_recording_grant=failed reason=csreq-compile-failed requirement=$REQ"
  exit 4
fi
CSREQ_HEX=$(od -An -tx1 "$CSREQ_FILE" | tr -d ' \n')
case "$CSREQ_HEX" in ''|*[!0-9a-fA-F]*)
  echo "screen_recording_grant=failed reason=csreq-hex-invalid"; exit 4 ;;
esac

# TCC.db is created by macOS after first login; at offline-provisioning time
# it does not exist yet, which is why the grant happens here, after boot.
waited=0
while [ ! -f "$TCC_DB" ]; do
  if [ "$waited" -ge "$WAIT_SECONDS" ]; then needs_user tcc-db-missing; fi
  sleep 2; waited=$((waited + 2))
done

run_root() { if [ -n "$SUDO" ]; then "$SUDO" "$@"; else "$@"; fi; }

# One pre-grant backup of the system TCC database (root-only), kept beside
# LSM's other guest state. Best effort: under full SIP the copy is denied
# and the write below will be denied too, leaving the database untouched.
if [ ! -e "$BACKUP_DIR/TCC.db.pre-lsm-grant" ]; then
  run_root mkdir -p "$BACKUP_DIR" >/dev/null 2>&1 || true
  if run_root cp "$TCC_DB" "$BACKUP_DIR/TCC.db.pre-lsm-grant" >/dev/null 2>&1; then
    run_root chmod 600 "$BACKUP_DIR/TCC.db.pre-lsm-grant" >/dev/null 2>&1 || true
  fi
fi

NOW=$(date +%s)

# Detect the access-table schema generation. A read failure here is the
# same full-SIP denial the write below would hit, so it keeps the
# tcc-write-denied/needs_user contract; a readable database whose access
# table matches neither generation is left untouched as needs_user too.
COLUMNS=$(run_root "$SQLITE3" "$TCC_DB" "PRAGMA table_info(access);" 2>/dev/null) \
  || needs_user tcc-write-denied
COLUMN_NAMES=" $(printf '%s\n' "$COLUMNS" | cut -d'|' -f2 | tr '\n' ' ')"
has_column() { case "$COLUMN_NAMES" in *" $1 "*) return 0 ;; *) return 1 ;; esac; }
for required in service client client_type csreq; do
  has_column "$required" || needs_user tcc-schema-unsupported
done

# Grant columns/values and the matching verify column, per generation.
# Optional columns (auth_reason/auth_version, prompt_count, flags,
# last_modified, indirect_object_identifier) are only written when the
# table actually has them, so older allowed-era tables without them keep
# working instead of failing the whole transaction.
GRANT_COLUMNS="service,client,client_type"
GRANT_SUFFIX=""
UPDATE_SET="csreq=excluded.csreq"
if has_column auth_value; then
  SCHEMA=modern; VERIFY_COLUMN=auth_value; VERIFY_VALUE=2
  GRANT_COLUMNS="$GRANT_COLUMNS,auth_value"; GRANT_SUFFIX="$GRANT_SUFFIX,2"
  UPDATE_SET="auth_value=2,$UPDATE_SET"
  if has_column auth_reason; then
    GRANT_COLUMNS="$GRANT_COLUMNS,auth_reason"; GRANT_SUFFIX="$GRANT_SUFFIX,4"
    UPDATE_SET="$UPDATE_SET,auth_reason=4"
  fi
  if has_column auth_version; then
    GRANT_COLUMNS="$GRANT_COLUMNS,auth_version"; GRANT_SUFFIX="$GRANT_SUFFIX,1"
    UPDATE_SET="$UPDATE_SET,auth_version=1"
  fi
elif has_column allowed; then
  SCHEMA=legacy; VERIFY_COLUMN=allowed; VERIFY_VALUE=1
  GRANT_COLUMNS="$GRANT_COLUMNS,allowed"; GRANT_SUFFIX="$GRANT_SUFFIX,1"
  UPDATE_SET="allowed=1,$UPDATE_SET"
  if has_column prompt_count; then
    GRANT_COLUMNS="$GRANT_COLUMNS,prompt_count"; GRANT_SUFFIX="$GRANT_SUFFIX,1"
    UPDATE_SET="$UPDATE_SET,prompt_count=1"
  fi
else
  needs_user tcc-schema-unsupported
fi
GRANT_COLUMNS="$GRANT_COLUMNS,csreq"; GRANT_SUFFIX="$GRANT_SUFFIX,X'$CSREQ_HEX'"
if has_column flags; then
  GRANT_COLUMNS="$GRANT_COLUMNS,flags"; GRANT_SUFFIX="$GRANT_SUFFIX,0"
  UPDATE_SET="$UPDATE_SET,flags=0"
fi
if has_column last_modified; then
  GRANT_COLUMNS="$GRANT_COLUMNS,last_modified"; GRANT_SUFFIX="$GRANT_SUFFIX,$NOW"
  UPDATE_SET="$UPDATE_SET,last_modified=$NOW"
fi
CONFLICT_TARGET="service,client,client_type"
VERIFY_INDIRECT=""
if has_column indirect_object_identifier; then
  # Explicit 'UNUSED', never NULL/default: tccd ignores NULL rows.
  GRANT_COLUMNS="$GRANT_COLUMNS,indirect_object_identifier"
  GRANT_SUFFIX="$GRANT_SUFFIX,'UNUSED'"
  CONFLICT_TARGET="$CONFLICT_TARGET,indirect_object_identifier"
  VERIFY_INDIRECT=" AND indirect_object_identifier='UNUSED'"
fi

# Grant every client spelling of the same signed bundle: the bundle id
# (client_type 0, what TCC uses for a bundled app) and the executable paths
# launchd/symlink launches resolve to (client_type 1). All rows carry the
# same csreq, so they only ever match this exact designated requirement.
SQL="BEGIN IMMEDIATE;"
# ScreenCapture for rootless frames; Accessibility for CGEvent input
# injection (without it macOS shows an Accessibility prompt and host
# keyboard/mouse never reach the guest app).
for service in kTCCServiceScreenCapture kTCCServiceAccessibility kTCCServicePostEvent; do
for client in "$IDENTIFIER|0" \
              "$BUNDLE/Contents/MacOS/lsm-guest-agent|1" \
              "/usr/local/bin/lsm-guest-agent|1"; do
  c=${client%|*}; t=${client#*|}
  SQL="$SQL INSERT INTO access ($GRANT_COLUMNS)
    VALUES ('$service','$c',$t$GRANT_SUFFIX)
    ON CONFLICT($CONFLICT_TARGET) DO UPDATE SET $UPDATE_SET;"
done
done
SQL="$SQL COMMIT;"
if ! run_root "$SQLITE3" "$TCC_DB" "$SQL" >/dev/null 2>&1; then
  needs_user tcc-write-denied
fi

# Verify the row we just wrote (also proves the database was readable,
# i.e. this boot really had filesystem protections relaxed or Recovery).
VALUE=$(run_root "$SQLITE3" "$TCC_DB" \
  "SELECT $VERIFY_COLUMN FROM access WHERE service='kTCCServiceScreenCapture' AND client='$IDENTIFIER' AND client_type=0$VERIFY_INDIRECT;" \
  2>/dev/null || true)
[ "$VALUE" = "$VERIFY_VALUE" ] || needs_user tcc-verify-failed

# Legacy tccd caches the old decision until restarted (measured on
# Catalina: grant only took effect after killall tccd + agent restart).
# Modern tccd picks the row up on agent restart, so leave it alone there.
if [ "$SCHEMA" = legacy ]; then
  run_root "$KILLALL" tccd >/dev/null 2>&1 || true
fi

# Restart the agent so it re-reads the grant; the host then sees
# screen_recording=granted in the agent stats.
TARGET_UID=$(id -u "$TARGET_USER" 2>/dev/null || true)
if [ -n "$TARGET_UID" ]; then
  "$LAUNCHCTL" kickstart -k "gui/$TARGET_UID/$AGENT_LABEL" >/dev/null 2>&1 || \
    "$LAUNCHCTL" bootout "gui/$TARGET_UID/$AGENT_LABEL" >/dev/null 2>&1 || true
fi
echo "screen_recording_grant=granted client=$IDENTIFIER requirement=$REQ"
exit 0
