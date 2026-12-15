if(WIN32)
add_library(lsm-appman STATIC
    src/app_registry.cpp
    src/guest_bridge.cpp
    src/shell_integration.cpp
    src/provisioner.cpp
    src/install_progress.cpp
    src/runtime_host.cpp
    src/window_streamer.cpp
    src/setup_assistant.cpp
    src/runtime_storage.cpp
    src/app_installer.cpp
    src/webdav_server.cpp
    src/updater.cpp
)
target_include_directories(lsm-appman PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_link_libraries(lsm-appman PUBLIC
    lsm-core
    lsm-compositor
    lsm-services
    ws2_32
    ole32
    shell32
    advapi32
    psapi
    winhttp
    bcrypt
)

add_executable(lsm src/lsm_cli.cpp)
target_link_libraries(lsm PRIVATE
    lsm-core
    lsm-compositor
    lsm-services
    lsm-appman
)

add_executable(lsmd src/lsmd.cpp)
target_link_libraries(lsmd PRIVATE
    lsm-core
    lsm-compositor
    lsm-services
    lsm-appman
    ws2_32
)

add_executable(LsmManager WIN32 src/lsm_manager_launcher.cpp src/runtime_password.cpp)
target_include_directories(LsmManager PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
set(LSM_WEBVIEW2_DIR "${PROJECT_SOURCE_DIR}/third_party/webview2" CACHE PATH "Extracted Microsoft.Web.WebView2 SDK")
target_include_directories(LsmManager PRIVATE
    "${LSM_WEBVIEW2_DIR}/build/native/include"
)
target_link_libraries(LsmManager PRIVATE
    lsm-core
    "${LSM_WEBVIEW2_DIR}/build/native/x64/WebView2LoaderStatic.lib"
    dwmapi
    ole32
    ws2_32
    shell32
    advapi32
)

# Target of every Mac app's Start menu / Desktop shortcut (GUI subsystem: no console flash).
add_executable(lsmlaunch WIN32 src/lsm_app_launcher.cpp)
target_link_libraries(lsmlaunch PRIVATE ws2_32 shell32)

# App icon: compiled with rc.exe directly (the Ninja RC rule passes "-I dir", which this rc rejects).
set(LSM_RES "${CMAKE_CURRENT_BINARY_DIR}/lsm.res")
add_custom_command(OUTPUT "${LSM_RES}"
    COMMAND "${CMAKE_RC_COMPILER}" /nologo /fo "${LSM_RES}" "${CMAKE_CURRENT_SOURCE_DIR}/lsm.rc"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/lsm.rc" "${CMAKE_SOURCE_DIR}/assets/brand/lsm.ico"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
add_custom_target(lsm_icon_res DEPENDS "${LSM_RES}")
foreach(t lsm lsmd LsmManager lsmlaunch)
    add_dependencies(${t} lsm_icon_res)
    target_link_options(${t} PRIVATE "${LSM_RES}")
endforeach()

else()
add_library(lsm-appman STATIC
    src/app_registry.cpp
    src/guest_bridge_linux.cpp
    src/shell_integration_linux.cpp
    src/provisioner_linux.cpp
    src/install_progress.cpp
    src/fresh_install_linux.cpp
    src/setup_assistant.cpp
    src/setup_options_linux.cpp
    src/smbios.cpp
    src/tcc_grant_linux.cpp
    src/disk_import.cpp
    src/vm_import_linux.cpp
    src/vm_install.cpp
    src/guest_session_policy_linux.cpp
    src/guest_app_sync_linux.cpp
    src/webdav_server_linux.cpp
    src/shared_folders_linux.cpp
    src/updater_linux.cpp
)
target_include_directories(lsm-appman PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(lsm-appman PUBLIC lsm-core lsm-compositor lsm-services pthread)

add_executable(lsm src/lsm_cli_linux.cpp)
target_link_libraries(lsm PRIVATE lsm-core lsm-compositor lsm-services lsm-appman)

add_executable(lsmd src/lsmd_linux.cpp)
target_link_libraries(lsmd PRIVATE lsm-core lsm-compositor lsm-services lsm-appman)

add_executable(lsmlaunch src/lsm_cli_linux.cpp)
target_link_libraries(lsmlaunch PRIVATE lsm-core lsm-compositor lsm-services lsm-appman)
endif()
