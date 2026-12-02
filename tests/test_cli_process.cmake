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
    if("${actual}" STRLESS "${expected}" OR "${expected}" STRLESS "${actual}")
        message(FATAL_ERROR "ASSERTION FAILED (${msg}): expected '${expected}', got '${actual}'")
    endif()
endfunction()

function(assert_ne actual unexpected msg)
    if(NOT "${actual}" STRLESS "${unexpected}" AND NOT "${unexpected}" STRLESS "${actual}")
        message(FATAL_ERROR "ASSERTION FAILED (${msg}): value unexpectedly matches '${unexpected}'")
    endif()
endfunction()

function(assert_non_empty value msg)
    string(LENGTH "${value}" value_len)
    if(value_len LESS 1)
        message(FATAL_ERROR "ASSERTION FAILED (${msg}): expected non-empty string")
    endif()
endfunction()

function(assert_contains haystack needle msg)
    string(FIND "${haystack}" "${needle}" found_pos)
    if(found_pos LESS 0)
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
    assert_eq("${first_ch}" "{" "${label}: stdout starts with '{'")
    assert_eq("${last_ch}" "\n" "${label}: stdout ends with newline")
    string(SUBSTRING "${raw_stdout}" 0 ${last_idx} json_body)
    string(FIND "${json_body}" "\n" extra_nl)
    if(NOT extra_nl LESS 0)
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
string(JSON devs_type TYPE "${out}" devices)
assert_eq("${sv}" "1.0" "list schema_version")
assert_eq("${ok}" "ON" "list ok")
assert_eq("${cmd}" "list" "list command")
# 开发机可能接着真机：只断言结构，不断言设备数（list 握手的 0x87 0 → 0x87 1 不影响 PWM，见 DL16_PROTOCOL.md §12）
assert_eq("${devs_type}" "ARRAY" "list devices is an array")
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

# JSON 失败模式（不存在的 USB 路径 -> 3 NO_DEVICE；只枚举描述符，不打开任何设备）
execute_process(COMMAND "${BIN}" capture --out "${WORK_DIR}/nousb.bin" --rate 20M --samples 100 --device 99-99 --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "3" "capture on missing usb path exit 3")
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
# export 输入缺失 -> 6 CORRUPT_INPUT（Gate 3 已实现离线导出）
execute_process(COMMAND "${BIN}" export --in "${WORK_DIR}/a.bin" --format vcd --out "${WORK_DIR}/a.vcd" --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "6" "export missing input exit 6")
assert_single_json_stdout("${out}" "export missing input json")
string(JSON ecode GET "${out}" error code)
assert_eq("${ecode}" "CORRUPT_INPUT" "export missing input error code")

execute_process(COMMAND "${BIN}" pwm --ch 0 --freq 20M --duty 1 --enable --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "2" "pwm quantisation reject exit 2")
assert_single_json_stdout("${out}" "pwm reject json")

execute_process(COMMAND "${BIN}" pwm --ch 0 --freq 100k --duty 30 --enable --device 99-99 --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "3" "pwm on missing usb path exit 3")
assert_single_json_stdout("${out}" "pwm no_device json")

execute_process(COMMAND "${BIN}" reset --usb-reset --device 99-99 --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "3" "reset on missing usb path exit 3")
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
string(JSON f1_tsrc GET "${out}" result trigger_source)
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
assert_eq("${f1_tsrc}" "hardware" "f1 result.trigger_source hardware")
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
string(JSON m1_tsrc GET "${f1_meta_json}" trigger_source)
assert_eq("${m1_fmt}" "u16_le_bitmask" "f1 meta format")
assert_eq("${m1_cap}" "400" "f1 meta captured_samples")
assert_eq("${m1_tsrc}" "hardware" "f1 meta trigger_source hardware")
string(LENGTH "${m1_sha}" m1_sha_len)
assert_eq("${m1_sha_len}" "64" "f1 meta sha256 length")
assert_eq("${m1_ver}" "${VERSION}" "f1 meta atk_cli_version")

