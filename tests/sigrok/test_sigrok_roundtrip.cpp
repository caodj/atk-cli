// ============================================================================
// sigrok-cli 集成测试（Gate 3：SPEC §8 Gate 3 导出验收 C3/C4）
//
// 端到端路径（全部走真实进程，不用 mock）：
//   C++ 随机生成合法波形 -> 真实 storage writer 落盘 .bin + .meta.json
//   -> 子进程调用 atk-cli export 导出 vcd / .sr -> 子进程调用 sigrok-cli：
//
// - 读回（C3）：随机速率（SPEC §4.6 表）、随机通道子集（含非连续与 >= 8）、随机
//   --from/--to 窗口；断言 `sigrok-cli -i <file> --show` 的采样率等于源，
//   `-O csv:header=false` 的逐采样逐通道数据等于源 .bin 窗口内容；
//   另含一个 > 4 MiB 分片的 .sr 读回用例（多 logic-1-N 分片连续性）。
// - 解码（C4）：UART（8N1）、I2C（START/ACK/STOP）、SPI（CPOL/CPHA 四模式、
//   CS 低有效）各若干轮随机波形，vcd 与 .sr 双格式解码结果与生成源完全一致；
//   失败前会打印随机种子（可用 argv[1] 复现）。
//
// sigrok-cli 为测试期专用工具：CMake configure 期用 find_program 定位；
// 未找到时本测试以 SKIP_RETURN_CODE 退出（ctest 记为 Skipped，绝不记为 PASS）。
// 不引入新的构建/运行期依赖；Python 亦非测试依赖。子进程经 <cstdio> popen。
// ============================================================================

#include "check.hpp"
#include "proto/constants.hpp"
#include "proto/transpose.hpp"
#include "storage/capture_writer.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <functional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifndef ATK_SIGROK_ATK_CLI
#error "ATK_SIGROK_ATK_CLI must be defined (path to the atk-cli binary)"
#endif

#ifndef ATK_SIGROK_CLI
#define ATK_SIGROK_CLI ""
#endif

namespace {

constexpr const char* k_atk_cli = ATK_SIGROK_ATK_CLI;
constexpr const char* k_sigrok_cli = ATK_SIGROK_CLI;

constexpr int k_skip_exit_code = 125;      // ctest SKIP_RETURN_CODE（见 tests/CMakeLists.txt）
constexpr unsigned k_readback_iterations = 5U;
constexpr unsigned k_decode_iterations = 4U;
// SPEC §4.6 采样率档位（表 4.6；period_ns = 1e9 / rate 均为精确整数纳秒）。
constexpr std::array<std::uint64_t, 12U> k_rate_table = {
    1000000ULL,  2000000ULL,  4000000ULL,  5000000ULL,  10000000ULL, 20000000ULL,
    25000000ULL, 40000000ULL, 50000000ULL, 100000000ULL, 200000000ULL, 250000000ULL,
};

// ============================================================================
// 随机源（种子在 main 打印，失败时可用 argv[1] 复现）
// ============================================================================

[[nodiscard]] std::uint64_t pick_below(std::mt19937_64& rng, std::uint64_t bound) {
    atk::test::check(bound >= 1ULL, "pick_below bound must be positive");
    std::uniform_int_distribution<std::uint64_t> distribution(0ULL, bound - 1ULL);
    return distribution(rng);
}

[[nodiscard]] std::uint8_t pick_byte(std::mt19937_64& rng) {
    std::uniform_int_distribution<unsigned> distribution(0U, 255U);
    return static_cast<std::uint8_t>(distribution(rng));
}

// 升序、无重复地取 count 个通道号（含 >= 8 与非连续组合）。
[[nodiscard]] std::vector<std::uint8_t> pick_channels(std::mt19937_64& rng, std::size_t count) {
    std::vector<std::uint8_t> channels;
    channels.reserve(atk::proto::k_channel_count);
    for (unsigned value = 0U; value < atk::proto::k_channel_count; ++value) {
        channels.push_back(static_cast<std::uint8_t>(value));
    }
    std::shuffle(channels.begin(), channels.end(), rng);
    channels.resize(count);
    std::ranges::sort(channels);
    return channels;
}

// ============================================================================
// 子进程调用（sigrok-cli 与 atk-cli 均为真实进程；<cstdio> popen）
// ============================================================================

struct CommandOutput {
    bool ok{false};
    std::string text;
};

CommandOutput run_command(const std::string& command) {
    std::string merged = command;
    merged.append(" 2>&1");
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory,bugprone-command-processor,cert-env33-c)
    std::FILE* pipe = popen(merged.c_str(), "r");
    atk::test::check(pipe != nullptr, "popen succeeds");
    CommandOutput result;
    std::array<char, 4096U> buffer{};
    while (std::fgets(buffer.data(), static_cast<int>(buffer.size()), pipe) != nullptr) {
        result.text.append(buffer.data());
    }
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory,cert-env33-c)
    const int status = pclose(pipe);
    result.ok = (status == 0);
    return result;
}

CommandOutput run_sigrok(const std::string& args) {
    std::string command{k_sigrok_cli};
    command.append(args);
    return run_command(command);
}

[[nodiscard]] std::string quoted(const std::filesystem::path& path) {
    return "\"" + path.string() + "\"";
}

