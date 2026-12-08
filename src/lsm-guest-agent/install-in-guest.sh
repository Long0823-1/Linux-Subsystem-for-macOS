#!/bin/bash
# LSM Zero-Touch Guest Bootstrapper
# 1. Mounts Windows W:\ (F:\LSM\fs) natively at /Volumes/LSM (smb://10.0.2.2/qemu)
# 2. Creates ~/LSM symlink and auto-mount LaunchAgent (com.lsm.mount)
# 3. Compiles and registers lsm-guest-agent (rootless windows + clipboard + input)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"

echo "==> [1/3] Mounting Windows LSM Drive (W:\ <-> /Volumes/LSM)..."
sudo mkdir -p /Volumes/LSM
mount_smbfs -N //guest@10.0.2.2/qemu /Volumes/LSM 2>/dev/null || true
ln -sfn /Volumes/LSM "$HOME/LSM"

mkdir -p "$HOME/Library/LaunchAgents"
cat > "$HOME/Library/LaunchAgents/com.lsm.mount.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key><string>com.lsm.mount</string>
    <key>ProgramArguments</key>
    <array>
        <string>/bin/sh</string>
        <string>-c</string>
        <string>mkdir -p /Volumes/LSM && mount_smbfs -N //guest@10.0.2.2/qemu /Volumes/LSM</string>
    </array>
    <key>RunAtLoad</key><true/>
</dict>
</plist>
EOF
launchctl load -w "$HOME/Library/LaunchAgents/com.lsm.mount.plist" 2>/dev/null || true

echo "==> [2/3] Building lsm-guest-agent..."
clang -O2 -Wall -fobjc-arc "$SCRIPT_DIR/lsm_guest_agent.m" \
    -o /tmp/lsm-guest-agent \
    -framework Foundation -framework AppKit -framework CoreGraphics -framework ScreenCaptureKit -framework CoreMedia -framework CoreVideo -framework QuartzCore -lz -lcompression

sudo mkdir -p /usr/local/bin
sudo mv /tmp/lsm-guest-agent /usr/local/bin/lsm-guest-agent
sudo chmod +x /usr/local/bin/lsm-guest-agent

echo "==> [3/3] Registering LaunchAgent (com.lsm.guestagent)..."
cp "$SCRIPT_DIR/com.lsm.guestagent.plist" "$HOME/Library/LaunchAgents/com.lsm.guestagent.plist"
launchctl unload "$HOME/Library/LaunchAgents/com.lsm.guestagent.plist" 2>/dev/null || true
launchctl load -w "$HOME/Library/LaunchAgents/com.lsm.guestagent.plist"

echo "==> LSM Guest integration complete! Windows W:\ is live at /Volumes/LSM and ~/LSM."
