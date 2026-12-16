#!/bin/sh
# lsm-arm64-fixer: make arm64-only .app bundles openable from Finder /
# LaunchServices on GoldenGate.
#
# GoldenGate translates arm64 code (HaoExec), and direct exec of an
# arm64-only app works. LaunchServices, however, inspects the bundle's
# main executable architecture before launching and refuses arm64-only
# bundles on this x86_64 guest: "The application cannot be opened
# because it has an incorrect executable format."
#
# Fix per app: move the real arm64 executable to "<name>.lsm-arm64"
# inside Contents/MacOS and install the tiny x86_64 lsm-arm64-launcher
# stub under the original name. LaunchServices accepts the bundle; the
# stub execs the arm64 sibling with the original argv/environment.
# The sibling and bundle are re-signed ad-hoc without entitlements
# and quarantine is cleared: the renamed sibling's original signature
# no longer validates (Info.plist binding), and HaoExec refuses ad-hoc
# signatures that claim entitlements it cannot grant (measured with
# OBS Studio). Entitlement-dependent features (sandbox container,
# app groups, system extensions) therefore do not carry over; the
# app itself launches. Apps that later update to a universal build
# get their stale .lsm-arm64 sibling removed again.
#
# Only runs where arm64 translation exists (/usr/libexec/hao, i.e.
# GoldenGate); on a plain x86_64 macOS (Tahoe) wrapping would break
# apps that cannot run anyway, so it is a no-op there.
# LSM_ARM64_FIXER_FORCE=1 overrides the check (tests).
#
# Usage: lsm-arm64-fixer.sh [--check] [dir ...]
#   default dirs: /Applications ~/Applications
#   --check: report arm64-only apps without modifying them.
# Env: LSM_ARM64_LAUNCHER (launcher path; default: next to this script,
#      then ~/.local/share/lsm/guest-agent/lsm-arm64-launcher)
set -u

CHECK=0
[ "${1:-}" = "--check" ] && { CHECK=1; shift; }

if [ "${LSM_ARM64_FIXER_FORCE:-}" != "1" ] && [ ! -x /usr/libexec/hao ]; then
  exit 0
fi

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
LAUNCHER=${LSM_ARM64_LAUNCHER:-}
if [ -z "$LAUNCHER" ]; then
  for c in "$SCRIPT_DIR/lsm-arm64-launcher" \
           "$HOME/.local/share/lsm/guest-agent/lsm-arm64-launcher" \
           /usr/local/lib/lsm/lsm-arm64-launcher; do
    [ -f "$c" ] && { LAUNCHER=$c; break; }
  done
fi

LOG=${LSM_ARM64_FIXER_LOG:-"$HOME/Library/Logs/lsm-arm64-fixer.log"}
log() {
  msg="$(date '+%Y-%m-%d %H:%M:%S') $*"
  echo "$msg"
  mkdir -p "$(dirname "$LOG")" 2>/dev/null && echo "$msg" >> "$LOG" 2>/dev/null
  return 0
}

# Print the architecture set of a Mach-O file as space-separated words
# (x86_64 arm64 i386 arm), or nothing if it is not Mach-O.
# Parsed from the header with od; no developer tools required.
macho_archs() {
  hex=$(od -An -v -tx1 -N 4096 "$1" 2>/dev/null | tr -d ' \n')
  [ -n "$hex" ] || return 0
  magic=$(printf '%s' "$hex" | cut -c1-8)
  archs=""
  add_cpu() { # big-endian cputype hex, e.g. 01000007
    case "$1" in
      01000007) archs="$archs x86_64" ;;
      0100000c) archs="$archs arm64" ;;
      00000007) archs="$archs i386" ;;
      0000000c) archs="$archs arm" ;;
    esac
  }
  case "$magic" in
    cafebabe|cafebabf) # fat / fat64, big-endian header
      n=$(printf '%s' "$hex" | cut -c9-16)
      n=$((0x$n))
      [ "$n" -gt 32 ] && n=32
      i=0
      while [ "$i" -lt "$n" ]; do
        if [ "$magic" = cafebabf ]; then
          off=$((16 + i * 64))   # 8-byte header + 32-byte entries, in hex chars
        else
          off=$((16 + i * 40))   # 8-byte header + 20-byte entries
        fi
        add_cpu "$(printf '%s' "$hex" | cut -c$((off + 1))-$((off + 8)))"
        i=$((i + 1))
      done
      ;;
    cffaedfe|cefaedfe) # thin, little-endian: cputype bytes reversed
      b=$(printf '%s' "$hex" | cut -c9-16)
      add_cpu "$(printf '%s' "$b" | cut -c7-8)$(printf '%s' "$b" | cut -c5-6)$(printf '%s' "$b" | cut -c3-4)$(printf '%s' "$b" | cut -c1-2)"
      ;;
    feedfacf|feedface) # thin, big-endian
      add_cpu "$(printf '%s' "$hex" | cut -c9-16)"
      ;;
  esac
  printf '%s\n' "$archs"
}