// 调用被测 atk-cli 导出（extra_args 形如 " --from ..ns --to ..ns"）。
void run_export(const std::filesystem::path& bin_path, std::string_view format,
                const std::filesystem::path& out_path, const std::string& extra_args) {
    std::string command{k_atk_cli};
    command.append(" export --in ").append(quoted(bin_path));
    command.append(" --format ").append(format);
    command.append(" --out ").append(quoted(out_path));
    command.append(" --json");
    command.append(extra_args);
    const CommandOutput result = run_command(command);
    const std::string label =
        "atk-cli export " + std::string{format} + " succeeds; output: " + result.text;
    atk::test::check(result.ok, label.c_str());
}

void check_command(const CommandOutput& result, const std::string& label) {
    const std::string message = label + "; output: " + result.text;
    atk::test::check(result.ok, message.c_str());
}

// ============================================================================
// 合成捕获落盘（真实 storage writer：转置 + SHA-256 + 原子 .bin/.meta.json）
// ============================================================================

void write_capture(const std::filesystem::path& bin_path, const std::vector<std::uint16_t>& words,
                   std::uint64_t sample_rate_hz, std::uint64_t trigger_idx,
                   const std::vector<std::uint8_t>& enabled) {
    const auto byte_len = static_cast<std::size_t>((words.size() + 7ULL) / 8ULL);
    std::array<atk::proto::ChannelBitStream, atk::proto::k_channel_count> streams{};
    std::vector<std::vector<std::uint8_t>> backing(enabled.size());
    std::size_t slot = 0U;
    for (const std::uint8_t channel : enabled) {
        backing.at(slot).assign(byte_len, 0U);
        streams.at(channel) = {.bytes = backing.at(slot), .bit_offset = 0U, .enabled = true};
        ++slot;
    }
    for (std::size_t index = 0U; index < words.size(); ++index) {
        const auto word = static_cast<unsigned>(words.at(index));
        std::size_t cur = 0U;
        for (const std::uint8_t channel : enabled) {
            if (((word >> channel) & 1U) != 0U) {
                auto& bits = backing.at(cur);
                bits.at(index >> 3U) =
                    static_cast<std::uint8_t>(bits.at(index >> 3U) | (1U << (index & 7U)));
            }
            ++cur;
        }
    }
    const bool triggered = (trigger_idx != 0ULL);
    const atk::storage::CaptureMetaParams meta{
        .sample_rate_hz = sample_rate_hz,
        .captured_samples = words.size(),
        .trigger_sample_index = trigger_idx,
        .triggered = triggered,
        .hardware_trigger = triggered,
        .enabled_channels = enabled,
        .threshold_v = 1.65,
        .actual_threshold_v = 1.7,
        .mode = atk::proto::CaptureMode::buffer,
        .rle_enabled = false,
        .overflow = false,
        .device =
            {
                .model = "ATK-DL16",
                .level = 0U,
                .mcu_fw = "2.3",
                .fpga_fw = "1.20",
                .usb = "2.0",
                .usb_path = "replay",
            },
        .timestamp_utc = "2026-12-02T12:00:00Z",
        .atk_cli_version = "0.1.0",
    };
    std::vector<std::uint16_t> chunk(1024U);
    const auto written = atk::storage::write_capture_files(bin_path.string(), streams, meta, chunk);
    atk::test::check(written.has_value(), "write_capture_files succeeds");
}

// ============================================================================
// sigrok-cli 输出解析
// ============================================================================

void for_each_line(std::string_view text,
                   const std::function<void(std::string_view)>& visit) {
    std::size_t pos = 0U;
    while (pos < text.size()) {
        const std::size_t end = text.find('\n', pos);
        std::string_view line =
            (end == std::string_view::npos) ? text.substr(pos) : text.substr(pos, end - pos);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1U);
        }
        visit(line);
        if (end == std::string_view::npos) {
            break;
        }
        pos = end + 1U;
    }
}

std::uint8_t hex_digit_value(char digit) {
    const auto value = static_cast<unsigned>(static_cast<unsigned char>(digit));
    if ((digit >= '0') && (digit <= '9')) {
        return static_cast<std::uint8_t>(value - static_cast<unsigned>('0'));
    }
    if ((digit >= 'A') && (digit <= 'F')) {
        return static_cast<std::uint8_t>(10U + value - static_cast<unsigned>('A'));
    }
    if ((digit >= 'a') && (digit <= 'f')) {
        return static_cast<std::uint8_t>(10U + value - static_cast<unsigned>('a'));
    }
    atk::test::check(false, "annotation hex digit is valid");
    return 0U;
}

std::uint8_t parse_hex_byte(std::string_view token) {
    atk::test::check(token.size() == 2U, "annotation byte is two hex digits");
    return static_cast<std::uint8_t>((16U * hex_digit_value(token.at(0U))) +
                                     hex_digit_value(token.at(1U)));
}

// 行形如 "<prefix>-<n>: <text>"，返回 ": " 之后的文本；不匹配返回空。
[[nodiscard]] std::string_view annotation_rest(std::string_view line, std::string_view prefix) {
    if (!line.starts_with(prefix)) {
        return {};
    }
    const std::size_t dash = prefix.size();
    if ((line.size() <= dash) || (line.at(dash) != '-')) {
        return {};
    }
    const std::size_t colon = line.find(':', dash);
    if (colon == std::string_view::npos) {
        return {};
    }
    std::size_t rest = colon + 1U;
    while ((rest < line.size()) && (line.at(rest) == ' ')) {
        ++rest;
    }
    return line.substr(rest);
}