# 不加 --summary 时不得包含 summary 字段
string(JSON f1_no_sum ERROR_VARIABLE f1_no_sum_err TYPE "${out}" summary)
assert_non_empty("${f1_no_sum_err}" "capture without --summary must omit summary field")

# Fixture 1 加 --summary：输出 summary 对象，且与 stats --json 逐字段一致
set(f1_sum_bin "${WORK_DIR}/f1_sum.bin")
execute_process(COMMAND "${BIN}" capture
    --replay "${FIXTURES_DIR}/synth_buffer_non_rle_offset.frames"
    --out "${f1_sum_bin}"
    --mode buffer --rate 20M --duration 20us --channels 0,3,8,15
    --threshold 1.65 --trigger 0:rising --pre-trigger 10 --rle off
    --summary --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE sum_out ERROR_VARIABLE err)
assert_eq("${rc}" "0" "fixture 1 --summary capture exit 0")
assert_single_json_stdout("${sum_out}" "fixture 1 --summary json")
string(JSON sum_type TYPE "${sum_out}" summary)
assert_eq("${sum_type}" "OBJECT" "capture --summary has summary object")
string(JSON sum_ch0_edges GET "${sum_out}" summary 0 edges)
string(JSON sum_ch0_idle GET "${sum_out}" summary 0 idle_level)
string(JSON sum_ch0_glitches GET "${sum_out}" summary 0 glitches)
string(JSON sum_ch15_edges GET "${sum_out}" summary 15 edges)
foreach(ch_key IN ITEMS 0 3 8 15)
    string(JSON sum_p_type TYPE "${sum_out}" summary "${ch_key}" period_ns)
    assert_eq("${sum_p_type}" "OBJECT" "capture --summary ch${ch_key} period_ns is OBJECT")
    string(JSON sum_p_min_type TYPE "${sum_out}" summary "${ch_key}" period_ns min)
    string(JSON sum_p_max_type TYPE "${sum_out}" summary "${ch_key}" period_ns max)
    assert_eq("${sum_p_min_type}" "NUMBER" "capture --summary ch${ch_key} period_ns.min is NUMBER")
    assert_eq("${sum_p_max_type}" "NUMBER" "capture --summary ch${ch_key} period_ns.max is NUMBER")
endforeach()

# 对 replay 产出的 f1.bin 运行 stats --json 与 inspect --json（端到端进程级校验）
execute_process(COMMAND "${BIN}" stats --in "${f1_bin}" --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE st_out ERROR_VARIABLE err)
assert_eq("${rc}" "0" "stats on f1.bin exit 0")
assert_single_json_stdout("${st_out}" "stats f1.bin json")
string(JSON st_ok GET "${st_out}" ok)
string(JSON st_cmd GET "${st_out}" command)
string(JSON st_ch0_edges GET "${st_out}" channels 0 edges)
string(JSON st_ch0_idle GET "${st_out}" channels 0 idle_level)
string(JSON st_ch0_glitches GET "${st_out}" channels 0 glitches)
string(JSON st_ch15_edges GET "${st_out}" channels 15 edges)
assert_eq("${st_ok}" "ON" "stats ok true")
assert_eq("${st_cmd}" "stats" "stats command")
assert_eq("${st_ch0_edges}" "${sum_ch0_edges}" "stats ch0 edges matches capture --summary")
assert_eq("${st_ch0_idle}" "${sum_ch0_idle}" "stats ch0 idle_level matches capture --summary")
assert_eq("${st_ch0_glitches}" "${sum_ch0_glitches}" "stats ch0 glitches matches capture --summary")
assert_eq("${st_ch15_edges}" "${sum_ch15_edges}" "stats ch15 edges matches capture --summary")
foreach(ch_key IN ITEMS 0 3 8 15)
    string(JSON st_p_type TYPE "${st_out}" channels "${ch_key}" period_ns)
    assert_eq("${st_p_type}" "OBJECT" "stats ch${ch_key} period_ns is OBJECT")
    string(JSON sum_p_min GET "${sum_out}" summary "${ch_key}" period_ns min)
    string(JSON sum_p_max GET "${sum_out}" summary "${ch_key}" period_ns max)
    string(JSON st_p_min GET "${st_out}" channels "${ch_key}" period_ns min)
    string(JSON st_p_max GET "${st_out}" channels "${ch_key}" period_ns max)
    assert_eq("${st_p_min}" "${sum_p_min}" "stats ch${ch_key} period_ns.min matches capture --summary")
    assert_eq("${st_p_max}" "${sum_p_max}" "stats ch${ch_key} period_ns.max matches capture --summary")
    if(st_p_min LESS 1 OR st_p_max LESS st_p_min)
        message(FATAL_ERROR "stats ch${ch_key} invalid period_ns range: min=${st_p_min}, max=${st_p_max}")
    endif()
