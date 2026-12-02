// ============================================================================
// hil_export_edge_compare — Gate 3 C5 导出链真机逐边沿比对工具（不进 ctest）
//
// 用法：
//   hil_export_edge_compare <atk-cli> <sigrok-cli> <capture.bin> <export-file>
//       <from_ns> <to_ns> <channels> <rate_hz> <trigger_sample_index>
//   （channels 形如 "0,3"，必须严格升序；from_ns 可为负）
//
// 在同一时间窗、同一通道子集上，把真实导出文件（vcd / .sr）经 sigrok-cli
// 读回的逐采样电平重构出的每个边沿，与 atk-cli inspect 的 edges 逐条 1:1
// 比对（数量、t_ns、通道、方向全等）：
//   1) atk-cli inspect --json（--limit 10000）：断言 truncated == false 且
//      edges 数 == total_edges_in_window（窗口内全部边沿都在结果里）；
//   2) sigrok-cli --show：报告的采样率必须等于采集采样率；
//   3) sigrok-cli -O csv:header=false：行数 == 窗口采样数，首行电平 ==
//      inspect levels_at_from；
//   4) sigrok 采样序号按"窗口起点采样 + 采样周期"换算为相对触发的 t_ns；
//      窗口首样本的边沿检测需要前一采样电平，取自 inspect 对 [from-period,
//      from-period] 单样本窗口的 levels_at_from（与 inspect 的前沿检测语义
//      一致，见 src/analyze/analyze.cpp build_inspect_scan_context）。
//
// 只读本地文件与子进程，不访问 USB 设备，也不发送任何协议指令
// （REQ-PROTO-07）。全部判据通过退出 0，否则退出 1。
// ============================================================================

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr unsigned k_max_channel = 15U;
constexpr std::uint64_t k_inspect_limit = 10000ULL;
constexpr std::uint64_t k_ns_per_s = 1000000000ULL;
constexpr std::size_t k_arg_count = 10U; // 程序名 + 9 个参数
constexpr std::string_view k_t_ns_key{R"json("t_ns":)json"};  // JSON 键 "t_ns":
constexpr std::string_view k_ch_key{R"json("ch":)json"};      // JSON 键 "ch":
constexpr std::string_view k_dir_key{R"json("dir":")json"};   // JSON 键 "dir":" 前缀

struct Edge {
    std::int64_t t_ns{0};
    unsigned channel{0};
    bool rising{false};
};

struct CsvGrid {
    std::size_t columns{0U};
    std::size_t rows{0U};
    std::vector<std::uint8_t> cells; // 行优先
};

struct InspectReport {
    std::uint64_t from_sample{0ULL};
    std::uint64_t to_sample{0ULL};
    std::vector<std::uint8_t> levels_at_from; // 与通道选择同序
    std::vector<Edge> edges;
    std::uint64_t total_edges{0ULL};
    bool truncated{true};
    bool window_empty{true};
    bool command_ok{false};
};

struct Inputs {
    std::string cli;
    std::string sigrok;
    std::string bin;
    std::string export_file;
    std::int64_t from_ns{0};
    std::int64_t to_ns{0};
    std::vector<unsigned> channels;
    std::uint64_t rate_hz{0ULL};
    std::uint64_t trigger_idx{0ULL};
    std::int64_t period_ns{0};
};

// --------------------------------------------------------- 输出与子进程 ---

void put_line(const std::string& line) noexcept {
    static_cast<void>(std::fwrite(line.data(), 1U, line.size(), stdout));
    static_cast<void>(std::fputc('\n', stdout));
}

void fail_line(const std::string& line) noexcept {
    std::string text{"FAIL: "};
    text.append(line);
    put_line(text);
}

template <typename Integer> void append_number(std::string& dst, Integer value) noexcept {
    std::array<char, 32U> text{};
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    const auto result = std::to_chars(text.data(), text.data() + text.size(), value);
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    if (result.ec == std::errc{}) {
        dst.append(text.data(), static_cast<std::size_t>(result.ptr - text.data()));
    }
}

void append_edge(std::string& dst, const Edge& edge) noexcept {
    dst.append("{t_ns=");
    append_number(dst, edge.t_ns);
    dst.append(",ch=");
    append_number(dst, static_cast<std::uint64_t>(edge.channel));
    dst.append(edge.rising ? ",rising}" : ",falling}");
}

