# ============================================================================
# 真实 atk-cli 可执行文件进程级测试（准则 3 & 7）
#
# 参数：
#   -DBIN=<path-to-atk-cli>
#   -DFIXTURES_DIR=<path-to-tests/replay/fixtures>
#   -DWORK_DIR=<tmp-dir>
#   -DVERSION=<PROJECT_VERSION>
# ============================================================================

cmake_minimum_required(VERSION 3.25)

if(NOT BIN OR NOT FIXTURES_DIR OR NOT WORK_DIR OR NOT VERSION)
    message(FATAL_ERROR "BIN, FIXTURES_DIR, WORK_DIR, and VERSION are required")
endif()

file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")

function(assert_eq actual expected msg)
    if(NOT "${actual}" STREQUAL "${expected}")
        message(FATAL_ERROR "ASSERTION FAILED (${msg}): expected '${expected}', got '${actual}'")
    endif()
endfunction()

function(assert_ne actual unexpected msg)
    if("${actual}" STREQUAL "${unexpected}")
        message(FATAL_ERROR "ASSERTION FAILED (${msg}): value unexpectedly equal to '${unexpected}'")
    endif()
endfunction()

function(assert_non_empty value msg)
    if("${value}" STREQUAL "")
        message(FATAL_ERROR "ASSERTION FAILED (${msg}): expected non-empty string")
    endif()
endfunction()

function(assert_contains haystack needle msg)
    string(FIND "${haystack}" "${needle}" found_pos)
    if(found_pos EQUAL -1)
        message(FATAL_ERROR "ASSERTION FAILED (${msg}): '${needle}' not found in '${haystack}'")
    endif()
endfunction()

function(assert_exists path msg)
    if(NOT EXISTS "${path}")
        message(FATAL_ERROR "ASSERTION FAILED (${msg}): expected path to exist: ${path}")
    endif()
endfunction()

function(assert_not_exists path msg)
    if(EXISTS "${path}")
        message(FATAL_ERROR "ASSERTION FAILED (${msg}): expected path NOT to exist: ${path}")
    endif()
endfunction()

function(assert_single_json_stdout raw_stdout label)
    string(LENGTH "${raw_stdout}" raw_len)
    if(raw_len LESS 3)
        message(FATAL_ERROR "${label}: stdout too short for JSON: '${raw_stdout}'")
    endif()
    string(SUBSTRING "${raw_stdout}" 0 1 first_ch)
    math(EXPR last_idx "${raw_len} - 1")
    string(SUBSTRING "${raw_stdout}" ${last_idx} 1 last_ch)
    if(NOT first_ch STREQUAL "{")
        message(FATAL_ERROR "${label}: stdout does not start with '{': '${raw_stdout}'")
    endif()
    if(NOT last_ch STREQUAL "\n")
        message(FATAL_ERROR "${label}: stdout does not end with newline: '${raw_stdout}'")
    endif()
    string(SUBSTRING "${raw_stdout}" 0 ${last_idx} json_body)
    string(FIND "${json_body}" "\n" extra_nl)
    if(NOT extra_nl EQUAL -1)
        message(FATAL_ERROR "${label}: stdout contains more than one line: '${raw_stdout}'")
    endif()
    string(JSON root_type ERROR_VARIABLE parse_err TYPE "${json_body}")
    if(parse_err)
        message(FATAL_ERROR "${label}: invalid JSON (${parse_err}): '${json_body}'")
    endif()
    assert_eq("${root_type}" "OBJECT" "${label}: root JSON type must be OBJECT")
endfunction()

# ----------------------------------------------------------------------------
# 1. 准则 7：--help / -h / --version 与非 --json / --json I/O 契约
# ----------------------------------------------------------------------------

execute_process(COMMAND "${BIN}" --version
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "0" "--version exit 0")
assert_eq("${out}" "atk-cli ${VERSION}\n" "--version stdout")
assert_eq("${err}" "" "--version stderr empty")