has() { case " $1 " in *" $2 "*) return 0 ;; *) return 1 ;; esac; }

LSREGISTER=/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister

fix_app() {
  app=$1
  case "$app" in /System/*) return 0 ;; esac
  plist="$app/Contents/Info.plist"
  [ -f "$plist" ] || return 0
  exe_name=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$plist" 2>/dev/null)
  [ -n "$exe_name" ] || exe_name=$(basename "$app" .app)
  exe="$app/Contents/MacOS/$exe_name"
  [ -f "$exe" ] || return 0
  archs=$(macho_archs "$exe")
  [ -n "$archs" ] || return 0
  sibling="$exe.lsm-arm64"

  if has "$archs" x86_64; then
    # Native/universal main executable. If a stale sibling from an
    # earlier arm64-only build remains and the main executable is not
    # our launcher, the app updated: drop the stale sibling.
    if [ -f "$sibling" ] && ! grep -a -q 'LSM-ARM64-LAUNCHER' "$exe" 2>/dev/null; then
      if [ "$CHECK" = 1 ]; then
        log "stale-sibling: $app"
      elif rm -f "$sibling" 2>/dev/null; then
        log "removed stale .lsm-arm64 sibling: $app"
      fi
    fi
    return 0
  fi
  has "$archs" arm64 || return 0

  # arm64-only bundle: LaunchServices will refuse it.
  if [ "$CHECK" = 1 ]; then
    log "arm64-only: $app"
    return 0
  fi
  if [ -z "$LAUNCHER" ] || [ ! -f "$LAUNCHER" ]; then
    log "skip (launcher not found): $app"
    return 0
  fi
  if [ ! -w "$app/Contents/MacOS" ]; then
    log "skip (not writable): $app"
    return 0
  fi

  # Swap: real arm64 binary to the sibling, launcher stub in its place.
  # A pre-existing sibling here is from an older arm64-only build of
  # the same app (an update replaced the launcher with a fresh arm64
  # binary); replace it.
  if ! mv -f "$exe" "$sibling" 2>/dev/null; then
    log "skip (cannot move executable): $app"
    return 0
  fi
  if ! cp "$LAUNCHER" "$exe" 2>/dev/null; then
    mv -f "$sibling" "$exe" 2>/dev/null
    log "skip (cannot install launcher, rolled back): $app"
    return 0
  fi
  chmod 755 "$exe" "$sibling" 2>/dev/null

  # The bundle seal no longer matches; clear quarantine so Gatekeeper
  # does not report the app as damaged, then re-sign ad-hoc. The
  # sibling must be signed first (its original signature is invalid
  # under the new name), then the bundle seal over it. No
  # entitlements: HaoExec refuses ad-hoc entitlement claims.
  xattr -dr com.apple.quarantine "$app" 2>/dev/null
  signed=0
  if codesign --force --sign - "$sibling" 2>/dev/null &&
     codesign --force --sign - "$app" 2>/dev/null; then
    signed=1
  fi
  if [ "$signed" = 0 ]; then
    # Roll back rather than leave a bundle that cannot launch at all.
    mv -f "$sibling" "$exe" 2>/dev/null
    log "skip (ad-hoc sign failed, rolled back): $app"
    return 0
  fi

  touch "$app" 2>/dev/null
  [ -x "$LSREGISTER" ] && "$LSREGISTER" -f "$app" >/dev/null 2>&1
  log "wrapped arm64-only app: $app"
}

scan_dir() {
  [ -d "$1" ] || return 0
  # App names with spaces are handled by the newline-separated find.
  find "$1" -maxdepth 2 -name '*.app' -type d 2>/dev/null |
  while IFS= read -r app; do
    fix_app "$app"
  done
}

if [ "$#" -gt 0 ]; then
  for dir in "$@"; do scan_dir "$dir"; done
else
  scan_dir /Applications
  scan_dir "$HOME/Applications"
fi
exit 0
