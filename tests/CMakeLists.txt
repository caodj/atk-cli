# ============================================================================
# 测试（SPEC 3.1：unit/ 纯离线；replay/ 与 hil/ 于 Gate 1 / Gate 2 加入）
# ============================================================================

function(atk_add_unit_test name)
    add_executable(${name} unit/${name}.cpp)
    atk_configure_target(${name})
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/unit)
    target_link_libraries(${name} PRIVATE atk_core)
    add_test(NAME ${name} COMMAND ${name})
endfunction()

atk_add_unit_test(test_alloc_guard)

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