[[nodiscard]] std::vector<std::uint8_t> parse_hex_annotations(const std::string& text,
                                                              std::string_view prefix) {
    std::vector<std::uint8_t> bytes;
    for_each_line(text, [&bytes, prefix](std::string_view line) {
        const std::string_view rest = annotation_rest(line, prefix);
        if (!rest.empty()) {
            bytes.push_back(parse_hex_byte(rest));
        }
    });
    return bytes;
}

// `sigrok-cli -i <file> --show` 的 "Samplerate: <n>[ Hz| kHz| MHz| GHz]" 解析为 Hz。
std::uint64_t parse_samplerate_hz(const std::string& text) {
    constexpr std::string_view k_label = "Samplerate:";
    const std::size_t label_pos = text.find(k_label);
    atk::test::check(label_pos != std::string::npos, "sigrok --show prints Samplerate");
    std::size_t cursor = label_pos + k_label.size();
    while ((cursor < text.size()) && (text.at(cursor) == ' ')) {
        ++cursor;
    }
    const std::size_t digits_begin = cursor;
    std::uint64_t value = 0ULL;
    while ((cursor < text.size()) && (text.at(cursor) >= '0') && (text.at(cursor) <= '9')) {
        const auto digit = static_cast<std::uint64_t>(static_cast<unsigned char>(text.at(cursor)));
        value = (value * 10ULL) + (digit - static_cast<std::uint64_t>('0'));
        ++cursor;
    }
    atk::test::check(cursor > digits_begin, "samplerate has digits");
    atk::test::check((cursor >= text.size()) || (text.at(cursor) != '.'),
                     "samplerate is an integer number of Hz");
    const std::string_view unit = std::string_view{text}.substr(cursor);
    if (unit.starts_with(" GHz")) {
        return value * 1000000000ULL;
    }
    if (unit.starts_with(" MHz")) {
        return value * 1000000ULL;
    }
    if (unit.starts_with(" kHz")) {
        return value * 1000ULL;
    }
    return value;
}

// csv:header=false 输出：跳过 ';' 注释、"logic,logic" 类型行与 "META" 行后，
// 余下每行为一个采样（列顺序 = 通道升序）。
struct CsvGrid {
    std::size_t columns{0U};
    std::size_t rows{0U};
    std::vector<std::uint8_t> cells; // 行优先
};

void parse_csv_row(std::string_view line, CsvGrid& grid) {
    std::size_t start = 0U;
    for (std::size_t column = 0U; column < grid.columns; ++column) {
        const std::size_t comma = line.find(',', start);
        const bool last = (column + 1U) == grid.columns;
        if ((comma == std::string_view::npos) && !last) {
            atk::test::check(false, "csv row has all columns");
        }
        const std::string_view token =
            (comma == std::string_view::npos) ? line.substr(start) : line.substr(start, comma - start);
        atk::test::check((token == "0") || (token == "1"), "csv token is a bit value");
        grid.cells.push_back(static_cast<std::uint8_t>(token == "1" ? 1U : 0U));
        if (comma == std::string_view::npos) {
            break;
        }
        start = comma + 1U;
    }
    ++grid.rows;
}

CsvGrid parse_sigrok_csv(const std::string& text, std::size_t expect_columns) {
    CsvGrid grid;
    grid.columns = expect_columns;
    for_each_line(text, [&grid](std::string_view line) {
        const bool skip = line.empty() || line.starts_with(';') || line.starts_with("logic") ||
                          line.starts_with("META");
        if (!skip) {
            parse_csv_row(line, grid);
        }
    });
    return grid;
}

// ============================================================================
// 读回测试（C3）
// ============================================================================

struct ReadbackCase {
    std::vector<std::uint16_t> words;
    std::vector<std::uint8_t> enabled;
    std::vector<std::uint8_t> export_channels;
    std::uint64_t sample_rate_hz{0ULL};
    std::uint64_t period_ns{0ULL};
    std::uint64_t trigger_idx{0ULL};
    std::uint64_t from_sample{0ULL};
    std::uint64_t to_sample{0ULL};
};

void fill_readback_words(std::vector<std::uint16_t>& words, std::mt19937_64& rng,
                         const std::vector<std::uint8_t>& channels, std::uint64_t count) {
    words.assign(static_cast<std::size_t>(count), 0U);
    for (const std::uint8_t channel : channels) {
        const std::uint64_t period = 2ULL + pick_below(rng, 100ULL);
        for (std::uint64_t index = 0ULL; index < count; ++index) {
            if (((index / period) & 1ULL) != 0ULL) {
                auto& word = words.at(static_cast<std::size_t>(index));
                word = static_cast<std::uint16_t>(word | (1U << channel));
            }
        }
    }
}

