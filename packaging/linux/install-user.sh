#!/bin/sh
set -eu
# Run from a CMake build directory, or pass the build directory as $1.
BUILD_DIR=${1:-.}
PREFIX=${LSM_INSTALL_PREFIX:-"$HOME/.local"}
cmake --install "$BUILD_DIR" --prefix "$PREFIX"
mkdir -p "$HOME/.local/share/applications" "$HOME/.local/share/icons/hicolor/256x256/apps" "$HOME/.config/systemd/user"
sed "s|^Exec=.*|Exec=$PREFIX/bin/LsmManager|" "$PREFIX/share/lsm/lsm.desktop" > "$HOME/.local/share/applications/lsm.desktop"
cp "$PREFIX/share/lsm/lsmd.service" "$HOME/.config/systemd/user/lsmd.service"
if [ -f "$PREFIX/share/lsm/manager/lsm.png" ]; then
  cp "$PREFIX/share/lsm/manager/lsm.png" "$HOME/.local/share/icons/hicolor/256x256/apps/lsm.png"
fi
if [ -x "$PREFIX/bin/lsm" ]; then
  "$PREFIX/bin/lsm" desktop-shortcut || echo "WARNING: desktop shortcut could not be created." >&2
fi
echo "Linux Subsystem for macOS installed to $PREFIX"
echo "Start: $PREFIX/bin/LsmManager"
echo "Optional daemon autostart: systemctl --user enable --now lsmd.service"
