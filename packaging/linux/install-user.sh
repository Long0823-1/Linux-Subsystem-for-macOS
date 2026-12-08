#!/bin/sh
set -eu
# Run from a CMake build directory, or pass the build directory as $1.
BUILD_DIR=${1:-.}
PREFIX=${LSM_INSTALL_PREFIX:-"$HOME/.local"}
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if [ -f "$SCRIPT_DIR/preserve-settings.sh" ]; then
  . "$SCRIPT_DIR/preserve-settings.sh"
elif [ -f "$PREFIX/share/lsm/preserve-settings.sh" ]; then
  . "$PREFIX/share/lsm/preserve-settings.sh"
fi
lsm_preserve_begin
if [ "${LSM_RESET_SETTINGS:-0}" = 1 ]; then lsm_reset_settings; fi
cmake --install "$BUILD_DIR" --prefix "$PREFIX"
mkdir -p "$HOME/.local/share/applications" "$HOME/.local/share/icons/hicolor/256x256/apps" "$HOME/.config/systemd/user"
lsm_install_preserving_user_file "$PREFIX/share/lsm/lsm.desktop" "$HOME/.local/share/applications/lsm.desktop" Exec "$PREFIX/bin/LsmManager"
lsm_install_preserving_user_file "$PREFIX/share/lsm/lsmd.service" "$HOME/.config/systemd/user/lsmd.service" ExecStart "$PREFIX/bin/lsmd"
if [ -f "$PREFIX/share/lsm/manager/lsm.png" ] && [ ! -f "$HOME/.local/share/icons/hicolor/256x256/apps/lsm.png" ]; then
  cp "$PREFIX/share/lsm/manager/lsm.png" "$HOME/.local/share/icons/hicolor/256x256/apps/lsm.png"
fi
if [ -x "$PREFIX/bin/lsm" ]; then
  "$PREFIX/bin/lsm" desktop-shortcut || echo "WARNING: desktop shortcut could not be created." >&2
fi
lsm_preserve_finish
lsm_enforce_no_login_autostart
echo "Linux Subsystem for macOS installed to $PREFIX"
echo "Start: $PREFIX/bin/LsmManager"
echo "LSM does not start at Linux login; start it manually from the Manager."
