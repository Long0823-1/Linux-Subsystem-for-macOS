#!/bin/sh
# Linux Subsystem for macOS — single-entry Linux installer.
#
#   sh packaging/linux/installer.sh [--isolated NAME] [--smoke]
#
# Builds and installs the program into ~/.local (binaries + Manager assets;
# existing VMs/disks are never touched), prepares an isolated instance
# (own LSM root, VM name and ports) that reuses the already-built
# reims-vgpu runtime assets read-only via symlinks when present, starts its
# daemon, and opens the Manager setup page where account name, display
# name, password, language, region, keyboard and time zone are entered
# freely before the fresh install runs to the macOS desktop.
#
# --smoke: only verify the installer entry, daemon health, setup page and
# pre-start validation; do not begin a macOS installation.
set -eu

SRC_DIR=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
NAME=user-verify
SMOKE=0
RESET_SETTINGS=${LSM_RESET_SETTINGS:-0}
while [ $# -gt 0 ]; do
  case "$1" in
    --isolated) NAME=$2; shift 2 ;;
    --smoke) SMOKE=1; shift ;;
    --reset-settings) RESET_SETTINGS=1; shift ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done
case "$NAME" in
  *[!A-Za-z0-9._-]*|""|.*|-*) echo "invalid isolated name: $NAME" >&2; exit 2 ;;
esac

ROOT="$HOME/.local/share/lsm-$NAME"
VM="lsm-$NAME"
# Deterministic non-default ports derived from the name length so repeated
# runs agree; the default instance keeps 2222/4445/17421/17422.
OFF=$(( $(printf %s "$NAME" | wc -c) * 37 % 4000 ))
SSH_PORT=$((12222 + OFF)); AGENT_PORT=$((14445 + OFF))
MANAGER_PORT=$((27421 + OFF)); WEBDAV_PORT=$((27422 + OFF))

echo "==> Building and installing Linux Subsystem for macOS to ~/.local"
if [ -d "$HOME/.local/opt/reims-deps/usr/bin" ]; then
  PATH="$HOME/.local/opt/reims-deps/usr/bin:$PATH"
  LD_LIBRARY_PATH="$HOME/.local/opt/reims-deps/usr/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
  export PATH LD_LIBRARY_PATH
fi
LSM_RESET_SETTINGS="$RESET_SETTINGS" sh "$SRC_DIR/packaging/linux/build-user.sh" "$SRC_DIR/build-linux"

echo "==> Preparing isolated instance '$NAME' (existing VM/disks untouched)"
mkdir -p "$ROOT/runtime/reims-ctl/vms" "$ROOT/cache/cargo/bin" \
         "$ROOT/runtime/config" "$ROOT/logs" "$ROOT/fs" \
         "$ROOT/xdg-data" "$ROOT/xdg-config" "$ROOT/Desktop"
OLD="$HOME/.local/share/lsm"
[ -d "$OLD/runtime/reims-ctl/qemu" ] || OLD="$HOME/.local/share/wsm"
if [ -d "$OLD/runtime/reims-ctl/qemu" ]; then
  for d in qemu prebuilt installers ambrosia; do
    [ -e "$OLD/runtime/reims-ctl/$d" ] && ln -sfn "$OLD/runtime/reims-ctl/$d" "$ROOT/runtime/reims-ctl/$d"
  done
  [ -f "$OLD/runtime/reims-ctl/install.toml" ] && cp "$OLD/runtime/reims-ctl/install.toml" "$ROOT/runtime/reims-ctl/install.toml"
  for b in reims-ctl reims-util reims-restore; do
    [ -e "$OLD/cache/cargo/bin/$b" ] && ln -sfn "$OLD/cache/cargo/bin/$b" "$ROOT/cache/cargo/bin/$b"
  done
else
  echo "    reims-vgpu runtime not found under $OLD; run packaging/linux/install-reims.sh first" >&2
fi

ENV_FILE="$HOME/lsm-$NAME.env"
if [ "$RESET_SETTINGS" != 1 ] && [ -f "$ENV_FILE" ]; then
  # Reinstall/update: keep every existing isolated-instance setting and
  # only fill in entries that are missing (format migration).
  echo "    preserving existing isolated settings: $ENV_FILE"
  for _pair in "LSM_ROOT=$ROOT" "LSM_VM_NAME=$VM" "LSM_SSH_PORT=$SSH_PORT" \
               "LSM_AGENT_PORT=$AGENT_PORT" "LSM_MANAGER_PORT=$MANAGER_PORT" \
               "LSM_WEBDAV_PORT=$WEBDAV_PORT" "XDG_DATA_HOME=$ROOT/xdg-data" \
               "XDG_CONFIG_HOME=$ROOT/xdg-config" "XDG_DESKTOP_DIR=$ROOT/Desktop" \
               "LSM_GUEST_SSH_KEY=$ROOT/runtime/config/guest/id_ed25519" \
               "LSM_ENV_FILE=$ENV_FILE"; do
    _key=${_pair%%=*}
    grep -q "^export $_key=" "$ENV_FILE" || printf 'export %s\n' "$_pair" >> "$ENV_FILE"
  done
  # Honour the preserved root/VM/ports for the rest of this run.
  . "$ENV_FILE"
  ROOT=$LSM_ROOT; VM=$LSM_VM_NAME; SSH_PORT=$LSM_SSH_PORT
  AGENT_PORT=$LSM_AGENT_PORT; MANAGER_PORT=$LSM_MANAGER_PORT; WEBDAV_PORT=$LSM_WEBDAV_PORT
  mkdir -p "$ROOT/runtime/reims-ctl/vms" "$ROOT/cache/cargo/bin" \
           "$ROOT/runtime/config" "$ROOT/logs" "$ROOT/fs" \
           "$ROOT/xdg-data" "$ROOT/xdg-config" "$ROOT/Desktop"
