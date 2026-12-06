#!/bin/sh
# Install the WSM guest agent inside macOS for the Linux host.
# Run after Setup Assistant, as the account that will use macOS apps.
# sudo prompts in this terminal; no password is stored by WSM.
set -eu
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)

echo "==> Building wsm-guest-agent..."
clang -O2 -Wall -fobjc-arc "$SCRIPT_DIR/wsm_guest_agent.m" \
  -o /tmp/wsm-guest-agent \
  -framework Foundation -framework AppKit -framework CoreGraphics

echo "==> Installing /usr/local/bin/wsm-guest-agent (sudo prompt follows)..."
sudo mkdir -p /usr/local/bin
sudo mv /tmp/wsm-guest-agent /usr/local/bin/wsm-guest-agent
sudo chmod +x /usr/local/bin/wsm-guest-agent

echo "==> Registering LaunchAgent com.wsm.guestagent..."
mkdir -p "$HOME/Library/LaunchAgents"
cp "$SCRIPT_DIR/com.wsm.guestagent.plist" \
  "$HOME/Library/LaunchAgents/com.wsm.guestagent.plist"
launchctl bootout "gui/$(id -u)/com.wsm.guestagent" >/dev/null 2>&1 || true
launchctl bootstrap "gui/$(id -u)" \
  "$HOME/Library/LaunchAgents/com.wsm.guestagent.plist" 2>/dev/null || \
  launchctl load -w "$HOME/Library/LaunchAgents/com.wsm.guestagent.plist"

if [ -f "$SCRIPT_DIR/wsm-session-policy.sh" ]; then
  mkdir -p "$HOME/.local/share/wsm"
  cp "$SCRIPT_DIR/wsm-session-policy.sh" "$HOME/.local/share/wsm/"
  chmod +x "$HOME/.local/share/wsm/wsm-session-policy.sh"
fi

echo "==> Guest agent installed. It listens on TCP 4445 for the Linux host."
echo "    Rootless window capture may require Screen Recording permission"
echo "    for wsm-guest-agent in System Settings > Privacy & Security."
echo "    Auto-login/keep-awake: sh ~/.local/share/wsm/wsm-session-policy.sh enable"