ReadbackCase make_readback_case(std::mt19937_64& rng) {
    ReadbackCase cs;
    cs.sample_rate_hz = k_rate_table.at(pick_below(rng, k_rate_table.size()));
    cs.period_ns = 1000000000ULL / cs.sample_rate_hz;
    const auto count = 1000ULL + pick_below(rng, 3000ULL);
    cs.trigger_idx = pick_below(rng, count / 2ULL);
    cs.enabled = pick_channels(rng, static_cast<std::size_t>(1ULL + pick_below(rng, 4ULL)));
    const bool has_high = std::ranges::any_of(cs.enabled,
                                              [](std::uint8_t channel) { return channel >= 8U; });
    if (!has_high) {
        // 保证覆盖通道号 >= 8（.sr unitsize 2 / probe 位映射路径）。
        cs.enabled.back() = static_cast<std::uint8_t>(8U + pick_below(rng, 8ULL));
        std::ranges::sort(cs.enabled);
    }
    cs.from_sample = pick_below(rng, count);
    cs.to_sample = cs.from_sample + pick_below(rng, count - cs.from_sample);
    cs.export_channels = cs.enabled;
    if (cs.export_channels.size() >= 2U) {
        std::shuffle(cs.export_channels.begin(), cs.export_channels.end(), rng);
        cs.export_channels.resize(
            static_cast<std::size_t>(1ULL + pick_below(rng, cs.export_channels.size() - 1ULL)));
        std::ranges::sort(cs.export_channels);
    }
    fill_readback_words(cs.words, rng, cs.enabled, count);
    return cs;
}

[[nodiscard]] std::string channel_csv_arg(const std::vector<std::uint8_t>& channels) {
    std::string out;
    for (const std::uint8_t channel : channels) {
        if (!out.empty()) {
            out.push_back(',');
        }
        out.push_back('D');
        out.append(std::to_string(channel));
    }
    return out;
}

[[nodiscard]] std::string window_args(const ReadbackCase& cs) {
    const auto period = static_cast<std::int64_t>(cs.period_ns);
    const auto t0 = static_cast<std::int64_t>(cs.trigger_idx);
    const std::int64_t from_ns = (static_cast<std::int64_t>(cs.from_sample) - t0) * period;
    const std::int64_t to_ns = (static_cast<std::int64_t>(cs.to_sample) - t0) * period;
    std::string out;
    out.append(" --from ").append(std::to_string(from_ns)).append("ns");
    out.append(" --to ").append(std::to_string(to_ns)).append("ns");
    return out;
}

void check_export_readback(const std::filesystem::path& file, const ReadbackCase& cs) {
    const CommandOutput show = run_sigrok(" -i " + quoted(file) + " --show");
    check_command(show, "sigrok --show succeeds");
    atk::test::check(parse_samplerate_hz(show.text) == cs.sample_rate_hz,
                     "readback sample rate equals source");

    const CommandOutput csv = run_sigrok(" -i " + quoted(file) + " -C " +
                                         channel_csv_arg(cs.export_channels) + " -O csv:header=false");
    check_command(csv, "sigrok csv readback succeeds");
    const CsvGrid grid = parse_sigrok_csv(csv.text, cs.export_channels.size());
    const auto expected_rows = static_cast<std::size_t>((cs.to_sample - cs.from_sample) + 1ULL);
    atk::test::check(grid.rows == expected_rows, "readback row count equals window length");
    for (std::size_t row = 0U; row < grid.rows; ++row) {
        const auto word = static_cast<unsigned>(
            cs.words.at(static_cast<std::size_t>(cs.from_sample) + row));
        for (std::size_t column = 0U; column < grid.columns; ++column) {
            const auto expected =
                static_cast<std::uint8_t>((word >> cs.export_channels.at(column)) & 1U);
            atk::test::check(
                grid.cells.at((row * grid.columns) + column) == expected,
                "readback sample matches source .bin in window");
        }
    }
}

void run_readback_scenarios(std::mt19937_64& rng, const std::filesystem::path& dir) {
    const std::filesystem::path bin_path = dir / "readback.bin";
    for (unsigned iteration = 0U; iteration < k_readback_iterations; ++iteration) {
        const ReadbackCase cs = make_readback_case(rng);
        write_capture(bin_path, cs.words, cs.sample_rate_hz, cs.trigger_idx, cs.enabled);
        const std::string window = window_args(cs);
        const std::filesystem::path vcd_path = dir / "readback.vcd";
        run_export(bin_path, "vcd", vcd_path, window);
        check_export_readback(vcd_path, cs);
        const std::filesystem::path sr_path = dir / "readback.sr";
        run_export(bin_path, "sr", sr_path, window);
        check_export_readback(sr_path, cs);
    }
}

// > 4 MiB 采样数据的 .sr 读回（多个 logic-1-N 分片，unitsize 2）。
void run_big_sr_scenario(const std::filesystem::path& dir) {
    constexpr std::uint64_t k_samples = 3000000ULL;
    ReadbackCase cs;
    cs.sample_rate_hz = 250000000ULL;
    cs.period_ns = 4ULL;
    cs.enabled = {0U, 3U, 9U};
    cs.export_channels = cs.enabled;
    cs.to_sample = k_samples - 1ULL;
    cs.words.reserve(static_cast<std::size_t>(k_samples));
    for (std::uint64_t index = 0ULL; index < k_samples; ++index) {
        const auto bit = [](std::uint64_t period, std::uint64_t position) {
            return ((position / period) & 1ULL) != 0ULL;
        };
        auto word = static_cast<std::uint16_t>(bit(3ULL, index) ? (1U << 0U) : 0U);
        word = static_cast<std::uint16_t>(word | (bit(7ULL, index) ? (1U << 3U) : 0U));
        word = static_cast<std::uint16_t>(word | (bit(11ULL, index) ? (1U << 9U) : 0U));
        cs.words.push_back(word);
    }
    atk::test::check((cs.words.size() * 2ULL) > 4194304ULL,
                     "big sr case sample data exceeds one 4 MiB chunk");
    const std::filesystem::path bin_path = dir / "big.bin";
    write_capture(bin_path, cs.words, cs.sample_rate_hz, 0ULL, cs.enabled);
    const std::filesystem::path sr_path = dir / "big.sr";
    run_export(bin_path, "sr", sr_path, "");
    check_export_readback(sr_path, cs);
}

