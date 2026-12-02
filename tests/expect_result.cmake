# 运行 ${CMD}（可选参数 ${ARG}），断言进程结果完全匹配正则 ${EXPECTED}。
# execute_process 的 RESULT_VARIABLE 在正常退出时为退出码，被信号终止时为描述字符串
# （如 "Subprocess aborted"）。
execute_process(COMMAND ${CMD} ${ARG}
    RESULT_VARIABLE actual
    OUTPUT_VARIABLE captured_stdout
    ERROR_VARIABLE captured_stderr)
if(NOT actual MATCHES "^${EXPECTED}$")
    message(FATAL_ERROR "expected result matching '${EXPECTED}', got '${actual}'")
endif()