endforeach()

# stats 请求未启用通道 -> 2 INVALID_ARGS
execute_process(COMMAND "${BIN}" stats --in "${f1_bin}" --channels 0,1 --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE bad_st_out ERROR_VARIABLE err)
assert_eq("${rc}" "2" "stats non-enabled channel exit 2")
assert_single_json_stdout("${bad_st_out}" "stats non-enabled json")
string(JSON bad_st_code GET "${bad_st_out}" error code)
assert_eq("${bad_st_code}" "INVALID_ARGS" "stats non-enabled error code")

# inspect --json 端到端校验（含负时间、levels_at_from、levels_at_t0、limit 截断）
execute_process(COMMAND "${BIN}" inspect --in "${f1_bin}" --from -2us --to 5us --limit 3 --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE insp_out ERROR_VARIABLE err)
assert_eq("${rc}" "0" "inspect on f1.bin exit 0")
assert_single_json_stdout("${insp_out}" "inspect f1.bin json")
string(JSON insp_ok GET "${insp_out}" ok)
string(JSON insp_cmd GET "${insp_out}" command)
string(JSON insp_edges_len LENGTH "${insp_out}" edges)
string(JSON insp_total GET "${insp_out}" total_edges_in_window)
string(JSON insp_trunc GET "${insp_out}" truncated)
string(JSON insp_lvl_from_type TYPE "${insp_out}" levels_at_from)
string(JSON insp_lvl_t0_type TYPE "${insp_out}" levels_at_t0)
assert_eq("${insp_ok}" "ON" "inspect ok true")
assert_eq("${insp_cmd}" "inspect" "inspect command")
assert_eq("${insp_lvl_from_type}" "OBJECT" "inspect levels_at_from is OBJECT")
assert_eq("${insp_lvl_t0_type}" "OBJECT" "inspect levels_at_t0 is OBJECT")
if(insp_edges_len GREATER 3)
    message(FATAL_ERROR "inspect edges length exceeded --limit 3: ${insp_edges_len}")
endif()
if(insp_total GREATER 3)
    assert_eq("${insp_trunc}" "ON" "inspect truncated true when total > limit")
endif()

# ----------------------------------------------------------------------------
# Gate 3 离线导出（SPEC §5.2 第 7 项）：对 replay 产出的 f1.bin 端到端验证
# ----------------------------------------------------------------------------