// ============================================================================
// 波形生成与解码测试（C4）
// ============================================================================

struct UartCase {
    std::vector<std::uint16_t> words;
    std::vector<std::uint8_t> wires;
    std::vector<std::uint8_t> payload;
    std::uint64_t sample_rate_hz{0ULL};
    unsigned baud{0U};
    std::uint8_t rx_channel{0U};
};

// UART 8N1（空闲高）：start(0) + 8 数据位（LSB 在先）+ stop(1)，两端各留 1 bit 空闲。
void append_uart_words(std::vector<std::uint16_t>& words, std::uint8_t channel,
                       const std::vector<std::uint8_t>& payload, std::size_t samples_per_bit) {
    const auto idle_word = static_cast<std::uint16_t>(1U << channel);
    const auto emit = [&words, samples_per_bit](std::uint16_t word) {
        for (std::size_t step = 0U; step < samples_per_bit; ++step) {
            words.push_back(word);
        }
    };
    emit(idle_word);
    for (const std::uint8_t byte : payload) {
        for (unsigned bit_select = 0U; bit_select < 10U; ++bit_select) {
            unsigned bit_value = 1U;
            if (bit_select == 0U) {
                bit_value = 0U; // start
            } else if (bit_select != 9U) {
                bit_value = (static_cast<unsigned>(byte) >> (bit_select - 1U)) & 1U;
            }
            emit((bit_value != 0U) ? idle_word : static_cast<std::uint16_t>(0U));
        }
    }
    emit(idle_word);
}

// 采样率档位里挑一个使 samples/bit ∈ [8, 2048]（>= ~8 samples/bit）。
std::uint64_t pick_uart_rate(std::mt19937_64& rng, unsigned baud) {
    std::vector<std::size_t> valid;
    for (std::size_t index = 0U; index < k_rate_table.size(); ++index) {
        const std::uint64_t rate = k_rate_table.at(index);
        const std::uint64_t width = (rate + (baud / 2U)) / baud;
        if ((width >= 8ULL) && (width <= 2048ULL)) {
            valid.push_back(index);
        }
    }
    atk::test::check(!valid.empty(), "uart baud has a matching table rate");
    return k_rate_table.at(valid.at(pick_below(rng, valid.size())));
}

UartCase make_uart_case(std::mt19937_64& rng) {
    UartCase cs;
    cs.wires = pick_channels(rng, 1U);
    cs.rx_channel = cs.wires.at(0U);
    constexpr std::array<unsigned, 12U> k_bauds = {9600U,   19200U,  38400U,   57600U,  115200U,
                                                   230400U, 460800U, 62500U,   100000U, 125000U,
                                                   250000U, 500000U,};
    cs.baud = k_bauds.at(pick_below(rng, k_bauds.size()));
    cs.sample_rate_hz = pick_uart_rate(rng, cs.baud);
    const auto payload_len = static_cast<std::size_t>(8ULL + pick_below(rng, 9ULL));
    for (std::size_t index = 0U; index < payload_len; ++index) {
        cs.payload.push_back(pick_byte(rng));
    }
    const auto samples_per_bit =
        static_cast<std::size_t>((cs.sample_rate_hz + (cs.baud / 2U)) / cs.baud);
    append_uart_words(cs.words, cs.rx_channel, cs.payload, samples_per_bit);
    return cs;
}

void check_uart_decode(const UartCase& cs, const std::filesystem::path& bin_path,
                       const std::filesystem::path& dir, std::string_view format) {
    const std::filesystem::path out_path =
        dir / (std::string{"uart_"} + std::string{format} + "." + std::string{format});
    run_export(bin_path, format, out_path, "");
    const std::string options =
        "uart:rx=D" + std::to_string(cs.rx_channel) + ":baudrate=" + std::to_string(cs.baud);
    const CommandOutput decoded =
        run_sigrok(" -i " + quoted(out_path) + " -P " + options + " -A uart=rx-data");
    check_command(decoded, "sigrok uart decode succeeds");
    const std::vector<std::uint8_t> got = parse_hex_annotations(decoded.text, "uart");
    atk::test::check(got == cs.payload, "uart decoded bytes equal source payload");
}

void run_uart_scenarios(std::mt19937_64& rng, const std::filesystem::path& dir) {
    const std::filesystem::path bin_path = dir / "uart.bin";
    for (unsigned iteration = 0U; iteration < k_decode_iterations; ++iteration) {
        const UartCase cs = make_uart_case(rng);
        write_capture(bin_path, cs.words, cs.sample_rate_hz, 0ULL, cs.wires);
        check_uart_decode(cs, bin_path, dir, "vcd");
        check_uart_decode(cs, bin_path, dir, "sr");
    }
}