struct CommandResult {
    bool ok{false};
    std::string text;
};

CommandResult run_command(const std::string& command) {
    std::string merged = command;
    merged.append(" 2>&1");
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory,bugprone-command-processor,cert-env33-c)
    std::FILE* pipe = popen(merged.c_str(), "r");
    CommandResult result;
    if (pipe == nullptr) {
        return result;
    }
    std::array<char, 4096U> buffer{};
    while (std::fgets(buffer.data(), static_cast<int>(buffer.size()), pipe) != nullptr) {
        result.text.append(buffer.data());
    }
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory,cert-env33-c)
    const int status = pclose(pipe);
    result.ok = (status == 0);
    return result;
}

// ---------------------------------------------------------- JSON 扫描 ---

// 返回紧随 `"key":` 之后的子串；key 不存在时返回空。
std::string_view after_key(std::string_view text, std::string_view key) noexcept {
    std::string pattern{"\""};
    pattern.append(key);
    pattern.append("\":");
    const std::size_t pos = text.find(pattern);
    if (pos == std::string_view::npos) {
        return {};
    }
    return text.substr(pos + pattern.size());
}

void skip_spaces(std::string_view text, std::size_t& cursor) noexcept {
    while ((cursor < text.size()) && (text.at(cursor) == ' ')) {
        ++cursor;
    }
}

bool scan_digits(std::string_view text, std::size_t& cursor) noexcept {
    const std::size_t begin = cursor;
    while ((cursor < text.size()) && (text.at(cursor) >= '0') && (text.at(cursor) <= '9')) {
        ++cursor;
    }
    return cursor > begin;
}

