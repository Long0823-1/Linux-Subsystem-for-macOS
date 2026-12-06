#!/bin/sh
set -eu
# Run from a CMake build directory, or pass the build directory as $1.
BUILD_DIR=${1:-.}
PREFIX=${WSM_INSTALL_PREFIX:-"$HOME/.local"}
cmake --install "$BUILD_DIR" --prefix "$PREFIX"
mkdir -p "$HOME/.local/share/applications" "$HOME/.local/share/icons/hicolor/256x256/apps" "$HOME/.config/systemd/user"
sed "s|^Exec=.*|Exec=$PREFIX/bin/WsmManager|" "$PREFIX/share/wsm/wsm.desktop" > "$HOME/.local/share/applications/wsm.desktop"
cp "$PREFIX/share/wsm/wsmd.service" "$HOME/.config/systemd/user/wsmd.service"
if [ -f "$PREFIX/share/wsm/manager/wsm.png" ]; then
  cp "$PREFIX/share/wsm/manager/wsm.png" "$HOME/.local/share/icons/hicolor/256x256/apps/wsm.png"
fi
echo "Linux Subsystem for macOS installed to $PREFIX"
echo "Start: $PREFIX/bin/WsmManager"
echo "Optional daemon autostart: systemctl --user enable --now wsmd.service"