// ============================================================================
// I2C：7 位地址 + R/W、随机数据、恒 ACK、START/STOP；SCL 低电平期间 SDA 变化。
// ============================================================================

struct I2cCase {
    std::vector<std::uint16_t> words;
    std::vector<std::uint8_t> wires;
    std::vector<std::uint8_t> payload;
    std::uint64_t sample_rate_hz{0ULL};
    std::uint8_t scl_channel{0U};
    std::uint8_t sda_channel{0U};
    std::uint8_t address{0U};
    bool write_direction{true};
};

using I2cTimeline = std::vector<std::array<unsigned, 2U>>;

void append_i2c_byte(I2cTimeline& timeline, unsigned value) {
    for (unsigned bit_select = 0U; bit_select < 8U; ++bit_select) {
        const unsigned bit_value = (value >> (7U - bit_select)) & 1U;
        timeline.push_back({0U, bit_value}); // SCL 低，放数据
        timeline.push_back({1U, bit_value}); // SCL 高，被采样
    }
    timeline.push_back({0U, 0U}); // ACK（主机驱动，恒 0）
    timeline.push_back({1U, 0U});
}

std::vector<std::uint16_t> expand_i2c_timeline(const I2cTimeline& timeline,
                                               std::uint8_t scl_channel,
                                               std::uint8_t sda_channel, std::uint64_t half) {
    const auto scl_word = static_cast<std::uint16_t>(1U << scl_channel);
    const auto sda_word = static_cast<std::uint16_t>(1U << sda_channel);
    std::vector<std::uint16_t> words;
    for (const std::array<unsigned, 2U>& entry : timeline) {
        auto word = static_cast<std::uint16_t>((entry.at(0U) != 0U) ? scl_word : 0U);
        word = static_cast<std::uint16_t>(word | ((entry.at(1U) != 0U) ? sda_word : 0U));
        for (std::uint64_t step = 0ULL; step < half; ++step) {
            words.push_back(word);
        }
    }
    return words;
}

I2cCase make_i2c_case(std::mt19937_64& rng) {
    I2cCase cs;
    cs.wires = pick_channels(rng, 2U);
    cs.scl_channel = cs.wires.at(0U);
    cs.sda_channel = cs.wires.at(1U);
    constexpr std::array<std::uint64_t, 3U> k_scl_freqs = {100000ULL, 400000ULL, 1000000ULL};
    const std::uint64_t scl_freq = k_scl_freqs.at(pick_below(rng, k_scl_freqs.size()));
    std::vector<std::size_t> valid;
    for (std::size_t index = 0U; index < k_rate_table.size(); ++index) {
        const std::uint64_t rate = k_rate_table.at(index);
        if (((rate % (2ULL * scl_freq)) == 0ULL) && ((rate / (2ULL * scl_freq)) >= 4ULL)) {
            valid.push_back(index);
        }
    }
    atk::test::check(!valid.empty(), "i2c frequency has a matching table rate");
    cs.sample_rate_hz = k_rate_table.at(valid.at(pick_below(rng, valid.size())));
    const std::uint64_t half = cs.sample_rate_hz / (2ULL * scl_freq);
    cs.address = static_cast<std::uint8_t>(1ULL + pick_below(rng, 126ULL));
    cs.write_direction = (pick_below(rng, 2ULL) == 0ULL);
    const auto payload_len = static_cast<std::size_t>(2ULL + pick_below(rng, 7ULL));
    for (std::size_t index = 0U; index < payload_len; ++index) {
        cs.payload.push_back(pick_byte(rng));
    }

    I2cTimeline timeline;
    timeline.push_back({1U, 1U}); // 空闲
    timeline.push_back({1U, 1U});
    timeline.push_back({1U, 1U});
    timeline.push_back({1U, 0U}); // START
    const unsigned rw_bit = cs.write_direction ? 0U : 1U;
    append_i2c_byte(timeline, (static_cast<unsigned>(cs.address) << 1U) | rw_bit);
    for (const std::uint8_t byte : cs.payload) {
        append_i2c_byte(timeline, byte);
    }
    timeline.push_back({0U, 0U}); // STOP
    timeline.push_back({1U, 0U});
    timeline.push_back({1U, 1U});
    timeline.push_back({1U, 1U});
    cs.words = expand_i2c_timeline(timeline, cs.scl_channel, cs.sda_channel, half);
    return cs;
}

