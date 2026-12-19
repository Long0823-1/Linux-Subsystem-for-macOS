#!/bin/sh
# install-arm64-preparer.sh: install the arm64 preparer (root
# LaunchDaemon) + watcher files + hao-embed toolchain in a running
# GoldenGate guest. Run with sudo. Idempotent. No-op without
# /usr/libexec/hao (Tahoe).
#
#   sudo sh install-arm64-preparer.sh <dir-with-payload-files>
# Payload files: lsm-arm64-preparer.py lsm-arm64-watcher.py
# lsm_arm64_common.py lsm-arm64-fixer.sh lsm-arm64-launcher
# [hao-embed-toolchain.tar.gz]
set -eu
SRC=${1:?payload dir}
if [ ! -x /usr/libexec/hao ]; then
  echo "arm64_preparer=skipped-no-hao"
  exit 0
fi
LIB=/usr/local/lib/lsm
STATE="/Library/Application Support/LSM"
for d in "$LIB" "$STATE"; do
  if [ -L "$d" ]; then echo "refusing symlinked install dir: $d" >&2; exit 1; fi
done
mkdir -p "$LIB" "$STATE/requests" "$STATE/results" "$STATE/arm64-originals"
for f in lsm-arm64-preparer.py lsm-arm64-watcher.py lsm_arm64_common.py \
         lsm-arm64-launcher; do
  [ -f "$SRC/$f" ] && cp "$SRC/$f" "$LIB/$f"
done
chmod 755 "$LIB/lsm-arm64-preparer.py" "$LIB/lsm-arm64-watcher.py" \
          "$LIB/lsm-arm64-launcher" 2>/dev/null || true
chmod 644 "$LIB/lsm_arm64_common.py" 2>/dev/null || true

if [ -f "$SRC/hao-embed-toolchain.tar.gz" ]; then
  rm -rf "$LIB/hao-embed.new"
  mkdir -p "$LIB/hao-embed.new"
  tar --no-same-owner -xzf "$SRC/hao-embed-toolchain.tar.gz" -C "$LIB/hao-embed.new"
  # Tarball may wrap everything in one top directory.
  if [ ! -f "$LIB/hao-embed.new/toolchain.json" ]; then
    inner=$(find "$LIB/hao-embed.new" -maxdepth 2 -name toolchain.json | head -1)
    if [ -n "$inner" ]; then
      mv "$(dirname "$inner")" "$LIB/hao-embed.tmp"
      rm -rf "$LIB/hao-embed.new"
      mv "$LIB/hao-embed.tmp" "$LIB/hao-embed.new"
    fi
  fi
  # ARM-built toolchain ships python.tar.gz; unpack it so
  # python/bin/python3 exists (LSM fetch output already has it).
  if [ -f "$LIB/hao-embed.new/python.tar.gz" ] && \
     [ ! -x "$LIB/hao-embed.new/python/bin/python3" ]; then
    mkdir -p "$LIB/hao-embed.new/python"
    tar --no-same-owner -xzf "$LIB/hao-embed.new/python.tar.gz" \
        -C "$LIB/hao-embed.new/python" --strip-components=1
    rm -f "$LIB/hao-embed.new/python.tar.gz"
  fi
  rm -rf "$LIB/hao-embed.old"
  [ -d "$LIB/hao-embed" ] && mv "$LIB/hao-embed" "$LIB/hao-embed.old"
  mv "$LIB/hao-embed.new" "$LIB/hao-embed"
  rm -rf "$LIB/hao-embed.old"
  echo "hao_embed_toolchain=installed"
else
  echo "hao_embed_toolchain=missing (preparer will hold entitlement apps)"
fi
chown -R 0:0 "$LIB" "$STATE" 2>/dev/null || true
# Root daemon executes this tree: nothing group/other-writable, no set-ID.
chmod -R go-w "$LIB" 2>/dev/null || true
find "$LIB" -perm -6000 -exec chmod a-s {} + 2>/dev/null || true
chmod 755 "$STATE" "$STATE/results"
chmod 1777 "$STATE/requests"
chmod 700 "$STATE/arm64-originals"

if [ -x "$LIB/hao-embed/python/bin/python3" ]; then
  cat > /Library/LaunchDaemons/com.lsm.arm64-preparer.plist <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>Label</key><string>com.lsm.arm64-preparer</string>
  <key>ProgramArguments</key><array>
    <string>/usr/local/lib/lsm/hao-embed/python/bin/python3</string>
    <string>/usr/local/lib/lsm/lsm-arm64-preparer.py</string>
    <string>serve</string>
  </array>
  <key>RunAtLoad</key><true/>
  <!-- Poll the request queue. WatchPaths can miss events and changes
       to the directory's permissions can repeatedly trigger it. -->
  <key>StartInterval</key><integer>30</integer>
  <key>ThrottleInterval</key><integer>5</integer>
  <key>StandardOutPath</key><string>/var/log/lsm-arm64-preparer.log</string>
  <key>StandardErrorPath</key><string>/var/log/lsm-arm64-preparer.log</string>
</dict></plist>
EOF
  chown 0:0 /Library/LaunchDaemons/com.lsm.arm64-preparer.plist
  chmod 644 /Library/LaunchDaemons/com.lsm.arm64-preparer.plist
  launchctl bootout system/com.lsm.arm64-preparer 2>/dev/null || true
  launchctl bootstrap system /Library/LaunchDaemons/com.lsm.arm64-preparer.plist \
    2>/dev/null || launchctl load -w /Library/LaunchDaemons/com.lsm.arm64-preparer.plist \
    2>/dev/null || true
  echo "arm64_preparer=installed"
else
  echo "arm64_preparer=held-no-toolchain-python"
fi
