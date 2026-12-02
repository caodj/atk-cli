# ============================================================================
# 测试（SPEC 3.1：unit/ 纯离线；replay/ 与 hil/ 于后续轮次/Gate 加入）
# ============================================================================

function(atk_add_unit_test name)
    add_executable(${name} unit/${name}.cpp)
    atk_configure_target(${name})
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/unit)
    target_link_libraries(${name} PRIVATE atk_core ${ARGN})
    add_test(NAME ${name} COMMAND ${name})
endfunction()

atk_add_unit_test(test_alloc_guard)
atk_add_unit_test(test_sys_posix)
atk_add_unit_test(test_proto_frame atk_proto)
atk_add_unit_test(test_proto_parser atk_proto)
atk_add_unit_test(test_proto_sink atk_proto)
atk_add_unit_test(test_proto_codec atk_proto)
atk_add_unit_test(test_proto_transpose atk_proto)
atk_add_unit_test(test_cli_parse atk_cli_lib atk_proto)
atk_add_unit_test(test_cli_json atk_cli_lib)
atk_add_unit_test(test_cli_app atk_cli_app atk_capture atk_hal atk_proto atk_cli_lib)
atk_add_unit_test(test_storage_sha256 atk_storage)
atk_add_unit_test(test_storage_writer atk_storage atk_proto atk_cli_lib)
atk_add_unit_test(test_storage_reader atk_storage atk_cli_app atk_analyze atk_proto atk_cli_lib)
atk_add_unit_test(test_storage_export atk_storage atk_cli_app atk_analyze atk_proto atk_cli_lib)
atk_add_unit_test(test_analyze atk_analyze atk_storage atk_cli_app atk_proto atk_cli_lib)
atk_add_unit_test(test_analyze_inspect_size atk_analyze atk_storage atk_cli_app atk_proto
    atk_cli_lib)
atk_add_unit_test(test_hal_replay atk_hal atk_proto)
atk_add_unit_test(test_hal_usb_path atk_hal)

function(atk_add_replay_test name)
    add_executable(${name} replay/${name}.cpp)
    atk_configure_target(${name})
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/unit)
    target_compile_definitions(${name} PRIVATE
        ATK_REPLAY_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/replay/fixtures")
    target_link_libraries(${name} PRIVATE atk_core ${ARGN})
    add_test(NAME ${name} COMMAND ${name})
endfunction()

atk_add_replay_test(test_capture_replay atk_capture atk_hal atk_storage atk_proto atk_cli_lib)
atk_add_replay_test(test_capture_memory atk_capture atk_hal atk_storage atk_proto atk_cli_lib)
atk_add_replay_test(test_capture_trigger atk_capture atk_hal atk_storage atk_proto atk_cli_lib)

# ============================================================================
# sigrok-cli 集成测试（Gate 3 C3/C4）：sigrok-cli 为测试期专用工具，configure 期
# 用 find_program 定位；未找到时测试进程自行以 SKIP_RETURN_CODE 退出，
# ctest 记为 Skipped（绝不记为 PASS）。不引入新的构建/运行期依赖。
# ============================================================================
find_program(SIGROK_CLI_EXE sigrok-cli)
if(SIGROK_CLI_EXE)
    message(STATUS "sigrok-cli found: ${SIGROK_CLI_EXE} (test_sigrok_roundtrip will run)")
else()
    message(STATUS "sigrok-cli NOT found (test_sigrok_roundtrip will be skipped)")
endif()

add_executable(test_sigrok_roundtrip sigrok/test_sigrok_roundtrip.cpp)
atk_configure_target(test_sigrok_roundtrip)
target_include_directories(test_sigrok_roundtrip PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/unit)
target_compile_definitions(test_sigrok_roundtrip PRIVATE
    ATK_SIGROK_ATK_CLI="$<TARGET_FILE:atk-cli>"
    ATK_SIGROK_CLI="${SIGROK_CLI_EXE}")
target_link_libraries(test_sigrok_roundtrip PRIVATE atk_storage atk_proto)
add_test(NAME test_sigrok_roundtrip COMMAND test_sigrok_roundtrip)
set_tests_properties(test_sigrok_roundtrip PROPERTIES SKIP_RETURN_CODE 125)

# 封印后分配必须 abort（CTest 的 WILL_FAIL 不覆盖信号终止，故经脚本断言）
add_executable(test_alloc_guard_abort unit/test_alloc_guard_abort.cpp)
atk_configure_target(test_alloc_guard_abort)
target_link_libraries(test_alloc_guard_abort PRIVATE atk_core)
add_test(NAME test_alloc_guard_abort
    COMMAND ${CMAKE_COMMAND} -DCMD=$<TARGET_FILE:test_alloc_guard_abort> "-DEXPECTED=.*abort.*"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/expect_result.cmake)

# CLI 冒烟：--version 输出版本号
add_test(NAME cli_version COMMAND atk-cli --version)
set_tests_properties(cli_version PROPERTIES
    PASS_REGULAR_EXPRESSION "^atk-cli ${PROJECT_VERSION}\n$")

# CLI 冒烟：未实现子命令按 SPEC 5.1 返回 EXIT_INVALID_ARGS(2)
add_test(NAME cli_unknown_command_exit_2
    COMMAND ${CMAKE_COMMAND} -DCMD=$<TARGET_FILE:atk-cli> -DARG=bogus-command -DEXPECTED=2
            -P ${CMAKE_CURRENT_SOURCE_DIR}/expect_result.cmake)

# CLI 进程级契约与离线 replay 端到端测试（准则 3 & 7）
add_test(NAME test_cli_process
    COMMAND ${CMAKE_COMMAND}
            -DBIN=$<TARGET_FILE:atk-cli>
            -DFIXTURES_DIR=${CMAKE_CURRENT_SOURCE_DIR}/replay/fixtures
            -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/cli_process_work
            -DVERSION=${PROJECT_VERSION}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/test_cli_process.cmake)

# ============================================================================
# HIL 探针（真机实验用独立可执行目标，不注册 CTest）
#
# Gate 2 触发编码黑盒实验（DL16_PROTOCOL.md §12）：复用 src/ 的 hal/link/proto
# 库做握手、组帧与 order 3/4/5/6 解析；下行指令码经探针内白名单校验
# （REQ-PROTO-07）。仅在有真机时手动运行，不参与 ctest 与回归验证。
# ============================================================================
add_executable(hil_trigger_probe hil/trigger_probe.cpp)
atk_configure_target(hil_trigger_probe)
target_link_libraries(hil_trigger_probe PRIVATE atk_capture atk_hal_usb)