void check_i2c_decode(const I2cCase& cs, const std::filesystem::path& bin_path,
                      const std::filesystem::path& dir, std::string_view format) {
    const std::filesystem::path out_path =
        dir / (std::string{"i2c_"} + std::string{format} + "." + std::string{format});
    run_export(bin_path, format, out_path, "");
    const std::string options =
        "i2c:scl=D" + std::to_string(cs.scl_channel) + ":sda=D" + std::to_string(cs.sda_channel);
    const CommandOutput decoded = run_sigrok(
        " -i " + quoted(out_path) + " -P " + options +
        " -A i2c=address-read:address-write:data-read:data-write");
    check_command(decoded, "sigrok i2c decode succeeds");

    bool direction_seen = false;
    bool direction_matches = true;
    bool address_matches = false;
    std::vector<std::uint8_t> data;
    constexpr std::string_view k_addr_write = "Address write: ";
    constexpr std::string_view k_addr_read = "Address read: ";
    constexpr std::string_view k_data_write = "Data write: ";
    constexpr std::string_view k_data_read = "Data read: ";
    for_each_line(decoded.text, [&](std::string_view line) {
        const std::string_view rest = annotation_rest(line, "i2c");
        if (rest.starts_with(k_addr_write) || rest.starts_with(k_addr_read)) {
            const bool is_write = rest.starts_with(k_addr_write);
            const std::string_view token =
                is_write ? rest.substr(k_addr_write.size()) : rest.substr(k_addr_read.size());
            direction_seen = true;
            direction_matches = (is_write == cs.write_direction);
            address_matches = (parse_hex_byte(token) == cs.address);
        } else if (rest.starts_with(k_data_write) || rest.starts_with(k_data_read)) {
            const std::string_view token = rest.starts_with(k_data_write)
                                               ? rest.substr(k_data_write.size())
                                               : rest.substr(k_data_read.size());
            data.push_back(parse_hex_byte(token));
        }
    });
    atk::test::check(direction_seen, "i2c decoder reports the address");
    atk::test::check(direction_matches, "i2c decoded direction equals source");
    atk::test::check(address_matches, "i2c decoded address equals source");
    atk::test::check(data == cs.payload, "i2c decoded data equals source payload");
}

void run_i2c_scenarios(std::mt19937_64& rng, const std::filesystem::path& dir) {
    const std::filesystem::path bin_path = dir / "i2c.bin";
    for (unsigned iteration = 0U; iteration < k_decode_iterations; ++iteration) {
        const I2cCase cs = make_i2c_case(rng);
        write_capture(bin_path, cs.words, cs.sample_rate_hz, 0ULL, cs.wires);
        check_i2c_decode(cs, bin_path, dir, "vcd");
        check_i2c_decode(cs, bin_path, dir, "sr");
    }
}

// ============================================================================
// SPI：随机 CPOL/CPHA 模式、CS 低有效、随机时钟；MOSI/MISO 同步生成。
// ============================================================================

struct SpiCase {
    std::vector<std::uint16_t> words;
    std::vector<std::uint8_t> wires;
    std::vector<std::uint8_t> mosi_bytes;
    std::vector<std::uint8_t> miso_bytes;
    std::uint64_t sample_rate_hz{0ULL};
    std::uint8_t clk_channel{0U};
    std::uint8_t mosi_channel{0U};
    std::uint8_t miso_channel{0U};
    std::uint8_t cs_channel{0U};
    unsigned cpol{0U};
    unsigned cpha{0U};
};

using SpiTimeline = std::vector<std::array<unsigned, 4U>>; // {clk, mosi, miso, cs}

// 每项重复 half 个采样展开为采样字（lane 顺序与 bit_words 对应）。
void expand_spi_timeline(const SpiTimeline& timeline,
                         const std::array<std::uint16_t, 4U>& bit_words,
                         std::vector<std::uint16_t>& words, std::uint64_t half) {
    for (const std::array<unsigned, 4U>& entry : timeline) {
        auto word = static_cast<std::uint16_t>(0U);
        for (std::size_t lane = 0U; lane < 4U; ++lane) {
            if (entry.at(lane) != 0U) {
                word = static_cast<std::uint16_t>(word | bit_words.at(lane));
            }
        }
        for (std::uint64_t step = 0ULL; step < half; ++step) {
            words.push_back(word);
        }
    }
}

SpiCase make_spi_case(std::mt19937_64& rng) {
    SpiCase cs;
    cs.wires = pick_channels(rng, 4U);
    cs.clk_channel = cs.wires.at(0U);
    cs.mosi_channel = cs.wires.at(1U);
    cs.miso_channel = cs.wires.at(2U);
    cs.cs_channel = cs.wires.at(3U);
    cs.sample_rate_hz = k_rate_table.at(pick_below(rng, k_rate_table.size()));
    cs.cpol = static_cast<unsigned>(pick_below(rng, 2ULL));
    cs.cpha = static_cast<unsigned>(pick_below(rng, 2ULL));
    const std::uint64_t half = 4ULL + pick_below(rng, 13ULL);
    const auto byte_count = static_cast<std::size_t>(3ULL + pick_below(rng, 6ULL));
    for (std::size_t index = 0U; index < byte_count; ++index) {
        cs.mosi_bytes.push_back(pick_byte(rng));
        cs.miso_bytes.push_back(pick_byte(rng));
    }

    const auto cpol = cs.cpol;
    SpiTimeline timeline;
    timeline.push_back({cpol, 0U, 0U, 1U}); // 空闲：时钟为 CPOL，CS 释放
    timeline.push_back({cpol, 0U, 0U, 1U});
    timeline.push_back({cpol, 0U, 0U, 0U}); // CS 片选有效
    const auto bits_total = static_cast<unsigned>(byte_count * 8U);
    for (unsigned bit_index = 0U; bit_index < bits_total; ++bit_index) {
        const unsigned mosi_bit =
            (static_cast<unsigned>(cs.mosi_bytes.at(bit_index / 8U)) >> (7U - (bit_index % 8U))) & 1U;
        const unsigned miso_bit =
            (static_cast<unsigned>(cs.miso_bytes.at(bit_index / 8U)) >> (7U - (bit_index % 8U))) & 1U;
        if (cs.cpha == 0U) {
            timeline.push_back({cpol, mosi_bit, miso_bit, 0U});        // 数据提前就位
            timeline.push_back({1U - cpol, mosi_bit, miso_bit, 0U});   // 前沿采样
        } else {
            timeline.push_back({1U - cpol, mosi_bit, miso_bit, 0U});   // 前沿换数据
            timeline.push_back({cpol, mosi_bit, miso_bit, 0U});        // 后沿采样
        }
    }
    timeline.push_back({cpol, 0U, 0U, 0U}); // 保持片选一拍
    timeline.push_back({cpol, 0U, 0U, 1U}); // 释放片选
    timeline.push_back({cpol, 0U, 0U, 1U});

    const std::array<std::uint16_t, 4U> bit_words = {
        static_cast<std::uint16_t>(1U << cs.clk_channel),
        static_cast<std::uint16_t>(1U << cs.mosi_channel),
        static_cast<std::uint16_t>(1U << cs.miso_channel),
        static_cast<std::uint16_t>(1U << cs.cs_channel),
    };
    expand_spi_timeline(timeline, bit_words, cs.words, half);
    return cs;
}

