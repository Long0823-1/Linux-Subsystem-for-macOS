if(NOT WIN32)
    add_executable(lsm_linux_tests lsm_linux_tests.cpp)
    target_link_libraries(lsm_linux_tests PRIVATE lsm-core lsm-compositor lsm-services lsm-appman)
    add_test(NAME lsm_linux_tests COMMAND lsm_linux_tests)
    add_executable(lsm_qmp_input_tests lsm_qmp_input_tests.cpp)
    target_link_libraries(lsm_qmp_input_tests PRIVATE lsm-core)
    add_test(NAME lsm_qmp_input_tests COMMAND lsm_qmp_input_tests)
    find_program(LSM_TEST_BASH NAMES bash)
    if(LSM_TEST_BASH)
        add_test(NAME lsm_stage_installer_tests COMMAND "${LSM_TEST_BASH}"
            "${CMAKE_CURRENT_SOURCE_DIR}/lsm-stage-installer-tests.sh"
            "${PROJECT_SOURCE_DIR}/src/lsm-guest/provision/lsm-stage-installer.sh")
        add_test(NAME lsm_offline_setup_tests COMMAND "${LSM_TEST_BASH}"
            "${CMAKE_CURRENT_SOURCE_DIR}/lsm-offline-setup-tests.sh"
            "${PROJECT_SOURCE_DIR}/src/lsm-guest/provision/lsm-offline-setup.sh")
        add_test(NAME lsm_offline_repair_tests COMMAND "${LSM_TEST_BASH}"
            "${CMAKE_CURRENT_SOURCE_DIR}/lsm-offline-repair-tests.sh"
            "${PROJECT_SOURCE_DIR}/src/lsm-guest/provision/lsm-offline-repair.sh")
        add_test(NAME lsm_session_policy_tests COMMAND "${LSM_TEST_BASH}"
            "${CMAKE_CURRENT_SOURCE_DIR}/lsm-session-policy-tests.sh"
            "${PROJECT_SOURCE_DIR}/src/lsm-guest/agent/lsm-session-policy.sh")
        add_test(NAME lsm_tcc_grant_tests COMMAND "${LSM_TEST_BASH}"
            "${CMAKE_CURRENT_SOURCE_DIR}/lsm-tcc-grant-tests.sh"
            "${PROJECT_SOURCE_DIR}/src/lsm-guest/agent/lsm-tcc-grant.sh")
        add_test(NAME lsm_agent_install_tests COMMAND "${LSM_TEST_BASH}"
            "${CMAKE_CURRENT_SOURCE_DIR}/lsm-agent-install-tests.sh"
            "${PROJECT_SOURCE_DIR}/src/lsm-guest-agent/install-in-guest-linux.sh")
        add_test(NAME lsm_agent_iso_tests COMMAND "${LSM_TEST_BASH}"
            "${CMAKE_CURRENT_SOURCE_DIR}/lsm-agent-iso-tests.sh"
            "${PROJECT_SOURCE_DIR}/packaging/linux/agent-iso.sh")
        add_test(NAME lsm_installer_tests COMMAND "${LSM_TEST_BASH}"
            "${CMAKE_CURRENT_SOURCE_DIR}/lsm-installer-tests.sh"
            "${PROJECT_SOURCE_DIR}/install.sh")
        add_test(NAME lsm_preserve_settings_tests COMMAND "${LSM_TEST_BASH}"
            "${CMAKE_CURRENT_SOURCE_DIR}/lsm-preserve-settings-tests.sh"
            "${PROJECT_SOURCE_DIR}/packaging/linux/preserve-settings.sh")
        add_test(NAME lsm_goldengate_install_tests COMMAND "${LSM_TEST_BASH}"
            "${CMAKE_CURRENT_SOURCE_DIR}/lsm-goldengate-install-tests.sh"
            "${PROJECT_SOURCE_DIR}/packaging/linux/goldengate-install.sh"
            "${PROJECT_SOURCE_DIR}/packaging/linux/goldengate-boot-install.py"
            "${PROJECT_SOURCE_DIR}/packaging/linux/goldengate-kit-check.py")
    endif()
    find_program(LSM_TEST_PYTHON3 NAMES python3)
    if(LSM_TEST_PYTHON3)
        add_test(NAME lsm_arm64_preparer_tests COMMAND "${LSM_TEST_PYTHON3}"
            "${CMAKE_CURRENT_SOURCE_DIR}/lsm-arm64-preparer-tests.py")
    endif()
    find_program(LSM_TEST_NODE NAMES node nodejs)
    if(LSM_TEST_NODE)
        add_test(NAME lsm_locale_catalog_tests COMMAND "${LSM_TEST_NODE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/locale-catalog-tests.mjs")
    endif()
    return()
endif()

add_executable(lsm_core_tests lsm_core_tests.cpp)
target_link_libraries(lsm_core_tests PRIVATE
    lsm-core
    lsm-compositor
    lsm-services
    lsm-appman
)
add_test(NAME lsm_core_tests COMMAND lsm_core_tests)

add_executable(lsm_app_sync_tests lsm_app_sync_tests.cpp ../src/lsm-runtime/src/runtime_password.cpp)
target_link_libraries(lsm_app_sync_tests PRIVATE lsm-appman)
target_compile_definitions(lsm_app_sync_tests PRIVATE LSM_TEST_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/setup_assistant")
add_test(NAME lsm_app_sync_tests COMMAND lsm_app_sync_tests)

add_executable(lsm_qmp_input_tests lsm_qmp_input_tests.cpp)
add_executable(lsm_child_process_tests lsm_child_process_tests.cpp)
target_link_libraries(lsm_child_process_tests PRIVATE lsm-appman)
add_test(NAME lsm_child_process_tests COMMAND lsm_child_process_tests)
target_link_libraries(lsm_qmp_input_tests PRIVATE lsm-core)
add_test(NAME lsm_qmp_input_tests COMMAND lsm_qmp_input_tests)

add_executable(lsm_fullscreen_tests lsm_fullscreen_tests.cpp)
target_link_libraries(lsm_fullscreen_tests PRIVATE lsm-compositor)
add_test(NAME lsm_fullscreen_tests COMMAND lsm_fullscreen_tests)

add_executable(lsm_qmp_inheritance_tests lsm_qmp_inheritance_tests.cpp)
target_link_libraries(lsm_qmp_inheritance_tests PRIVATE lsm-core)
add_test(NAME lsm_qmp_inheritance_tests COMMAND lsm_qmp_inheritance_tests)

add_executable(lsm_runtime_storage_tests lsm_runtime_storage_tests.cpp)
target_link_libraries(lsm_runtime_storage_tests PRIVATE lsm-appman)
add_test(NAME lsm_runtime_storage_tests COMMAND lsm_runtime_storage_tests)

find_program(LSM_TEST_BASH NAMES bash PATHS "${PROJECT_SOURCE_DIR}/toolchains/msys64/usr/bin" NO_DEFAULT_PATH)
if(LSM_TEST_BASH)
    add_executable(lsm_recovery_script_tests lsm_recovery_script_tests.cpp)
    target_link_libraries(lsm_recovery_script_tests PRIVATE lsm-appman)
    add_test(NAME lsm_recovery_script_tests COMMAND lsm_recovery_script_tests "${LSM_TEST_BASH}")
    add_test(NAME lsm_stage_installer_tests COMMAND "${LSM_TEST_BASH}"
        "${CMAKE_CURRENT_SOURCE_DIR}/lsm-stage-installer-tests.sh"
        "${PROJECT_SOURCE_DIR}/src/lsm-guest/provision/lsm-stage-installer.sh")
endif()