# VCD：全捕获窗口（无 --from/--to），字段齐备的单对象 JSON + 确定性文件内容
set(f1_vcd "${WORK_DIR}/f1.vcd")
execute_process(COMMAND "${BIN}" export --in "${f1_bin}" --format vcd --out "${f1_vcd}" --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "0" "export vcd exit 0")
assert_single_json_stdout("${out}" "export vcd json")
string(JSON exp_fmt GET "${out}" format)
string(JSON exp_out GET "${out}" output)
string(JSON exp_bytes GET "${out}" bytes_written)
string(JSON exp_samples GET "${out}" exported_samples)
string(JSON exp_rate GET "${out}" sample_rate_hz)
string(JSON exp_wfrom GET "${out}" window from_sample)
string(JSON exp_wto GET "${out}" window to_sample)
assert_eq("${exp_fmt}" "vcd" "export vcd format field")
assert_eq("${exp_out}" "${f1_vcd}" "export vcd output field")
assert_eq("${exp_samples}" "400" "export vcd exported_samples")
assert_eq("${exp_rate}" "20000000" "export vcd sample_rate_hz")
assert_eq("${exp_wfrom}" "0" "export vcd window from_sample")
assert_eq("${exp_wto}" "399" "export vcd window to_sample")
assert_exists("${f1_vcd}" "export vcd output exists")
assert_not_exists("${f1_vcd}.tmp" "export vcd leaves no .tmp")
file(SIZE "${f1_vcd}" f1_vcd_size)
assert_eq("${f1_vcd_size}" "${exp_bytes}" "export vcd bytes_written equals file size")
file(READ "${f1_vcd}" f1_vcd_text)
assert_contains("${f1_vcd_text}" "$timescale 50 ns $end" "export vcd timescale")
assert_contains("${f1_vcd_text}" "$var wire 1 ! D0 $end" "export vcd names D0")
assert_contains("${f1_vcd_text}" " D3 $end" "export vcd names D3")
assert_contains("${f1_vcd_text}" " D8 $end" "export vcd names D8")
assert_contains("${f1_vcd_text}" " D15 $end" "export vcd names D15")
assert_contains("${f1_vcd_text}" "#0\n" "export vcd initial timestamp")
assert_contains("${f1_vcd_text}" "#400\n" "export vcd final timestamp (sample count)")

# .sr：ZIP STORE 结构（本地头/中央目录/EOCD 签名）与 metadata 关键行（HEX 搜索）
set(f1_sr "${WORK_DIR}/f1.sr")
execute_process(COMMAND "${BIN}" export --in "${f1_bin}" --format sr --out "${f1_sr}" --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "0" "export sr exit 0")
assert_single_json_stdout("${out}" "export sr json")
string(JSON exp_srb GET "${out}" bytes_written)
assert_exists("${f1_sr}" "export sr output exists")
file(SIZE "${f1_sr}" f1_sr_size)
assert_eq("${f1_sr_size}" "${exp_srb}" "export sr bytes_written equals file size")
file(READ "${f1_sr}" f1_sr_hex HEX)
assert_contains("${f1_sr_hex}" "504b0304" "export sr local header signature")
assert_contains("${f1_sr_hex}" "504b0102" "export sr central dir signature")
assert_contains("${f1_sr_hex}" "504b0506" "export sr eocd signature")
assert_contains("${f1_sr_hex}" "6361707475726566696c653d6c6f6769632d31"
    "export sr metadata capturefile=logic-1")
assert_contains("${f1_sr_hex}" "746f74616c2070726f6265733d3136" "export sr metadata total probes=16")
assert_contains("${f1_sr_hex}" "70726f626531363d443135" "export sr metadata probe16=D15")
assert_contains("${f1_sr_hex}" "756e697473697a653d32" "export sr metadata unitsize=2")

# EXCEEDS_MAX_BYTES：预测体积超限 -> 退出 2，无任何输出或 .tmp 残留
set(sr_small_out "${WORK_DIR}/f1_small.sr")
execute_process(COMMAND "${BIN}" export --in "${f1_bin}" --format sr --out "${sr_small_out}" --max-bytes 100 --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "2" "export sr exceeds max-bytes exit 2")
assert_single_json_stdout("${out}" "export sr exceeds json")
string(JSON ecode GET "${out}" error code)
assert_eq("${ecode}" "EXCEEDS_MAX_BYTES" "export sr exceeds error code")
assert_not_exists("${sr_small_out}" "export exceeds leaves no output")
assert_not_exists("${sr_small_out}.tmp" "export exceeds leaves no .tmp")