void check_spi_decode(const SpiCase& cs, const std::filesystem::path& bin_path,
                      const std::filesystem::path& dir, std::string_view format) {
    const std::filesystem::path out_path =
        dir / (std::string{"spi_"} + std::string{format} + "." + std::string{format});
    run_export(bin_path, format, out_path, "");
    const std::string options =
        "spi:clk=D" + std::to_string(cs.clk_channel) + ":mosi=D" + std::to_string(cs.mosi_channel) +
        ":miso=D" + std::to_string(cs.miso_channel) + ":cs=D" + std::to_string(cs.cs_channel) +
        ":cs_polarity=active-low:cpol=" + std::to_string(cs.cpol) +
        ":cpha=" + std::to_string(cs.cpha);
    const std::string base = " -i " + quoted(out_path) + " -P " + options;
    const CommandOutput mosi = run_sigrok(base + " -A spi=mosi-data");
    check_command(mosi, "sigrok spi mosi decode succeeds");
    const CommandOutput miso = run_sigrok(base + " -A spi=miso-data");
    check_command(miso, "sigrok spi miso decode succeeds");
    atk::test::check(parse_hex_annotations(mosi.text, "spi") == cs.mosi_bytes,
                     "spi decoded mosi equals source");
    atk::test::check(parse_hex_annotations(miso.text, "spi") == cs.miso_bytes,
                     "spi decoded miso equals source");
}

void run_spi_scenarios(std::mt19937_64& rng, const std::filesystem::path& dir) {
    const std::filesystem::path bin_path = dir / "spi.bin";
    for (unsigned iteration = 0U; iteration < k_decode_iterations; ++iteration) {
        const SpiCase cs = make_spi_case(rng);
        write_capture(bin_path, cs.words, cs.sample_rate_hz, 0ULL, cs.wires);
        check_spi_decode(cs, bin_path, dir, "vcd");
        check_spi_decode(cs, bin_path, dir, "sr");
    }
}

void run_decode_scenarios(std::mt19937_64& rng, const std::filesystem::path& dir) {
    run_uart_scenarios(rng, dir);
    run_i2c_scenarios(rng, dir);
    run_spi_scenarios(rng, dir);
}

std::uint64_t make_default_seed() {
    std::random_device device;
    const auto now = static_cast<std::uint64_t>(std::time(nullptr));
    return (static_cast<std::uint64_t>(device()) << 32U) ^ static_cast<std::uint64_t>(device()) ^ now;
}

[[nodiscard]] bool all_decimal_digits(std::string_view text) {
    if (text.empty()) {
        return false;
    }
    return std::ranges::all_of(text,
                               [](char digit) { return (digit >= '0') && (digit <= '9'); });
}

std::uint64_t parse_seed_argument(const char* text) {
    const std::string_view view{text};
    if (!all_decimal_digits(view)) {
        return make_default_seed();
    }
    std::uint64_t seed = 0ULL;
    for (const char digit : view) {
        const auto digit_value = static_cast<std::uint64_t>(static_cast<unsigned char>(digit));
        seed = (seed * 10ULL) + (digit_value - static_cast<std::uint64_t>('0'));
    }
    return seed;
}

} // namespace

int main(int argc, char* argv[]) {
    std::uint64_t seed = make_default_seed();
    if (argc > 1) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        seed = parse_seed_argument(argv[1]);
    }
    const std::string seed_line =
        "test_sigrok_roundtrip: random seed = " + std::to_string(seed) +
        " (pass as argv[1] to reproduce)\n";
    static_cast<void>(std::fputs(seed_line.c_str(), stdout));
    static_cast<void>(std::fflush(stdout));

    if (std::string_view{k_sigrok_cli}.empty()) {
        std::puts("test_sigrok_roundtrip: SKIP (sigrok-cli not found at configure time)");
        return k_skip_exit_code;
    }

    const std::filesystem::path work_dir =
        std::filesystem::temp_directory_path() / "atk_cli_sigrok_roundtrip";
    std::filesystem::remove_all(work_dir);
    std::filesystem::create_directories(work_dir);

    std::mt19937_64 rng{seed};
    run_readback_scenarios(rng, work_dir);
    run_big_sr_scenario(work_dir);
    run_decode_scenarios(rng, work_dir);

    std::filesystem::remove_all(work_dir);
    std::puts("test_sigrok_roundtrip: ok");
    return 0;
}
