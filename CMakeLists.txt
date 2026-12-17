cmake_minimum_required(VERSION 3.25)
project(LSM VERSION 0.2.8 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/W4 /utf-8 /EHsc /MP)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-Wall -Wextra -Wno-unused-parameter)
endif()

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

add_subdirectory(src/lsm-proto)
add_subdirectory(src/lsm-core)
add_subdirectory(src/lsm-compositor)
add_subdirectory(src/lsm-services)
add_subdirectory(src/lsm-runtime)
if(UNIX AND NOT APPLE)
    option(LSM_REQUIRE_MANAGER
        "Fail configuration when Qt6 is missing instead of silently omitting LsmManager"
        OFF)
    add_subdirectory(src/lsm-manager-app)
endif()

enable_testing()
add_subdirectory(tests)

if(UNIX AND NOT APPLE)
    include(GNUInstallDirs)
    install(TARGETS lsm lsmd lsmlaunch RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    if(LSM_MANAGER_APP_BUILT)
        install(TARGETS LsmManagerApp RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    endif()
    install(DIRECTORY src/lsm-manager/ DESTINATION ${CMAKE_INSTALL_DATADIR}/lsm/manager)
    install(FILES packaging/linux/lsm.desktop packaging/linux/lsm-mac-app.desktop packaging/linux/lsmd.service
            DESTINATION ${CMAKE_INSTALL_DATADIR}/lsm)
    install(PROGRAMS packaging/linux/install-user.sh packaging/linux/agent-iso.sh packaging/linux/installer.sh packaging/linux/install-lsm-runtime.sh packaging/linux/preserve-settings.sh packaging/linux/goldengate-install.sh packaging/linux/goldengate-boot-install.py packaging/linux/goldengate-kit-check.py DESTINATION ${CMAKE_INSTALL_DATADIR}/lsm)
    install(FILES third_party/macrecovery/macrecovery.py third_party/macrecovery/boards.json third_party/macrecovery/LICENSE.txt third_party/macrecovery/README.lsm.md DESTINATION ${CMAKE_INSTALL_DATADIR}/lsm/macrecovery)
    install(DIRECTORY packaging/linux/patches DESTINATION ${CMAKE_INSTALL_DATADIR}/lsm)
    install(PROGRAMS src/lsm-guest/agent/lsm-session-policy.sh src/lsm-guest/agent/lsm-tcc-grant.sh src/lsm-guest/provision/lsm-offline-setup.sh src/lsm-guest/provision/lsm-offline-repair.sh src/lsm-guest/provision/lsm-stage-installer.sh src/lsm-guest/arm64/lsm-arm64-fixer.sh src/lsm-guest/arm64/lsm-arm64-preparer.py src/lsm-guest/arm64/lsm-arm64-watcher.py src/lsm-guest/arm64/lsm_arm64_common.py src/lsm-guest/arm64/install-arm64-preparer.sh DESTINATION ${CMAKE_INSTALL_DATADIR}/lsm/guest)
    install(PROGRAMS packaging/linux/fetch-hao-embed-toolchain.sh DESTINATION ${CMAKE_INSTALL_DATADIR}/lsm)
    install(FILES src/lsm-guest/arm64/toolchain-manifest.json DESTINATION ${CMAKE_INSTALL_DATADIR}/lsm/guest)
    install(PROGRAMS src/lsm-guest/arm64/prebuilt/lsm-arm64-launcher src/lsm-guest/arm64/lsm-arm64-fixer.sh src/lsm-guest/arm64/lsm-arm64-preparer.py src/lsm-guest/arm64/lsm-arm64-watcher.py src/lsm-guest/arm64/lsm_arm64_common.py src/lsm-guest/arm64/install-arm64-preparer.sh DESTINATION ${CMAKE_INSTALL_DATADIR}/lsm/guest-agent)
    # Optional prebuilt guest hao-embed toolchain (fetch-hao-embed-toolchain.sh
    # output, tarred); absent until its build-product inputs are pinned.
    if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/src/lsm-guest/arm64/prebuilt/hao-embed-toolchain.tar.gz)
        install(FILES src/lsm-guest/arm64/prebuilt/hao-embed-toolchain.tar.gz DESTINATION ${CMAKE_INSTALL_DATADIR}/lsm/guest-agent)
    endif()
    install(FILES src/lsm-guest-agent/lsm_guest_agent.m
                  src/lsm-guest-agent/com.lsm.guestagent.plist
                  src/lsm-guest-agent/Info.plist
                  src/lsm-guest/agent/lsm-session-policy.sh
                  src/lsm-guest/agent/lsm-tcc-grant.sh
                  src/lsm-guest/provision/lsm-offline-repair.sh
                  src/lsm-manager/lsm.png
            DESTINATION ${CMAKE_INSTALL_DATADIR}/lsm/guest-agent)
    install(PROGRAMS src/lsm-guest-agent/install-in-guest-linux.sh
            DESTINATION ${CMAKE_INSTALL_DATADIR}/lsm/guest-agent)
    foreach(agent_bin lsm-guest-agent lsm-guest-agent-legacy)
        if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/src/lsm-guest-agent/prebuilt/${agent_bin})
            install(PROGRAMS src/lsm-guest-agent/prebuilt/${agent_bin}
                    DESTINATION ${CMAKE_INSTALL_DATADIR}/lsm/guest-agent)
        endif()
    endforeach()
endif()