// 从 cursor 起解析无符号整数，cursor 前移到数字末尾之后。
bool scan_u64(std::string_view text, std::size_t& cursor, std::uint64_t& value) noexcept {
    skip_spaces(text, cursor);
    const std::size_t begin = cursor;
    if (!scan_digits(text, cursor)) {
        return false;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    const auto result = std::from_chars(text.data() + begin, text.data() + cursor, value);
    return result.ec == std::errc{};
}

// 从 cursor 起解析带符号整数（可带 '-'），cursor 前移到数字末尾之后。
bool scan_i64(std::string_view text, std::size_t& cursor, std::int64_t& value) noexcept {
    skip_spaces(text, cursor);
    const std::size_t begin = cursor;
    if ((cursor < text.size()) && (text.at(cursor) == '-')) {
        ++cursor;
    }
    if (!scan_digits(text, cursor)) {
        return false;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    const auto result = std::from_chars(text.data() + begin, text.data() + cursor, value);
    return result.ec == std::errc{};
}

// `"key":<uint>` 字段（值为 null 时返回 false）。
bool parse_u64_field(std::string_view text, std::string_view key, std::uint64_t& value) noexcept {
    const std::string_view rest = after_key(text, key);
    if (rest.empty() || (rest.at(0) == 'n')) {
        return false;
    }
    std::size_t cursor = 0U;
    return scan_u64(rest, cursor, value);
}

// `"key":true/false` 字段。
bool parse_bool_field(std::string_view text, std::string_view key, bool& value) noexcept {
    const std::string_view rest = after_key(text, key);
    if (rest.starts_with("true")) {
        value = true;
        return true;
    }
    if (rest.starts_with("false")) {
        value = false;
        return true;
    }
    return false;
}

// `"key":{...}` 花括号内的子串（levels / window 对象内部无嵌套对象）。
std::string_view object_span(std::string_view text, std::string_view key) noexcept {
    const std::string_view rest = after_key(text, key);
    if (rest.empty() || (rest.at(0) != '{')) {
        return {};
    }
    const std::size_t end = rest.find('}');
    if (end == std::string_view::npos) {
        return {};
    }
    return rest.substr(1U, end - 1U);
}

// 在 levels 对象子串里取通道 channel 的电平（键为十进制通道号字符串；
// 通道号 <= 15，按 引号+数字+引号+冒号 查找不会误配 "13": 之类的键）。
bool channel_level(std::string_view levels_text, unsigned channel, std::uint8_t& level) noexcept {
    std::string needle{"\""};
    append_number(needle, static_cast<std::uint64_t>(channel));
    needle.append("\":");
    const std::size_t pos = levels_text.find(needle);
    if (pos == std::string_view::npos) {
        return false;
    }
    std::uint64_t value = 0U;
    std::size_t cursor = pos + needle.size();
    if (!scan_u64(levels_text, cursor, value) || (value > 1ULL)) {
        return false;
    }
    level = static_cast<std::uint8_t>(value);
    return true;
}

// 解析 `"levels_at_from":{...}` 中所选各通道的电平（与 channels 同序）。
bool parse_levels(std::string_view text, const std::vector<unsigned>& channels,
                  std::vector<std::uint8_t>& levels) noexcept {
    const std::string_view span = object_span(text, "levels_at_from");
    if (span.empty()) {
        return false;
    }
    levels.clear();
    for (const unsigned channel : channels) {
        std::uint8_t level = 0U;
        if (!channel_level(span, channel, level)) {
            return false;
        }
        levels.push_back(level);
    }
    return true;
}

// 从 cursor 起解析一个边沿对象；cursor 前移到该对象 dir 字符串结束之后。
bool parse_one_edge(std::string_view array_text, std::size_t& cursor, Edge& edge) noexcept {
    const std::size_t t_pos = array_text.find(k_t_ns_key, cursor);
    if (t_pos == std::string_view::npos) {
        return false;
    }
    std::size_t value_cursor = t_pos + k_t_ns_key.size();
    if (!scan_i64(array_text, value_cursor, edge.t_ns)) {
        return false;
    }
    const std::size_t ch_pos = array_text.find(k_ch_key, value_cursor);
    if (ch_pos == std::string_view::npos) {
        return false;
    }
    std::uint64_t channel = 0U;
    std::size_t ch_cursor = ch_pos + k_ch_key.size();
    if (!scan_u64(array_text, ch_cursor, channel) || (channel > k_max_channel)) {
        return false;
    }
    edge.channel = static_cast<unsigned>(channel);
    const std::size_t dir_pos = array_text.find(k_dir_key, ch_cursor);
    if (dir_pos == std::string_view::npos) {
        return false;
    }
    const std::size_t dir_begin = dir_pos + k_dir_key.size();
    const std::size_t dir_end = array_text.find('"', dir_begin);
    if (dir_end == std::string_view::npos) {
        return false;
    }
    const std::string_view dir = array_text.substr(dir_begin, dir_end - dir_begin);
    if ((dir != "rising") && (dir != "falling")) {
        return false;
    }
    edge.rising = (dir == "rising");
    cursor = dir_end;
    return true;
}

// edges 数组：元素形如 {"t_ns":-500,"ch":0,"dir":"rising"}，内部无嵌套数组，
// 数组终止于第一个 ']'；循环停止后残留 "t_ns": 即视为格式错误。
bool parse_edges(std::string_view text, std::vector<Edge>& edges) noexcept {
    const std::string_view rest = after_key(text, "edges");
    if (rest.empty() || (rest.at(0) != '[')) {
        return false;
    }
    const std::size_t end = rest.find(']');
    if (end == std::string_view::npos) {
        return false;
    }
    const std::string_view array_text = rest.substr(0U, end);
    std::size_t cursor = 0U;
    while (true) {
        Edge edge{};
        if (!parse_one_edge(array_text, cursor, edge)) {
            break;
        }
        edges.push_back(edge);
    }
    return array_text.find(k_t_ns_key, cursor) == std::string_view::npos;
}

bool parse_inspect(const std::string& text, const std::vector<unsigned>& channels,
                   InspectReport& report) noexcept {
    report = InspectReport{};
    if (!parse_bool_field(text, "ok", report.command_ok) || !report.command_ok) {
        return false;
    }
    const std::string_view window = object_span(text, "window");
    if (window.empty()) {
        return false;
    }
    const bool has_from = parse_u64_field(window, "from_sample", report.from_sample);
    const bool has_to = parse_u64_field(window, "to_sample", report.to_sample);
    report.window_empty = !has_from || !has_to;
    if (!parse_bool_field(text, "truncated", report.truncated)) {
        return false;
    }
    if (!parse_u64_field(text, "total_edges_in_window", report.total_edges)) {
        return false;
    }
    if (!parse_edges(text, report.edges)) {
        return false;
    }
    return parse_levels(text, channels, report.levels_at_from);
}

// -------------------------------------------------- sigrok-cli 输出解析 ---

// `sigrok-cli --show` 的 "Samplerate: <n>[ Hz| kHz| MHz| GHz]" → Hz（须为整数 Hz）。
bool parse_samplerate(std::string_view text, std::uint64_t& value) noexcept {
    constexpr std::string_view k_label{"Samplerate:"};
    const std::size_t label_pos = text.find(k_label);
    if (label_pos == std::string_view::npos) {
        return false;
    }
    std::size_t cursor = label_pos + k_label.size();
    skip_spaces(text, cursor);
    const std::size_t begin = cursor;
    if (!scan_digits(text, cursor)) {
        return false;
    }
    if ((cursor < text.size()) && (text.at(cursor) == '.')) {
        return false; // 采样率档位均为整数 Hz，小数视为解析失败
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    const auto result = std::from_chars(text.data() + begin, text.data() + cursor, value);
    if (result.ec != std::errc{}) {
        return false;
    }
    const std::string_view unit = text.substr(cursor);
    if (unit.starts_with(" GHz")) {
        value *= 1000000000ULL;
    } else if (unit.starts_with(" MHz")) {
        value *= 1000000ULL;
    } else if (unit.starts_with(" kHz")) {
        value *= 1000ULL;
    }
    return true;
}

void parse_csv_row(std::string_view line, CsvGrid& grid, bool& row_ok) noexcept {
    std::size_t start = 0U;
    for (std::size_t column = 0U; column < grid.columns; ++column) {
        const std::size_t comma = line.find(',', start);
        const bool last = (column + 1U) == grid.columns;
        if ((comma == std::string_view::npos) && !last) {
            row_ok = false;
            return;
        }
        const std::string_view token = (comma == std::string_view::npos)
                                           ? line.substr(start)
                                           : line.substr(start, comma - start);
        if ((token != "0") && (token != "1")) {
            row_ok = false;
            return;
        }
        grid.cells.push_back(static_cast<std::uint8_t>(token == "1" ? 1U : 0U));
        if (comma == std::string_view::npos) {
            break;
        }
        start = comma + 1U;
    }
    ++grid.rows;
}

// csv:header=false 输出：跳过 ';' 注释、"logic…" 类型行与 "META" 行，
// 其余每行一个采样（列顺序 = -C 给定顺序）。坏行清空整个网格并返回。
CsvGrid parse_sigrok_csv(const std::string& text, std::size_t columns) noexcept {
    CsvGrid grid;
    grid.columns = columns;
    std::size_t pos = 0U;
    while (pos < text.size()) {
        const std::size_t end = text.find('\n', pos);
        const std::string_view whole{text};
        std::string_view line = (end == std::string::npos)
                                    ? whole.substr(pos)
                                    : whole.substr(pos, end - pos);
        if (!line.empty() && (line.back() == '\r')) {
            line.remove_suffix(1U);
        }
        const bool skip = line.empty() || line.starts_with(';') || line.starts_with("logic") ||
                          line.starts_with("META");
        if (!skip) {
            bool row_ok = true;
            parse_csv_row(line, grid, row_ok);
            if (!row_ok) {
                grid.rows = 0U;
                grid.cells.clear();
                return grid;
            }
        }
        if (end == std::string::npos) {
            break;
        }
        pos = end + 1U;
    }
    return grid;
}

// ------------------------------------------------------------ 比对逻辑 ---

struct EdgeScan {
    const CsvGrid* grid{nullptr};
    const std::vector<unsigned>* channels{nullptr};
    const std::vector<std::uint8_t>* prev_levels{nullptr}; // 窗口前一采样电平，可为 null
    const Inputs* inputs{nullptr};
    std::uint64_t start_sample{0ULL};
    bool have_prev{false};
};

// 由 CSV 逐采样电平重构边沿：采样升序、同采样内通道升序，与 inspect 的
// (t_ns, ch) 排序一致。from_sample == 0 时无前一采样（与 inspect 相同，
// 不产生首样本边沿）。
void collect_edges(const EdgeScan& scan, std::vector<Edge>& edges) noexcept {
    edges.clear();
    const CsvGrid& grid = *scan.grid;
    for (std::size_t row = 0U; row < grid.rows; ++row) {
        for (std::size_t slot = 0U; slot < scan.channels->size(); ++slot) {
            const std::size_t index = (row * grid.columns) + slot;
            const std::uint8_t level = grid.cells.at(index);
            bool changed = false;
            if (row > 0U) {
                changed = level != grid.cells.at(index - grid.columns);
            } else if (scan.have_prev) {
                changed = level != scan.prev_levels->at(slot);
            }
            if (changed) {
                const std::uint64_t sample = scan.start_sample + row;
                const std::int64_t t_ns =
                    (static_cast<std::int64_t>(sample) -
                     static_cast<std::int64_t>(scan.inputs->trigger_idx)) *
                    scan.inputs->period_ns;
                edges.push_back(Edge{
                    .t_ns = t_ns,
                    .channel = scan.channels->at(slot),
                    .rising = level == 1U,
                });
            }
        }
    }
}

// 逐条比对；不一致时给出首个不一致位置。
bool edges_match(const std::vector<Edge>& got, const std::vector<Edge>& want,
                 std::size_t& mismatch_index) noexcept {
    if (got.size() != want.size()) {
        mismatch_index = 0U;
        return false;
    }
    for (std::size_t index = 0U; index < want.size(); ++index) {
        const Edge& left = got.at(index);
        const Edge& right = want.at(index);
        if ((left.t_ns != right.t_ns) || (left.channel != right.channel) ||
            (left.rising != right.rising)) {
            mismatch_index = index;
            return false;
        }
    }
    return true;
}

// --------------------------------------------------------- 子流程步骤 ---

std::string quoted(const std::string& path) noexcept {
    std::string text{"\""};
    text.append(path);
    text.push_back('"');
    return text;
}

std::string channel_list(const std::vector<unsigned>& channels) noexcept {
    std::string text;
    for (std::size_t index = 0U; index < channels.size(); ++index) {
        if (index > 0U) {
            text.push_back(',');
        }
        append_number(text, static_cast<std::uint64_t>(channels.at(index)));
    }
    return text;
}

std::string probe_list(const std::vector<unsigned>& channels) noexcept {
    std::string text;
    for (std::size_t index = 0U; index < channels.size(); ++index) {
        if (index > 0U) {
            text.push_back(',');
        }
        text.push_back('D');
        append_number(text, static_cast<std::uint64_t>(channels.at(index)));
    }
    return text;
}

bool parse_int_arg(std::string_view text, std::int64_t& value) noexcept {
    std::size_t cursor = 0U;
    return scan_i64(text, cursor, value) && (cursor == text.size());
}

bool parse_uint_arg(std::string_view text, std::uint64_t& value) noexcept {
    std::size_t cursor = 0U;
    return scan_u64(text, cursor, value) && (cursor == text.size());
}

bool parse_channels_arg(std::string_view text, std::vector<unsigned>& channels) noexcept {
    channels.clear();
    std::size_t start = 0U;
    while (start <= text.size()) {
        const std::size_t comma = text.find(',', start);
        const std::string_view token = (comma == std::string_view::npos)
                                           ? text.substr(start)
                                           : text.substr(start, comma - start);
        std::uint64_t channel = 0U;
        std::size_t cursor = 0U;
        if (!scan_u64(token, cursor, channel) || (cursor != token.size()) ||
            (channel > k_max_channel)) {
            return false;
        }
        if (!channels.empty() && (channel <= static_cast<std::uint64_t>(channels.back()))) {
            return false; // 必须严格升序（保证 CSV 列序 = 通道升序）
        }
        channels.push_back(static_cast<unsigned>(channel));
        if (comma == std::string_view::npos) {
            break;
        }
        start = comma + 1U;
    }
    return !channels.empty();
}

bool parse_inputs(const std::vector<std::string_view>& args, Inputs& inputs) noexcept {
    if (args.size() != (k_arg_count - 1U)) {
        return false;
    }
    inputs.cli = std::string{args.at(0U)};
    inputs.sigrok = std::string{args.at(1U)};
    inputs.bin = std::string{args.at(2U)};
    inputs.export_file = std::string{args.at(3U)};
    const std::string_view from_arg = args.at(4U);
    const std::string_view to_arg = args.at(5U);
    const std::string_view channels_arg = args.at(6U);
    const std::string_view rate_arg = args.at(7U);
    const std::string_view trigger_arg = args.at(8U);

    std::uint64_t rate_hz = 0ULL;
    std::uint64_t trigger_idx = 0ULL;
    if (!parse_int_arg(from_arg, inputs.from_ns) || !parse_int_arg(to_arg, inputs.to_ns) ||
        !parse_channels_arg(channels_arg, inputs.channels) || !parse_uint_arg(rate_arg, rate_hz) ||
        !parse_uint_arg(trigger_arg, trigger_idx) || (rate_hz == 0ULL) ||
        ((k_ns_per_s % rate_hz) != 0ULL)) {
        return false;
    }
    inputs.rate_hz = rate_hz;
    inputs.trigger_idx = trigger_idx;
    inputs.period_ns = static_cast<std::int64_t>(k_ns_per_s / rate_hz);
    return inputs.from_ns <= inputs.to_ns;
}

// atk-cli inspect（--limit 10000 --json）并解析。
bool run_inspect(const Inputs& inputs, std::int64_t from_ns, std::int64_t to_ns,
                 InspectReport& report) noexcept {
    std::string command{inputs.cli};
    command.append(" inspect --in ").append(quoted(inputs.bin));
    command.append(" --from ").append(std::to_string(from_ns)).append("ns");
    command.append(" --to ").append(std::to_string(to_ns)).append("ns");
    command.append(" --channels ").append(channel_list(inputs.channels));
    command.append(" --limit ").append(std::to_string(k_inspect_limit));
    command.append(" --json");
    put_line(std::string{"cmd: "} + command);
    const CommandResult result = run_command(command);
    if (!result.ok) {
        fail_line("inspect command failed; output: " + result.text);
        return false;
    }
    return parse_inspect(result.text, inputs.channels, report);
}

bool check_inspect(const Inputs& inputs, const InspectReport& report) noexcept {
    if (report.window_empty) {
        fail_line("inspect window is empty");
        return false;
    }
    if (report.truncated) {
        fail_line("inspect reported truncated=true (window has more than --limit edges)");
        return false;
    }
    if (report.edges.size() != report.total_edges) {
        fail_line("edges size != total_edges_in_window (limit clipped?)");
        return false;
    }
    if (report.levels_at_from.size() != inputs.channels.size()) {
        fail_line("levels_at_from missing selected channels");
        return false;
    }
    return true;
}

bool check_samplerate(const Inputs& inputs) noexcept {
    std::string command{inputs.sigrok};
    command.append(" -i ").append(quoted(inputs.export_file)).append(" --show");
    put_line(std::string{"cmd: "} + command);
    const CommandResult result = run_command(command);
    if (!result.ok) {
        fail_line("sigrok --show failed; output: " + result.text);
        return false;
    }
    std::uint64_t samplerate = 0ULL;
    if (!parse_samplerate(result.text, samplerate)) {
        fail_line("cannot parse Samplerate from sigrok --show");
        return false;
    }
    if (samplerate != inputs.rate_hz) {
        std::string message{"sigrok --show samplerate "};
        append_number(message, samplerate);
        message.append(" != capture rate ");
        append_number(message, inputs.rate_hz);
        fail_line(message);
        return false;
    }
    return true;
}

bool read_csv_grid(const Inputs& inputs, CsvGrid& grid) noexcept {
    std::string command{inputs.sigrok};
    command.append(" -i ").append(quoted(inputs.export_file));
    command.append(" -C ").append(probe_list(inputs.channels));
    command.append(" -O csv:header=false");
    put_line(std::string{"cmd: "} + command);
    const CommandResult result = run_command(command);
    if (!result.ok) {
        fail_line("sigrok csv readback failed; output: " + result.text);
        return false;
    }
    grid = parse_sigrok_csv(result.text, inputs.channels.size());
    if ((grid.rows == 0U) || (grid.cells.size() != (grid.rows * grid.columns))) {
        fail_line("csv readback has no/invalid sample rows");
        return false;
    }
    return true;
}

bool check_first_row(const Inputs& inputs, const CsvGrid& grid,
                     const InspectReport& report) noexcept {
    for (std::size_t slot = 0U; slot < inputs.channels.size(); ++slot) {
        if (grid.cells.at(slot) != report.levels_at_from.at(slot)) {
            fail_line("csv first row != inspect levels_at_from");
            return false;
        }
    }
    return true;
}

bool run_prev_probe(const Inputs& inputs, const InspectReport& report,
                    std::vector<std::uint8_t>& prev_levels) noexcept {
    InspectReport probe;
    if (!run_inspect(inputs, inputs.from_ns - inputs.period_ns, inputs.from_ns - inputs.period_ns,
                     probe)) {
        return false;
    }
    if (probe.window_empty || (probe.from_sample != (report.from_sample - 1ULL))) {
        fail_line("predecessor probe window mismatch");
        return false;
    }
    prev_levels = probe.levels_at_from;
    return true;
}

void report_mismatch(const std::vector<Edge>& got, const std::vector<Edge>& want,
                     std::size_t mismatch_index) noexcept {
    std::string message{"edge mismatch at index "};
    append_number(message, static_cast<std::uint64_t>(mismatch_index));
    message.append(": sigrok=");
    if (mismatch_index < got.size()) {
        append_edge(message, got.at(mismatch_index));
    } else {
        message.append("<none>");
    }
    message.append(" inspect=");
    if (mismatch_index < want.size()) {
        append_edge(message, want.at(mismatch_index));
    } else {
        message.append("<none>");
    }
    fail_line(message);
}

// 主比对：inspect ↔ sigrok 读回，逐边沿 1:1。
bool compare_export(const Inputs& inputs) noexcept {
    InspectReport report;
    if (!run_inspect(inputs, inputs.from_ns, inputs.to_ns, report) ||
        !check_inspect(inputs, report)) {
        return false;
    }
    if (!check_samplerate(inputs)) {
        return false;
    }
    CsvGrid grid;
    if (!read_csv_grid(inputs, grid) || !check_first_row(inputs, grid, report)) {
        return false;
    }
    const std::uint64_t expect_rows = (report.to_sample - report.from_sample) + 1ULL;
    if (static_cast<std::uint64_t>(grid.rows) != expect_rows) {
        std::string message{"csv rows "};
        append_number(message, static_cast<std::uint64_t>(grid.rows));
        message.append(" != window samples ");
        append_number(message, expect_rows);
        fail_line(message);
        return false;
    }
    std::vector<std::uint8_t> prev_levels;
    bool have_prev = false;
    if (report.from_sample > 0ULL) {
        if (!run_prev_probe(inputs, report, prev_levels)) {
            return false;
        }
        have_prev = true;
    }
    const EdgeScan scan{
        .grid = &grid,
        .channels = &inputs.channels,
        .prev_levels = &prev_levels,
        .inputs = &inputs,
        .start_sample = report.from_sample,
        .have_prev = have_prev,
    };
    std::vector<Edge> got;
    collect_edges(scan, got);
    std::size_t mismatch_index = 0U;
    if (!edges_match(got, report.edges, mismatch_index)) {
        report_mismatch(got, report.edges, mismatch_index);
        return false;
    }
    std::string message{"PASS: window_samples="};
    append_number(message, expect_rows);
    message.append(" edges_matched=");
    append_number(message, static_cast<std::uint64_t>(report.edges.size()));
    message.append(" samplerate_ok=true channels=");
    message.append(channel_list(inputs.channels));
    put_line(message);
    return true;
}

} // namespace

int main(int argc, char* argv[]) {
    std::vector<std::string_view> args;
    args.reserve(static_cast<std::size_t>((argc > 1) ? (argc - 1) : 0));
    for (int index = 1; index < argc; ++index) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        args.emplace_back(argv[index]);
    }
    Inputs inputs;
    if (!parse_inputs(args, inputs)) {
        put_line("usage: hil_export_edge_compare <atk-cli> <sigrok-cli> <capture.bin> "
                 "<export-file> <from_ns> <to_ns> <channels> <rate_hz> "
                 "<trigger_sample_index>");
        return 2;
    }
    const bool pass = compare_export(inputs);
    put_line(pass ? "VERDICT: PASS" : "VERDICT: FAIL");
    return pass ? 0 : 1;
}