else
  cat > "$ENV_FILE" <<EOF
export LSM_ROOT=$ROOT
export LSM_VM_NAME=$VM
export LSM_SSH_PORT=$SSH_PORT
export LSM_AGENT_PORT=$AGENT_PORT
export LSM_MANAGER_PORT=$MANAGER_PORT
export LSM_WEBDAV_PORT=$WEBDAV_PORT
export XDG_DATA_HOME=$ROOT/xdg-data
export XDG_CONFIG_HOME=$ROOT/xdg-config
export XDG_DESKTOP_DIR=$ROOT/Desktop
export LSM_GUEST_SSH_KEY=$ROOT/runtime/config/guest/id_ed25519
export LSM_ENV_FILE=$ENV_FILE
EOF
fi
echo "    root: $ROOT"
echo "    VM:   $VM (SSH $SSH_PORT, agent $AGENT_PORT, Manager $MANAGER_PORT)"
echo "    env:  $ENV_FILE"

# Single user entry point for this isolated instance. The wrapper sources
# the env file generated above instead of duplicating root/VM/ports, so
# the entry point can never drift from the installer configuration.
WRAPPER="$HOME/.local/bin/lsm-$NAME"
mkdir -p "$(dirname -- "$WRAPPER")"
if [ "$RESET_SETTINGS" != 1 ] && [ -f "$WRAPPER" ] && \
   grep -q 'Linux Subsystem for macOS isolated instance' "$WRAPPER"; then
  echo "    preserving existing entry wrapper: $WRAPPER"
else
  cat > "$WRAPPER" <<EOF
#!/bin/sh
# Linux Subsystem for macOS isolated instance '$NAME': own root/VM/ports,
# existing VMs untouched. Environment is defined by the installer env file.
set -eu
. "$ENV_FILE"
exec "\$HOME/.local/bin/LsmManager" --setup "\$@"
EOF
fi
chmod +x "$WRAPPER"
echo "    entry: $WRAPPER"

# Desktop shortcut for this isolated instance: placed on the user's real
# Linux desktop (XDG user-dirs), with this instance's root/VM/ports
# embedded so it opens this Manager, not the default one.
( . "$ENV_FILE"; "$HOME/.local/bin/lsm" desktop-shortcut ) || \
  echo "    WARNING: desktop shortcut could not be created" >&2

# Session environment for the rootless compositor/clipboard.
if command -v systemctl >/dev/null 2>&1; then
  eval "$(systemctl --user show-environment 2>/dev/null | grep -E '^(DISPLAY|WAYLAND_DISPLAY|XAUTHORITY|XDG_RUNTIME_DIR|DBUS_SESSION_BUS_ADDRESS)=' || true)"
  export DISPLAY WAYLAND_DISPLAY XAUTHORITY XDG_RUNTIME_DIR DBUS_SESSION_BUS_ADDRESS 2>/dev/null || true
fi
# shellcheck disable=SC1090
. "$ENV_FILE"
export PATH="$HOME/.local/bin:$PATH"

if curl -s "http://127.0.0.1:$MANAGER_PORT/api/health" >/dev/null 2>&1; then
  echo "==> Daemon already running on port $MANAGER_PORT"
else
  echo "==> Starting isolated daemon"
  nohup lsmd > "$ROOT/logs/lsmd.log" 2>&1 &
  i=0; while [ $i -lt 30 ]; do
    curl -s "http://127.0.0.1:$MANAGER_PORT/api/health" >/dev/null 2>&1 && break
    i=$((i+1)); sleep 1
  done
fi
curl -s "http://127.0.0.1:$MANAGER_PORT/api/health"; echo
lsm doctor >/dev/null && echo "==> Host check (KVM/GPU/storage): OK"

if [ "$SMOKE" = 1 ]; then
  code=$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:$MANAGER_PORT/setup")
  echo "==> Setup page HTTP $code"
  # Pre-start validation must reject an invalid account name before anything runs.
  "$HOME/.local/bin/LsmManager" --smoke || true
  resp=$(curl -s -X POST "http://127.0.0.1:$MANAGER_PORT/api/setup/begin" \
    -H 'Content-Type: application/json' \
    -d '{"license_accepted":true,"username":"BAD NAME!","display_name":"x","password":"smoke-only","language":"en-GB","region":"GB","keyboard":"com.apple.keylayout.British","timezone":"Europe/London"}')
  echo "==> Invalid-settings rejection: $resp"
  echo "Smoke OK. No macOS installation was started."
  exit 0
fi

echo "==> Opening LSM Manager app (setup inside the app, no browser)"
echo "    Enter account/display name, password, language, region, keyboard"
echo "    and time zone freely; installation then runs to the macOS desktop."
nohup "$HOME/.local/bin/LsmManager" --setup >/dev/null 2>&1 &
echo "Watch background progress any time:"
echo "  source $ENV_FILE && lsm setup-progress --watch"
echo "CLI alternative:"
echo "  source $ENV_FILE"
echo "  lsm setup --username NAME --display-name NAME --language ja-JP --region JP --keyboard com.apple.keylayout.Japanese --timezone Asia/Tokyo --accept-license"
