#!/bin/sh
# Build + install Linux Subsystem for macOS for the current user. Uses CMake when available and a
# direct g++ build otherwise (Arch minimal installs may lack cmake/ninja).
set -eu
SRC_DIR=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
PREFIX=${WSM_INSTALL_PREFIX:-"$HOME/.local"}
BUILD_DIR=${1:-"$SRC_DIR/build-linux"}
mkdir -p "$BUILD_DIR/bin" "$PREFIX/bin" "$PREFIX/share/wsm/manager" "$PREFIX/share/wsm/guest" "$PREFIX/share/wsm/guest-agent"

if command -v cmake >/dev/null 2>&1; then
  if command -v ninja >/dev/null 2>&1; then GEN="-G Ninja"; else GEN=""; fi
  # shellcheck disable=SC2086
  cmake -S "$SRC_DIR" -B "$BUILD_DIR" $GEN -DCMAKE_BUILD_TYPE=Release
  cmake --build "$BUILD_DIR" -j"$(nproc 2>/dev/null || echo 4)"
  cmake --install "$BUILD_DIR" --prefix "$PREFIX"
else
  CXX=${CXX:-g++}
  COMMON="-std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter -pthread \
    -I$SRC_DIR/src/wsm-proto/include -I$SRC_DIR/src/wsm-core/include \
    -I$SRC_DIR/src/wsm-compositor/include -I$SRC_DIR/src/wsm-services/include \
    -I$SRC_DIR/src/wsm-runtime/include"
  LIB_SOURCES="$SRC_DIR/src/wsm-core/src/host_probe_linux.cpp \
    $SRC_DIR/src/wsm-core/src/vm_manager_linux.cpp \
    $SRC_DIR/src/wsm-core/src/qmp_unix_linux.cpp \
    $SRC_DIR/src/wsm-compositor/src/compositor_linux.cpp \
    $SRC_DIR/src/wsm-services/src/services_linux.cpp \
    $SRC_DIR/src/wsm-runtime/src/app_registry.cpp \
    $SRC_DIR/src/wsm-runtime/src/guest_bridge_linux.cpp \
    $SRC_DIR/src/wsm-runtime/src/shell_integration_linux.cpp \
    $SRC_DIR/src/wsm-runtime/src/provisioner_linux.cpp \
    $SRC_DIR/src/wsm-runtime/src/fresh_install_linux.cpp \
    $SRC_DIR/src/wsm-runtime/src/setup_assistant.cpp \
    $SRC_DIR/src/wsm-runtime/src/smbios.cpp \
    $SRC_DIR/src/wsm-runtime/src/disk_import.cpp \
    $SRC_DIR/src/wsm-runtime/src/guest_session_policy_linux.cpp \
    $SRC_DIR/src/wsm-runtime/src/guest_app_sync_linux.cpp \
    $SRC_DIR/src/wsm-runtime/src/webdav_server_linux.cpp \
    $SRC_DIR/src/wsm-runtime/src/updater_linux.cpp"
  # shellcheck disable=SC2086
  $CXX $COMMON $LIB_SOURCES "$SRC_DIR/src/wsm-runtime/src/wsm_cli_linux.cpp" -ldl -o "$BUILD_DIR/bin/wsm"
  cp "$BUILD_DIR/bin/wsm" "$BUILD_DIR/bin/WsmManager"
  cp "$BUILD_DIR/bin/wsm" "$BUILD_DIR/bin/wsmlaunch"
  # shellcheck disable=SC2086
  $CXX $COMMON $LIB_SOURCES "$SRC_DIR/src/wsm-runtime/src/wsmd_linux.cpp" -ldl -o "$BUILD_DIR/bin/wsmd"
  # shellcheck disable=SC2086
  $CXX $COMMON $LIB_SOURCES "$SRC_DIR/tests/wsm_linux_tests.cpp" -ldl -o "$BUILD_DIR/bin/wsm_linux_tests"
  cp "$BUILD_DIR/bin/wsm" "$BUILD_DIR/bin/WsmManager" "$BUILD_DIR/bin/wsmlaunch" "$BUILD_DIR/bin/wsmd" "$PREFIX/bin/"
  cp -R "$SRC_DIR/src/wsm-manager/." "$PREFIX/share/wsm/manager/"
  cp "$SRC_DIR/packaging/linux/wsm.desktop" "$SRC_DIR/packaging/linux/wsmd.service" "$PREFIX/share/wsm/"
  cp "$SRC_DIR/packaging/linux/install-user.sh" "$PREFIX/share/wsm/"
  cp "$SRC_DIR/src/wsm-guest/agent/wsm-session-policy.sh" "$SRC_DIR/src/wsm-guest/provision/wsm-offline-setup.sh" "$SRC_DIR/src/wsm-guest/provision/wsm-stage-installer.sh" "$PREFIX/share/wsm/guest/"
  chmod +x "$PREFIX/share/wsm/guest/wsm-session-policy.sh" "$PREFIX/share/wsm/guest/wsm-offline-setup.sh" "$PREFIX/share/wsm/guest/wsm-stage-installer.sh"
  cp "$SRC_DIR/src/wsm-guest-agent/wsm_guest_agent.m" "$SRC_DIR/src/wsm-guest-agent/com.wsm.guestagent.plist" "$SRC_DIR/src/wsm-guest/agent/wsm-session-policy.sh" "$PREFIX/share/wsm/guest-agent/"
  cp "$SRC_DIR/src/wsm-guest-agent/install-in-guest-linux.sh" "$PREFIX/share/wsm/guest-agent/"
  chmod +x "$PREFIX/share/wsm/guest-agent/install-in-guest-linux.sh"
fi

mkdir -p "$HOME/.local/share/applications" "$HOME/.local/share/icons/hicolor/256x256/apps" "$HOME/.config/systemd/user"
sed "s|^Exec=.*|Exec=$PREFIX/bin/WsmManager|" "$PREFIX/share/wsm/wsm.desktop" > "$HOME/.local/share/applications/wsm.desktop"
cp "$PREFIX/share/wsm/wsmd.service" "$HOME/.config/systemd/user/wsmd.service"
if [ -f "$PREFIX/share/wsm/manager/wsm.png" ]; then
  cp "$PREFIX/share/wsm/manager/wsm.png" "$HOME/.local/share/icons/hicolor/256x256/apps/wsm.png"
fi
echo "Linux Subsystem for macOS installed to $PREFIX"
echo "Manager: $PREFIX/bin/WsmManager"
echo "CLI:     $PREFIX/bin/wsm doctor"
