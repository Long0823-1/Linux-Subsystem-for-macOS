cmake_minimum_required(VERSION 3.25)
project(WSM VERSION 0.2.5 LANGUAGES C CXX)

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

add_subdirectory(src/wsm-proto)
add_subdirectory(src/wsm-core)
add_subdirectory(src/wsm-compositor)
add_subdirectory(src/wsm-services)
add_subdirectory(src/wsm-runtime)

enable_testing()
add_subdirectory(tests)

if(UNIX AND NOT APPLE)
    include(GNUInstallDirs)
    install(TARGETS wsm wsmd wsmlaunch WsmManager RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(DIRECTORY src/wsm-manager/ DESTINATION ${CMAKE_INSTALL_DATADIR}/wsm/manager)
    install(FILES packaging/linux/wsm.desktop packaging/linux/wsmd.service
            DESTINATION ${CMAKE_INSTALL_DATADIR}/wsm)
    install(PROGRAMS packaging/linux/install-user.sh DESTINATION ${CMAKE_INSTALL_DATADIR}/wsm)
    install(PROGRAMS src/wsm-guest/agent/wsm-session-policy.sh src/wsm-guest/provision/wsm-offline-setup.sh src/wsm-guest/provision/wsm-stage-installer.sh DESTINATION ${CMAKE_INSTALL_DATADIR}/wsm/guest)
    install(FILES src/wsm-guest-agent/wsm_guest_agent.m
                  src/wsm-guest-agent/com.wsm.guestagent.plist
                  src/wsm-guest/agent/wsm-session-policy.sh
            DESTINATION ${CMAKE_INSTALL_DATADIR}/wsm/guest-agent)
    install(PROGRAMS src/wsm-guest-agent/install-in-guest-linux.sh
            DESTINATION ${CMAKE_INSTALL_DATADIR}/wsm/guest-agent)
endif()