foreach(flag IN ITEMS "--help" "-h")
    execute_process(COMMAND "${BIN}" "${flag}"
        RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    assert_eq("${rc}" "0" "${flag} exit 0")
    assert_non_empty("${out}" "${flag} stdout non-empty")
    assert_eq("${err}" "" "${flag} stderr empty")
endforeach()

foreach(subcmd IN ITEMS capture list reset pwm stats inspect export)
    execute_process(COMMAND "${BIN}" "${subcmd}" --help
        RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    assert_eq("${rc}" "0" "${subcmd} --help exit 0")
    assert_non_empty("${out}" "${subcmd} --help stdout non-empty")
    assert_eq("${err}" "" "${subcmd} --help stderr empty")
endforeach()

# list --json --log-level info: exit 0, 单对象 JSON, stderr 带日志
execute_process(COMMAND "${BIN}" list --json --log-level info
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "0" "list --json exit 0")
assert_single_json_stdout("${out}" "list --json")
string(JSON sv GET "${out}" schema_version)
string(JSON ok GET "${out}" ok)
string(JSON cmd GET "${out}" command)
string(JSON devs_len LENGTH "${out}" devices)
assert_eq("${sv}" "1.0" "list schema_version")
assert_eq("${ok}" "ON" "list ok")
assert_eq("${cmd}" "list" "list command")
assert_eq("${devs_len}" "0" "list devices empty in Gate 1")
assert_contains("${err}" "[info]" "list --log-level info writes log to stderr")

# list 非 JSON 模式：人类可读 stdout，空 stderr
execute_process(COMMAND "${BIN}" list
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "0" "list text exit 0")
assert_non_empty("${out}" "list text stdout non-empty")
assert_eq("${err}" "" "list text stderr empty")

# 非 JSON 失败模式：stdout 为空，错误在 stderr
execute_process(COMMAND "${BIN}" capture --out "${WORK_DIR}/nope.bin" --rate 300M --samples 100
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "2" "capture invalid rate text exit 2")
assert_eq("${out}" "" "capture non-json error stdout empty")
assert_contains("${err}" "UNSUPPORTED_RATE" "capture non-json error written to stderr")

# JSON 失败模式（缺 USB 后端 -> 3 NO_DEVICE）
execute_process(COMMAND "${BIN}" capture --out "${WORK_DIR}/nousb.bin" --rate 20M --samples 100 --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "3" "capture without replay exit 3")
assert_single_json_stdout("${out}" "capture no-device json")
string(JSON sv GET "${out}" schema_version)
string(JSON ok GET "${out}" ok)
string(JSON cmd GET "${out}" command)
string(JSON ecode GET "${out}" error code)
string(JSON emsg GET "${out}" error message)
string(JSON eretry GET "${out}" error retryable)
string(JSON ehint GET "${out}" error hint)
assert_eq("${sv}" "1.0" "error schema_version")
assert_eq("${ok}" "OFF" "error ok false")
assert_eq("${cmd}" "capture" "error command")
assert_eq("${ecode}" "NO_DEVICE" "error code NO_DEVICE")
assert_eq("${eretry}" "OFF" "NO_DEVICE retryable false")
assert_non_empty("${emsg}" "error message non-empty")
assert_non_empty("${ehint}" "error hint non-empty")
assert_contains("${err}" "[error]" "stderr carries error log in --json mode")

# export / reset / pwm 进程级检查
execute_process(COMMAND "${BIN}" export --in "${WORK_DIR}/a.bin" --format vcd --out "${WORK_DIR}/a.vcd" --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "2" "export deferred exit 2")
assert_single_json_stdout("${out}" "export json")
string(JSON ecode GET "${out}" error code)
assert_eq("${ecode}" "INVALID_ARGS" "export error code")

execute_process(COMMAND "${BIN}" pwm --ch 0 --freq 20M --duty 1 --enable --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "2" "pwm quantisation reject exit 2")
assert_single_json_stdout("${out}" "pwm reject json")

execute_process(COMMAND "${BIN}" pwm --ch 0 --freq 100k --duty 30 --enable --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "3" "pwm valid Gate 1 exit 3")
assert_single_json_stdout("${out}" "pwm no_device json")

execute_process(COMMAND "${BIN}" reset --usb-reset --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "3" "reset valid Gate 1 exit 3")
assert_single_json_stdout("${out}" "reset no_device json")

# ----------------------------------------------------------------------------
# 2. 准则 3：真实二进制运行全部已提交 replay fixtures
# ----------------------------------------------------------------------------

# Fixture 1: Buffer 非 RLE 含位偏移（并用 --duration 20us 端到端验证换算为 400 samples）
set(f1_bin "${WORK_DIR}/f1.bin")
set(f1_meta "${f1_bin}.meta.json")
execute_process(COMMAND "${BIN}" capture
    --replay "${FIXTURES_DIR}/synth_buffer_non_rle_offset.frames"
    --out "${f1_bin}"
    --mode buffer --rate 20M --duration 20us --channels 0,3,8,15
    --threshold 1.65 --trigger 0:rising --pre-trigger 10 --rle off
    --log-level info --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "0" "fixture 1 capture exit 0")
assert_single_json_stdout("${out}" "fixture 1 json")
assert_contains("${err}" "[info]" "fixture 1 info log on stderr")

string(JSON f1_ok GET "${out}" ok)
string(JSON f1_model GET "${out}" device model)
string(JSON f1_mode GET "${out}" config mode)
string(JSON f1_rate GET "${out}" config sample_rate_hz)
string(JSON f1_req GET "${out}" config requested_samples)
string(JSON f1_trig_cfg GET "${out}" config trigger)
string(JSON f1_pre GET "${out}" config pre_trigger_pct)
string(JSON f1_rle GET "${out}" config rle_enabled)
string(JSON f1_trig GET "${out}" result triggered)
string(JSON f1_tidx GET "${out}" result trigger_sample_index)
string(JSON f1_cap GET "${out}" result captured_samples)
string(JSON f1_ovf GET "${out}" result overflow)
string(JSON f1_obin GET "${out}" result output_bin)
string(JSON f1_ometa GET "${out}" result output_meta)

assert_eq("${f1_ok}" "ON" "f1 ok")
assert_eq("${f1_model}" "ATK-DL16" "f1 device.model")
assert_eq("${f1_mode}" "buffer" "f1 config.mode")
assert_eq("${f1_rate}" "20000000" "f1 config.sample_rate_hz")
assert_eq("${f1_req}" "400" "f1 config.requested_samples")
assert_eq("${f1_trig_cfg}" "0:rising" "f1 config.trigger")
assert_eq("${f1_pre}" "10" "f1 config.pre_trigger_pct")
assert_eq("${f1_rle}" "OFF" "f1 config.rle_enabled")
assert_eq("${f1_trig}" "ON" "f1 result.triggered")
assert_eq("${f1_tidx}" "40" "f1 result.trigger_sample_index")
assert_eq("${f1_cap}" "400" "f1 result.captured_samples")
assert_eq("${f1_ovf}" "OFF" "f1 result.overflow")
assert_eq("${f1_obin}" "${f1_bin}" "f1 result.output_bin")
assert_eq("${f1_ometa}" "${f1_meta}" "f1 result.output_meta")

assert_exists("${f1_bin}" "f1.bin exists")
assert_exists("${f1_meta}" "f1.bin.meta.json exists")
file(SIZE "${f1_bin}" f1_size)
assert_eq("${f1_size}" "800" "f1.bin size == 400*2")
file(READ "${f1_meta}" f1_meta_json)
string(JSON m1_fmt GET "${f1_meta_json}" format)
string(JSON m1_cap GET "${f1_meta_json}" captured_samples)
string(JSON m1_sha GET "${f1_meta_json}" bin_sha256)
string(JSON m1_ver GET "${f1_meta_json}" atk_cli_version)
assert_eq("${m1_fmt}" "u16_le_bitmask" "f1 meta format")
assert_eq("${m1_cap}" "400" "f1 meta captured_samples")
string(LENGTH "${m1_sha}" m1_sha_len)
assert_eq("${m1_sha_len}" "64" "f1 meta sha256 length")
assert_eq("${m1_ver}" "${VERSION}" "f1 meta atk_cli_version")

# Fixture 2: Buffer 无触发
set(f2_bin "${WORK_DIR}/f2.bin")
execute_process(COMMAND "${BIN}" capture
    --replay "${FIXTURES_DIR}/synth_buffer_no_trigger.frames"
    --out "${f2_bin}"
    --mode buffer --rate 10M --samples 200 --channels 0-1
    --threshold 1.6 --trigger none --pre-trigger 10 --rle off --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "0" "fixture 2 capture exit 0")
assert_single_json_stdout("${out}" "fixture 2 json")
string(JSON f2_trig GET "${out}" result triggered)
string(JSON f2_tidx GET "${out}" result trigger_sample_index)
string(JSON f2_cap GET "${out}" result captured_samples)
assert_eq("${f2_trig}" "OFF" "f2 triggered false")
assert_eq("${f2_tidx}" "0" "f2 trigger_sample_index 0")
assert_eq("${f2_cap}" "200" "f2 captured_samples 200")
file(SIZE "${f2_bin}" f2_size)
assert_eq("${f2_size}" "400" "f2.bin size == 200*2")
assert_exists("${f2_bin}.meta.json" "f2 meta exists")

# Fixture 3: Buffer RLE 超容量截断
set(f3_bin "${WORK_DIR}/f3.bin")
execute_process(COMMAND "${BIN}" capture
    --replay "${FIXTURES_DIR}/synth_buffer_rle_cap_overflow.frames"
    --out "${f3_bin}"
    --mode buffer --rate 20M --samples 400 --channels 0,2
    --threshold 1.6 --trigger none --pre-trigger 10 --rle on --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "0" "fixture 3 capture exit 0")
assert_single_json_stdout("${out}" "fixture 3 json")
string(JSON f3_rle GET "${out}" config rle_enabled)
string(JSON f3_ovf GET "${out}" result overflow)
string(JSON f3_cap GET "${out}" result captured_samples)
assert_eq("${f3_rle}" "ON" "f3 rle_enabled true")
assert_eq("${f3_ovf}" "ON" "f3 overflow true")
assert_eq("${f3_cap}" "240" "f3 captured_samples 240")
file(SIZE "${f3_bin}" f3_size)
assert_eq("${f3_size}" "480" "f3.bin size == 240*2")
assert_exists("${f3_bin}.meta.json" "f3 meta exists")

# Fixture 4: Stream 正常结束
set(f4_bin "${WORK_DIR}/f4.bin")
execute_process(COMMAND "${BIN}" capture
    --replay "${FIXTURES_DIR}/synth_stream_ok.frames"
    --out "${f4_bin}"
    --mode stream --rate 20M --samples 256 --channels 0,1,5
    --threshold 1.6 --rle auto --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "0" "fixture 4 capture exit 0")
assert_single_json_stdout("${out}" "fixture 4 json")
string(JSON f4_mode GET "${out}" config mode)
string(JSON f4_pre GET "${out}" config pre_trigger_pct)
string(JSON f4_rle GET "${out}" config rle_enabled)
string(JSON f4_cap GET "${out}" result captured_samples)
string(JSON f4_ovf GET "${out}" result overflow)
assert_eq("${f4_mode}" "stream" "f4 mode stream")
assert_eq("${f4_pre}" "0" "f4 pre_trigger_pct 0")
assert_eq("${f4_rle}" "OFF" "f4 rle_enabled false")
assert_eq("${f4_cap}" "256" "f4 captured_samples 256")
assert_eq("${f4_ovf}" "OFF" "f4 overflow false")
file(SIZE "${f4_bin}" f4_size)
assert_eq("${f4_size}" "512" "f4.bin size == 256*2")
assert_exists("${f4_bin}.meta.json" "f4 meta exists")

# ----------------------------------------------------------------------------
# 3. 准则 3：篡改一条 OUT 字节 -> 非 0 退出码 + error.code == USB_IO + 无残留输出
# ----------------------------------------------------------------------------
file(READ "${FIXTURES_DIR}/synth_buffer_no_trigger.frames" orig_frames)
string(REPLACE "0a810000" "0a8100ff" mutated_frames "${orig_frames}")
assert_ne("${orig_frames}" "${mutated_frames}" "OUT byte mutation applied")
set(mut_fixture "${WORK_DIR}/mutated.frames")
file(WRITE "${mut_fixture}" "${mutated_frames}")

set(mut_bin "${WORK_DIR}/mutated.bin")
execute_process(COMMAND "${BIN}" capture
    --replay "${mut_fixture}"
    --out "${mut_bin}"
    --mode buffer --rate 10M --samples 200 --channels 0-1
    --threshold 1.6 --trigger none --pre-trigger 10 --rle off --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "5" "mutated OUT fixture exit 5")
assert_single_json_stdout("${out}" "mutated OUT json")
string(JSON mut_ok GET "${out}" ok)
string(JSON mut_code GET "${out}" error code)
assert_eq("${mut_ok}" "OFF" "mutated ok false")
assert_eq("${mut_code}" "USB_IO" "mutated error.code USB_IO")
assert_not_exists("${mut_bin}" "no .bin on mutated fixture failure")
assert_not_exists("${mut_bin}.meta.json" "no .meta.json on mutated fixture failure")

# 格式损坏的 .frames 文件 -> 退出码 2 INVALID_ARGS，不崩溃
set(bad_fixture "${WORK_DIR}/malformed.frames")
file(WRITE "${bad_fixture}" "not a valid frames line\n")
execute_process(COMMAND "${BIN}" capture
    --replay "${bad_fixture}"
    --out "${WORK_DIR}/bad.bin"
    --rate 10M --samples 200 --channels 0-1 --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "2" "malformed .frames exit 2")
assert_single_json_stdout("${out}" "malformed .frames json")
string(JSON bad_code GET "${out}" error code)
assert_eq("${bad_code}" "INVALID_ARGS" "malformed .frames error.code INVALID_ARGS")

file(REMOVE_RECURSE "${WORK_DIR}")
message(STATUS "test_cli_process: all assertions passed")