# 逆序窗口 -> 2；未启用通道 -> 2
execute_process(COMMAND "${BIN}" export --in "${f1_bin}" --format vcd --out "${WORK_DIR}/f1_bad.vcd" --from 5us --to 1us --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "2" "export reversed window exit 2")
assert_single_json_stdout("${out}" "export reversed json")
string(JSON ecode GET "${out}" error code)
assert_eq("${ecode}" "INVALID_ARGS" "export reversed error code")

execute_process(COMMAND "${BIN}" export --in "${f1_bin}" --format sr --out "${WORK_DIR}/f1_ch.sr" --channels 1 --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
assert_eq("${rc}" "2" "export non-enabled channel exit 2")
string(JSON ecode GET "${out}" error code)
assert_eq("${ecode}" "INVALID_ARGS" "export non-enabled error code")
assert_not_exists("${WORK_DIR}/f1_bad.vcd" "export reversed leaves no output")
assert_not_exists("${WORK_DIR}/f1_ch.sr" "export non-enabled leaves no output")

# 损坏输入进程级校验：缺失 .meta.json -> 6 CORRUPT_INPUT
set(orphan_bin "${WORK_DIR}/orphan.bin")
file(COPY_FILE "${f1_bin}" "${orphan_bin}")
execute_process(COMMAND "${BIN}" stats --in "${orphan_bin}" --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE orph_out ERROR_VARIABLE err)
assert_eq("${rc}" "6" "stats orphan bin exit 6")
assert_single_json_stdout("${orph_out}" "stats orphan json")
string(JSON orph_code GET "${orph_out}" error code)
assert_eq("${orph_code}" "CORRUPT_INPUT" "stats orphan error code CORRUPT_INPUT")

# SHA-256 篡改 -> 6 CORRUPT_INPUT，加 --no-verify 放行退出 0
set(corrupt_meta "${f1_sum_bin}.meta.json")
file(READ "${corrupt_meta}" orig_meta_txt)
string(REGEX REPLACE "\"bin_sha256\":\"[0-9a-f]+\""
    "\"bin_sha256\":\"0000000000000000000000000000000000000000000000000000000000000000\""
    bad_sha_meta "${orig_meta_txt}")
file(WRITE "${corrupt_meta}" "${bad_sha_meta}")
execute_process(COMMAND "${BIN}" inspect --in "${f1_sum_bin}" --from -1us --to 1us --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE sha_out ERROR_VARIABLE err)
assert_eq("${rc}" "6" "inspect sha mismatch exit 6")
assert_single_json_stdout("${sha_out}" "inspect sha mismatch json")
string(JSON sha_code GET "${sha_out}" error code)
assert_eq("${sha_code}" "CORRUPT_INPUT" "inspect sha mismatch error code")

execute_process(COMMAND "${BIN}" inspect --in "${f1_sum_bin}" --from -1us --to 1us --no-verify --json
    RESULT_VARIABLE rc OUTPUT_VARIABLE sha_nv_out ERROR_VARIABLE err)
assert_eq("${rc}" "0" "inspect sha mismatch with --no-verify exit 0")
assert_single_json_stdout("${sha_nv_out}" "inspect sha --no-verify json")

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
# --trigger none 时不得输出 trigger_source 字段（JSON 与 .meta.json 均如此）
string(JSON f2_tsrc ERROR_VARIABLE f2_tsrc_err TYPE "${out}" result trigger_source)
assert_non_empty("${f2_tsrc_err}" "--trigger none capture must omit result.trigger_source")
file(READ "${f2_bin}.meta.json" f2_meta_json)
string(JSON f2_mtsrc ERROR_VARIABLE f2_mtsrc_err TYPE "${f2_meta_json}" trigger_source)
assert_non_empty("${f2_mtsrc_err}" "--trigger none meta must omit trigger_source")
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
