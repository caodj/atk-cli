// ============================================================================
// storage/export_format 单测（SPEC §5.2 第 7 项、Gate 3 离线导出验收）
//
// 覆盖：
// - VCD 小样本已知模式的精确内容（$timescale <period_ns> ns、#0 初值、仅变化行、
//   收尾时间戳 #<导出采样数> 位于最后一采样之后）；
// - .sr 最小 ZIP STORE 结构（本地头/中央目录/EOCD、method=0、逐项 CRC-32 复算）；
// - .sr metadata 内容（[global]/[device 1]、probe<k>=D<n> 原始通道号、unitsize）；
// - 非连续通道命名（{0,3,9} -> D0/D3/D9、probe1/probe4/probe10）；
// - > 4 MiB 输出分片（多片拼接 == 期望采样字节、片大小 <= 4 MiB 且为 unitsize 倍数）；
// - EXCEEDS_MAX_BYTES（.sr 精确预检；VCD 真实下界预检 + 写中实际字节数校验，
//   低活动大捕获不再被最坏上界拒绝）与失败/成功后无 .tmp 残留；
// - CLI 级：--from/--to 裁剪（含省略、逆序、空窗）、未启用通道退出 2、
//   损坏输入（长度/SHA-256/缺 .meta.json/触发序号越界）退出 6 与 --no-verify 放行、
//   --json 单对象契约与人类可读文本输出。
// ============================================================================

#include "check.hpp"
#include "cli/app.hpp"
#include "cli/exit_code.hpp"
#include "proto/codec.hpp"
#include "proto/constants.hpp"
#include "proto/transpose.hpp"
#include "storage/capture_reader.hpp"
#include "storage/capture_writer.hpp"
#include "storage/export_format.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr std::uint64_t k_test_rate_hz = 20000000ULL; // period_ns = 50

struct FileCloser {
    void operator()(std::FILE* file) const noexcept {
        if (file != nullptr) {
            // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
            static_cast<void>(std::fclose(file));
        }
    }
};

using UniqueFile = std::unique_ptr<std::FILE, FileCloser>;

void write_bytes_file(const std::filesystem::path& path, std::span<const std::uint8_t> data) {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    const UniqueFile file{std::fopen(path.c_str(), "wb")};
    atk::test::check(file != nullptr, "open file for write");
    if (!data.empty()) {
        atk::test::check(std::fwrite(data.data(), 1U, data.size(), file.get()) == data.size(),
                         "fwrite bytes");
    }
}

[[nodiscard]] std::vector<std::uint8_t> read_file_bytes(const std::filesystem::path& path) {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    const UniqueFile file{std::fopen(path.c_str(), "rb")};
    atk::test::check(file != nullptr, "open file for read");
    atk::test::check(std::fseek(file.get(), 0L, SEEK_END) == 0, "fseek end");
    const auto size_long = std::ftell(file.get());
    atk::test::check(size_long >= 0L, "ftell");
    atk::test::check(std::fseek(file.get(), 0L, SEEK_SET) == 0, "fseek set");
    std::vector<std::uint8_t> out(static_cast<std::size_t>(size_long), 0U);
    if (!out.empty()) {
        atk::test::check(std::fread(out.data(), 1U, out.size(), file.get()) == out.size(), "fread");
    }
    return out;
}

[[nodiscard]] std::string read_stream_text(std::FILE* file) {
    atk::test::check(std::fflush(file) == 0, "fflush stream");
    atk::test::check(std::fseek(file, 0L, SEEK_END) == 0, "fseek end");
    const auto size_long = std::ftell(file);
    atk::test::check(size_long >= 0L, "ftell");
    atk::test::check(std::fseek(file, 0L, SEEK_SET) == 0, "fseek set");
    std::string text(static_cast<std::size_t>(size_long), '\0');
    if (!text.empty()) {
        atk::test::check(std::fread(text.data(), 1U, text.size(), file) == text.size(), "fread");
    }
    return text;
}

[[nodiscard]] std::string read_text_file(const std::filesystem::path& path) {
    const std::vector<std::uint8_t> bytes = read_file_bytes(path);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    const auto* text = reinterpret_cast<const char*>(bytes.data());
    return std::string{text, bytes.size()};
}

struct CliRunResult {
    atk::cli::ExitCode code{atk::cli::ExitCode::ok};
    std::string out;
    std::string err;
};

[[nodiscard]] CliRunResult run_cli_args(const std::vector<std::string_view>& args) {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    const UniqueFile out_f{std::tmpfile()};
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    const UniqueFile err_f{std::tmpfile()};
    atk::test::check(out_f != nullptr && err_f != nullptr, "tmpfiles");

    const atk::cli::CliContext ctx{
        .factory = nullptr,
        .out = out_f.get(),
        .err = err_f.get(),
        .version = "0.1.0-test",
        .install_signal_handlers = false,
    };
    const auto rc = atk::cli::run_cli(std::span<const std::string_view>{args}, ctx);
    return CliRunResult{
        .code = rc,
        .out = read_stream_text(out_f.get()),
        .err = read_stream_text(err_f.get()),
    };
}

[[nodiscard]] CliRunResult run_cli_strings(const std::vector<std::string>& args) {
    std::vector<std::string_view> views;
    views.reserve(args.size());
    for (const std::string& item : args) {
        views.emplace_back(item);
    }
    return run_cli_args(views);
}

[[nodiscard]] std::uint64_t extract_json_uint(const std::string& json, std::string_view key) {
    std::string needle = "\"";
    needle.append(key);
    needle.append("\":");
    const std::size_t pos = json.find(needle);
    atk::test::check(pos != std::string::npos, "json key found");
    std::size_t digits_pos = pos + needle.size();
    std::uint64_t value = 0ULL;
    while (digits_pos < json.size() && json.at(digits_pos) >= '0' && json.at(digits_pos) <= '9') {
        const auto digit = static_cast<std::uint64_t>(json.at(digits_pos) - '0');
        value = (value * 10U) + digit;
        ++digits_pos;
    }
    return value;
}

void assert_single_json_line(const std::string& text, const char* label) {
    atk::test::check(text.size() >= 3U, label);
    atk::test::check(text.front() == '{', label);
    atk::test::check(text.back() == '\n', label);
    atk::test::check(text.find('\n') == text.size() - 1U, label);
}

void assert_no_leftover(const std::filesystem::path& out_path, const char* label) {
    atk::test::check(!std::filesystem::exists(out_path), label);
    atk::test::check(!std::filesystem::exists(out_path.string() + ".tmp"), label);
}

[[nodiscard]] std::uint64_t file_size_or_zero(const std::filesystem::path& path) {
    if (!std::filesystem::exists(path)) {
        return 0ULL;
    }
    return static_cast<std::uint64_t>(std::filesystem::file_size(path));
}

void write_capture_from_samples(const std::filesystem::path& bin_path,
                                const std::vector<std::uint16_t>& samples,
                                std::uint64_t trigger_idx,
                                std::span<const std::uint8_t> enabled) {
    const auto byte_len = static_cast<std::size_t>((samples.size() + 7ULL) / 8ULL);
    std::array<atk::proto::ChannelBitStream, atk::proto::k_channel_count> streams{};
    std::vector<std::vector<std::uint8_t>> channel_bits(enabled.size());
    std::size_t ch_idx = 0U;
    for (const std::uint8_t channel : enabled) {
        channel_bits.at(ch_idx).assign(byte_len, 0U);
        for (std::size_t idx = 0U; idx < samples.size(); ++idx) {
            const unsigned sample_bit = (static_cast<unsigned>(samples.at(idx)) >> channel) & 1U;
            if (sample_bit != 0U) {
                channel_bits.at(ch_idx).at(idx >> 3U) = static_cast<std::uint8_t>(
                    channel_bits.at(ch_idx).at(idx >> 3U) | (1U << (idx & 7U)));
            }
        }
        streams.at(channel) = {.bytes = channel_bits.at(ch_idx), .bit_offset = 0U, .enabled = true};
        ++ch_idx;
    }

    const atk::storage::CaptureMetaParams meta{
        .sample_rate_hz = k_test_rate_hz,
        .captured_samples = samples.size(),
        .trigger_sample_index = trigger_idx,
        .triggered = true,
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
    const auto wr = atk::storage::write_capture_files(bin_path.string(), streams, meta, chunk);
    atk::test::check(wr.has_value(), "write capture fixture");
}

// 测试模式字：bits 0/3/9 按 3/7/11 采样分频翻转（覆盖非连续通道命名）。
[[nodiscard]] std::uint16_t pattern_word(std::uint64_t index) noexcept {
    const unsigned bit0 = static_cast<unsigned>(index / 3ULL) & 1U;
    const unsigned bit3 = (static_cast<unsigned>(index / 7ULL) & 1U) << 3U;
    const unsigned bit9 = (static_cast<unsigned>(index / 11ULL) & 1U) << 9U;
    return static_cast<std::uint16_t>(bit0 | bit3 | bit9);
}

[[nodiscard]] std::vector<std::uint16_t> make_pattern_samples(std::uint64_t count) {
    std::vector<std::uint16_t> samples;
    samples.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t index = 0ULL; index < count; ++index) {
        samples.push_back(pattern_word(index));
    }
    return samples;
}

// ============================================================================
// 独立复算的 IEEE CRC-32（与实现互为交叉验证）
// ============================================================================

[[nodiscard]] std::uint32_t test_crc32(const std::vector<std::uint8_t>& bytes, std::size_t offset,
                                       std::size_t len) noexcept {
    std::uint32_t crc = 0xFFFFFFFFU;
    for (std::size_t index = offset; index < offset + len; ++index) {
        crc ^= bytes.at(index);
        for (unsigned bit = 0U; bit < 8U; ++bit) {
            crc = ((crc & 1U) != 0U) ? ((crc >> 1U) ^ 0xEDB88320U) : (crc >> 1U);
        }
    }
    return ~crc;
}

// ============================================================================
// 最小 ZIP 结构解析（本地头 -> 中央目录 -> EOCD）
// ============================================================================

struct ParsedZipEntry {
    std::string name;
    std::uint32_t crc{0U};
    std::uint32_t size{0U};
    std::uint64_t data_offset{0ULL};
    std::uint64_t local_offset{0ULL};
};

struct ZipLayout {
    std::vector<ParsedZipEntry> entries;
    std::size_t central_dir_offset{0U};
};

[[nodiscard]] std::uint16_t read_u16_le(const std::vector<std::uint8_t>& bytes, std::size_t pos) {
    atk::test::check(pos + 2U <= bytes.size(), "zip u16 in range");
    return static_cast<std::uint16_t>(
        static_cast<unsigned>(bytes.at(pos)) | (static_cast<unsigned>(bytes.at(pos + 1U)) << 8U));
}

[[nodiscard]] std::uint32_t read_u32_le(const std::vector<std::uint8_t>& bytes, std::size_t pos) {
    atk::test::check(pos + 4U <= bytes.size(), "zip u32 in range");
    return static_cast<std::uint32_t>(static_cast<unsigned>(bytes.at(pos)) |
                                      (static_cast<unsigned>(bytes.at(pos + 1U)) << 8U) |
                                      (static_cast<unsigned>(bytes.at(pos + 2U)) << 16U) |
                                      (static_cast<unsigned>(bytes.at(pos + 3U)) << 24U));
}

[[nodiscard]] std::string read_zip_name(const std::vector<std::uint8_t>& bytes, std::size_t pos,
                                        std::size_t len) {
    atk::test::check(pos + len <= bytes.size(), "zip name in range");
    std::string name;
    name.reserve(len);
    for (std::size_t index = 0U; index < len; ++index) {
        name.push_back(static_cast<char>(bytes.at(pos + index)));
    }
    return name;
}

[[nodiscard]] ZipLayout walk_local_entries(const std::vector<std::uint8_t>& bytes) {
    ZipLayout layout{};
    std::size_t pos = 0U;
    while ((pos + 30U) <= bytes.size() && read_u32_le(bytes, pos) == 0x04034B50U) {
        ParsedZipEntry entry{};
        entry.local_offset = pos;
        atk::test::check(read_u16_le(bytes, pos + 8U) == 0, "zip method must be STORE");
        atk::test::check(read_u16_le(bytes, pos + 26U) != 0, "zip name not empty");
        const std::size_t name_len = read_u16_le(bytes, pos + 26U);
        const std::size_t extra_len = read_u16_le(bytes, pos + 28U);
        entry.crc = read_u32_le(bytes, pos + 14U);
        entry.size = read_u32_le(bytes, pos + 18U);
        atk::test::check(read_u32_le(bytes, pos + 22U) == entry.size, "zip sizes equal (STORE)");
        entry.name = read_zip_name(bytes, pos + 30U, name_len);
        entry.data_offset = pos + 30U + name_len + extra_len;
        atk::test::check(entry.data_offset + entry.size <= bytes.size(), "zip data in range");
        const std::uint64_t next_pos = entry.data_offset + entry.size;
        layout.entries.push_back(std::move(entry));
        pos = static_cast<std::size_t>(next_pos);
    }
    layout.central_dir_offset = pos;
    return layout;
}

void assert_central_dir_and_eocd(const std::vector<std::uint8_t>& bytes, const ZipLayout& layout) {
    atk::test::check(bytes.size() >= 22U, "eocd fits");
    const std::size_t eocd_pos = bytes.size() - 22U;
    atk::test::check(read_u32_le(bytes, layout.central_dir_offset) == 0x02014B50U,
                     "central dir signature");
    atk::test::check(read_u32_le(bytes, eocd_pos) == 0x06054B50U, "eocd signature");
    atk::test::check(read_u16_le(bytes, eocd_pos + 4U) == 0, "eocd disk number 0");
    atk::test::check(read_u16_le(bytes, eocd_pos + 6U) == 0, "eocd central dir disk 0");
    const std::uint16_t total_entries = read_u16_le(bytes, eocd_pos + 10U);
    const std::uint32_t cd_size = read_u32_le(bytes, eocd_pos + 12U);
    const std::uint32_t cd_offset = read_u32_le(bytes, eocd_pos + 16U);
    atk::test::check(read_u16_le(bytes, eocd_pos + 20U) == 0, "eocd comment empty");
    atk::test::check(static_cast<std::size_t>(total_entries) == layout.entries.size(),
                     "eocd entry count matches");
    atk::test::check(static_cast<std::size_t>(cd_offset) == layout.central_dir_offset,
                     "eocd cd offset matches");
    atk::test::check(static_cast<std::size_t>(cd_size) == eocd_pos - layout.central_dir_offset,
                     "eocd cd size matches");

    std::size_t pos = layout.central_dir_offset;
    for (const ParsedZipEntry& entry : layout.entries) {
        atk::test::check(read_u32_le(bytes, pos) == 0x02014B50U, "cd entry signature");
        atk::test::check(read_u16_le(bytes, pos + 8U) == 0, "cd version needed");
        atk::test::check(read_u16_le(bytes, pos + 10U) == 0, "cd method STORE");
        atk::test::check(read_u32_le(bytes, pos + 16U) == entry.crc, "cd crc matches local header");
        atk::test::check(read_u32_le(bytes, pos + 20U) == entry.size, "cd size matches local header");
        atk::test::check(read_u32_le(bytes, pos + 24U) == entry.size, "cd uncompressed size");
        atk::test::check(read_u16_le(bytes, pos + 30U) == 0, "cd extra empty");
        atk::test::check(read_u16_le(bytes, pos + 32U) == 0, "cd comment empty");
        const std::size_t name_len = read_u16_le(bytes, pos + 28U);
        atk::test::check(read_zip_name(bytes, pos + 46U, name_len) == entry.name, "cd name matches");
        atk::test::check(static_cast<std::uint64_t>(read_u32_le(bytes, pos + 42U)) ==
                             entry.local_offset,
                         "cd local offset matches");
        pos += 46U + name_len;
    }
    atk::test::check(pos == eocd_pos, "central dir ends exactly at eocd");
}

void assert_entry_data_crc(const std::vector<std::uint8_t>& bytes, const ParsedZipEntry& entry,
                           const char* label) {
    const auto offset = static_cast<std::size_t>(entry.data_offset);
    const auto length = static_cast<std::size_t>(entry.size);
    atk::test::check(test_crc32(bytes, offset, length) == entry.crc, label);
}

[[nodiscard]] std::vector<std::uint8_t> sr_chunk_bytes(const std::vector<std::uint8_t>& zip_bytes,
                                                       const ZipLayout& layout) {
    std::vector<std::uint8_t> concat;
    for (const ParsedZipEntry& entry : layout.entries) {
        if (!entry.name.starts_with("logic-1-")) {
            continue;
        }
        const auto begin = static_cast<std::size_t>(entry.data_offset);
        for (std::size_t index = 0U; index < entry.size; ++index) {
            concat.push_back(zip_bytes.at(begin + index));
        }
    }
    return concat;
}

[[nodiscard]] std::vector<std::uint8_t> expected_sr_data(const std::vector<std::uint16_t>& samples,
                                                         std::uint16_t mask,
                                                         std::size_t unitsize) {
    std::vector<std::uint8_t> expected(samples.size() * unitsize, 0U);
    std::size_t pos = 0U;
    for (const std::uint16_t sample : samples) {
        const auto masked = static_cast<std::uint16_t>(sample & mask);
        expected.at(pos) = static_cast<std::uint8_t>(masked & 0xFFU);
        if (unitsize == 2U) {
            expected.at(pos + 1U) = static_cast<std::uint8_t>(masked >> 8U);
            pos += 2U;
        } else {
            pos += 1U;
        }
    }
    return expected;
}

// ============================================================================
// 各测试用例
// ============================================================================

void test_vcd_known_pattern(const std::filesystem::path& dir) {
    const std::filesystem::path bin_path = dir / "vcd_pat.bin";
    const std::vector<std::uint16_t> samples = {
        0x0000, 0x0001, 0x0001, 0x0009, 0x0009, 0x0000, 0x0008, 0x0008, 0x0000, 0x0001,
    };
    const std::array<std::uint8_t, 2U> enabled = {0U, 3U};
    write_capture_from_samples(bin_path, samples, 0ULL, enabled);

    const std::filesystem::path vcd_path = dir / "vcd_pat.vcd";
    const auto res = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_path.string(),
        "--format",
        "vcd",
        "--out",
        vcd_path.string(),
        "--json",
    });
    atk::test::check(res.code == atk::cli::ExitCode::ok, "vcd known pattern exit 0");
    assert_single_json_line(res.out, "vcd known pattern single json");
    atk::test::check(res.out.contains(R"("command":"export")"), "vcd command field");
    atk::test::check(extract_json_uint(res.out, "exported_samples") == 10ULL,
                     "vcd exported_samples");
    atk::test::check(extract_json_uint(res.out, "bytes_written") == file_size_or_zero(vcd_path),
                     "vcd bytes_written equals file size");

    // 已知模式的精确 VCD 文本：#0 初值、仅变化的通道行、收尾时间戳为导出采样数。
    const std::string expected =
        "$version atk-cli 0.1.0-test $end\n"
        "$timescale 50 ns $end\n"
        "$scope module logic $end\n"
        "$var wire 1 ! D0 $end\n"
        "$var wire 1 \" D3 $end\n"
        "$upscope $end\n"
        "$enddefinitions $end\n"
        "#0\n"
        "0!\n"
        "0\"\n"
        "#1\n"
        "1!\n"
        "#3\n"
        "1\"\n"
        "#5\n"
        "0!\n"
        "0\"\n"
        "#6\n"
        "1\"\n"
        "#8\n"
        "0\"\n"
        "#9\n"
        "1!\n"
        "#10\n";
    atk::test::check(read_text_file(vcd_path) == expected, "vcd exact known pattern text");
}

void assert_entry_names(const ZipLayout& layout, const std::vector<std::string>& expected_names) {
    atk::test::check(layout.entries.size() == expected_names.size(), "zip entry count");
    for (std::size_t index = 0U; index < expected_names.size(); ++index) {
        atk::test::check(layout.entries.at(index).name == expected_names.at(index),
                         "zip entry name in order");
    }
}

void assert_sr_metadata_lines(const std::string& metadata, std::span<const std::string> lines) {
    for (const std::string& line : lines) {
        atk::test::check(metadata.contains(line), "sr metadata contains expected line");
    }
}

void test_sr_zip_structure(const std::filesystem::path& dir) {
    const std::filesystem::path bin_path = dir / "sr_small.bin";
    const auto samples = make_pattern_samples(100ULL);
    const std::array<std::uint8_t, 3U> enabled = {0U, 3U, 9U};
    write_capture_from_samples(bin_path, samples, 0ULL, enabled);

    const std::filesystem::path sr_path = dir / "sr_small.sr";
    const auto res = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_path.string(),
        "--format",
        "sr",
        "--out",
        sr_path.string(),
        "--json",
    });
    atk::test::check(res.code == atk::cli::ExitCode::ok, "sr export exit 0");
    assert_single_json_line(res.out, "sr export single json");
    atk::test::check(extract_json_uint(res.out, "exported_samples") == 100ULL,
                     "sr exported_samples");

    const std::vector<std::uint8_t> zip_bytes = read_file_bytes(sr_path);
    const ZipLayout layout = walk_local_entries(zip_bytes);
    assert_central_dir_and_eocd(zip_bytes, layout);
    assert_entry_names(layout, {"version", "metadata", "logic-1-1"});
    atk::test::check(layout.entries.at(0).size == 1U, "version entry is 1 byte");
    atk::test::check(read_zip_name(zip_bytes, static_cast<std::size_t>(layout.entries.at(0).data_offset), 1U) ==
                         "2",
                     "version entry content is \"2\"");
    atk::test::check(layout.entries.at(2).size == 200U, "logic chunk is 100 samples * unitsize 2");

    for (const ParsedZipEntry& entry : layout.entries) {
        assert_entry_data_crc(zip_bytes, entry, "zip entry crc32 matches recomputation");
    }

    const auto meta_offset = static_cast<std::size_t>(layout.entries.at(1).data_offset);
    const std::string metadata = read_zip_name(zip_bytes, meta_offset, layout.entries.at(1).size);
    const std::vector<std::string> expected_lines = {
        "[global]",
        "sigrok version=0.1.0-test",
        "[device 1]",
        "capturefile=logic-1",
        "total probes=10",
        "samplerate=20 MHz",
        "total analog=0",
        "probe1=D0",
        "probe4=D3",
        "probe10=D9",
        "unitsize=2",
    };
    assert_sr_metadata_lines(metadata, expected_lines);
    const auto mask_039 = static_cast<std::uint16_t>((1U << 0U) | (1U << 3U) | (1U << 9U));
    atk::test::check(sr_chunk_bytes(zip_bytes, layout) == expected_sr_data(samples, mask_039, 2U),
                     "sr chunk bytes equal masked samples");
}

void test_sr_unitsize1(const std::filesystem::path& dir) {
    const std::filesystem::path bin_path = dir / "sr_u1.bin";
    const auto samples = make_pattern_samples(100ULL);
    const std::array<std::uint8_t, 2U> enabled = {0U, 3U}; // 最大选中通道 < 8 -> unitsize 1
    write_capture_from_samples(bin_path, samples, 0ULL, enabled);

    const std::filesystem::path sr_path = dir / "sr_u1.sr";
    const auto res = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_path.string(),
        "--format",
        "sr",
        "--out",
        sr_path.string(),
    });
    atk::test::check(res.code == atk::cli::ExitCode::ok, "sr unitsize1 export exit 0");
    const std::vector<std::uint8_t> zip1 = read_file_bytes(sr_path);
    const ZipLayout layout = walk_local_entries(zip1);
    assert_central_dir_and_eocd(zip1, layout);
    assert_entry_names(layout, {"version", "metadata", "logic-1-1"});
    const auto meta_offset = static_cast<std::size_t>(layout.entries.at(1).data_offset);
    const std::string metadata = read_zip_name(zip1, meta_offset, layout.entries.at(1).size);
    const std::vector<std::string> expected_lines = {
        "total probes=4",
        "probe1=D0",
        "probe4=D3",
        "unitsize=1",
    };
    assert_sr_metadata_lines(metadata, expected_lines);
    atk::test::check(layout.entries.at(2).size == 100U, "unitsize1 chunk is 100 bytes");
    const auto mask_03 = static_cast<std::uint16_t>((1U << 0U) | (1U << 3U));
    atk::test::check(sr_chunk_bytes(zip1, layout) == expected_sr_data(samples, mask_03, 1U),
                     "unitsize1 chunk bytes equal masked samples");
}

void test_sr_chunking_large(const std::filesystem::path& dir) {
    const std::filesystem::path bin_path = dir / "sr_large.bin";
    const std::uint64_t sample_count = 3000000ULL; // 6 MB -> 2 片（4 MiB + 余量）
    const auto samples = make_pattern_samples(sample_count);
    const std::array<std::uint8_t, 2U> enabled = {0U, 15U};
    write_capture_from_samples(bin_path, samples, 0ULL, enabled);

    const std::filesystem::path sr_path = dir / "sr_large.sr";
    const auto res = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_path.string(),
        "--format",
        "sr",
        "--out",
        sr_path.string(),
        "--json",
    });
    atk::test::check(res.code == atk::cli::ExitCode::ok, "sr chunked export exit 0");

    const std::vector<std::uint8_t> zip_bytes = read_file_bytes(sr_path);
    const ZipLayout layout = walk_local_entries(zip_bytes);
    assert_central_dir_and_eocd(zip_bytes, layout);
    assert_entry_names(layout, {"version", "metadata", "logic-1-1", "logic-1-2"});
    atk::test::check(layout.entries.at(2).size == 4194304U, "chunk 1 is exactly 4 MiB");
    atk::test::check(layout.entries.at(3).size == 1805696U, "chunk 2 is the remainder");
    for (const ParsedZipEntry& entry : layout.entries) {
        if (!entry.name.starts_with("logic-1-")) {
            continue;
        }
        atk::test::check((entry.size % 2U) == 0U, "chunk size is a unitsize multiple");
        assert_entry_data_crc(zip_bytes, entry, "chunked entry crc32 matches");
    }
    const auto mask_0_15 = static_cast<std::uint16_t>((1U << 0U) | (1U << 15U));
    const std::vector<std::uint8_t> concat = sr_chunk_bytes(zip_bytes, layout);
    atk::test::check(concat == expected_sr_data(samples, mask_0_15, 2U),
                     "chunk concatenation equals expected sample bytes");
    atk::test::check(concat.size() == samples.size() * 2U, "chunk concatenation total size");
}

void test_sr_max_bytes(const std::filesystem::path& dir) {
    const std::filesystem::path bin_path = dir / "sr_small.bin";
    const std::filesystem::path sr_path = dir / "sr_max.sr";
    const auto ok_res = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_path.string(),
        "--format",
        "sr",
        "--out",
        sr_path.string(),
        "--json",
    });
    atk::test::check(ok_res.code == atk::cli::ExitCode::ok, "sr max-bytes baseline exit 0");
    const std::uint64_t sr_exact = extract_json_uint(ok_res.out, "bytes_written");
    atk::test::check(sr_exact == file_size_or_zero(sr_path), "sr bytes_written equals file size");

    // .sr 预测为精确值：max_bytes == 精确大小放行，小 1 字节即拒（写前预检，无任何残留）。
    const std::filesystem::path sr_eq = dir / "sr_max_eq.sr";
    const auto eq_res = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_path.string(),
        "--format",
        "sr",
        "--out",
        sr_eq.string(),
        "--max-bytes",
        std::to_string(sr_exact),
    });
    atk::test::check(eq_res.code == atk::cli::ExitCode::ok, "sr max-bytes == exact succeeds");
    atk::test::check(file_size_or_zero(sr_eq) == sr_exact, "sr exact max bytes output size");

    const std::filesystem::path sr_less = dir / "sr_max_less.sr";
    const auto less_res = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_path.string(),
        "--format",
        "sr",
        "--out",
        sr_less.string(),
        "--max-bytes",
        std::to_string(sr_exact - 1ULL),
        "--json",
    });
    atk::test::check(less_res.code == atk::cli::ExitCode::invalid_args,
                     "sr max-bytes exact-1 rejected");
    atk::test::check(less_res.out.contains(R"("EXCEEDS_MAX_BYTES")"), "sr max-bytes error code");
    assert_no_leftover(sr_less, "sr max-bytes rejection leaves no files");
}

void test_vcd_max_bytes(const std::filesystem::path& dir) {
    const std::filesystem::path bin_path = dir / "sr_small.bin";
    const std::filesystem::path vcd_path = dir / "vcd_max.vcd";
    const auto vcd_ok = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_path.string(),
        "--format",
        "vcd",
        "--out",
        vcd_path.string(),
        "--json",
    });
    atk::test::check(vcd_ok.code == atk::cli::ExitCode::ok, "vcd max-bytes baseline exit 0");
    const std::uint64_t vcd_actual = extract_json_uint(vcd_ok.out, "bytes_written");

    // VCD 实际字节数检查：下界预检放行，写中写尾校验实际字节数，小于实际大小即拒（无残留）。
    const std::filesystem::path vcd_less = dir / "vcd_max_less.vcd";
    const auto vcd_less_res = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_path.string(),
        "--format",
        "vcd",
        "--out",
        vcd_less.string(),
        "--max-bytes",
        std::to_string(vcd_actual - 1ULL),
        "--json",
    });
    atk::test::check(vcd_less_res.code == atk::cli::ExitCode::invalid_args,
                     "vcd max-bytes below actual rejected");
    atk::test::check(vcd_less_res.out.contains(R"("EXCEEDS_MAX_BYTES")"),
                     "vcd max-bytes error code");
    assert_no_leftover(vcd_less, "vcd max-bytes rejection leaves no files");

    // max_bytes == 实际大小时必须成功（不因保守估计误拒）。
    const std::filesystem::path vcd_eq = dir / "vcd_max_eq.vcd";
    const auto vcd_eq_res = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_path.string(),
        "--format",
        "vcd",
        "--out",
        vcd_eq.string(),
        "--max-bytes",
        std::to_string(vcd_actual),
        "--json",
    });
    atk::test::check(vcd_eq_res.code == atk::cli::ExitCode::ok, "vcd max-bytes == actual succeeds");
    atk::test::check(file_size_or_zero(vcd_eq) == vcd_actual, "vcd exact max bytes output size");
}

void test_vcd_bound_vs_actual(const std::filesystem::path& dir) {
    // 长常量段：真实下界远小于旧的最坏上界；低活动大捕获不再被误拒，仅低于下界时拒。
    const std::filesystem::path bin_flat = dir / "vcd_flat.bin";
    const std::vector<std::uint16_t> flat(100000U, 0x0000U);
    const std::array<std::uint8_t, 1U> enabled = {0U};
    write_capture_from_samples(bin_flat, flat, 0ULL, enabled);
    const std::filesystem::path vcd_flat = dir / "vcd_flat.vcd";

    const auto flat_small = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_flat.string(),
        "--format",
        "vcd",
        "--out",
        vcd_flat.string(),
        "--max-bytes",
        "100",
        "--json",
    });
    atk::test::check(flat_small.code == atk::cli::ExitCode::invalid_args,
                     "vcd below true lower bound rejected");
    atk::test::check(flat_small.out.contains(R"("EXCEEDS_MAX_BYTES")"), "vcd bound error code");
    assert_no_leftover(vcd_flat, "vcd bound rejection leaves no files");

    const auto flat_ok = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_flat.string(),
        "--format",
        "vcd",
        "--out",
        vcd_flat.string(),
        "--max-bytes",
        "1000000",
        "--json",
    });
    atk::test::check(flat_ok.code == atk::cli::ExitCode::ok, "vcd flat capture within max-bytes");
    atk::test::check(extract_json_uint(flat_ok.out, "bytes_written") == file_size_or_zero(vcd_flat),
                     "vcd flat bytes_written equals file size");
    atk::test::check(extract_json_uint(flat_ok.out, "bytes_written") < 1000ULL,
                     "vcd flat actual size is tiny regardless of sample count");
}

// 以 word_fn 流式生成通道位流（避免构造全量 u16 采样向量）。
void fill_channel_bit_streams(
    std::array<atk::proto::ChannelBitStream, atk::proto::k_channel_count>& streams,
    std::vector<std::vector<std::uint8_t>>& backing, const std::function<std::uint16_t(
                                                          std::uint64_t)>& word_fn,
    std::span<const std::uint8_t> enabled, std::uint64_t sample_count) {
    const auto byte_len = static_cast<std::size_t>((sample_count + 7ULL) / 8ULL);
    backing.resize(enabled.size());
    std::size_t slot = 0U;
    for (const std::uint8_t channel : enabled) {
        backing.at(slot).assign(byte_len, 0U);
        streams.at(channel) = {.bytes = backing.at(slot), .bit_offset = 0U, .enabled = true};
        ++slot;
    }
    for (std::uint64_t index = 0ULL; index < sample_count; ++index) {
        const auto word = static_cast<unsigned>(word_fn(index));
        std::size_t cur = 0U;
        for (const std::uint8_t channel : enabled) {
            if (((word >> channel) & 1U) != 0U) {
                auto& bits = backing.at(cur);
                const auto byte_index = static_cast<std::size_t>(index >> 3U);
                bits.at(byte_index) = static_cast<std::uint8_t>(bits.at(byte_index) |
                                                                (1U << (index & 7ULL)));
            }
            ++cur;
        }
    }
}

void write_capture_from_word_fn(
    const std::filesystem::path& bin_path, std::uint64_t sample_count,
    const std::function<std::uint16_t(std::uint64_t)>& word_fn,
    std::span<const std::uint8_t> enabled, std::uint64_t rate_hz) {
    std::array<atk::proto::ChannelBitStream, atk::proto::k_channel_count> streams{};
    std::vector<std::vector<std::uint8_t>> backing;
    fill_channel_bit_streams(streams, backing, word_fn, enabled, sample_count);
    const atk::storage::CaptureMetaParams meta{
        .sample_rate_hz = rate_hz,
        .captured_samples = sample_count,
        .trigger_sample_index = 0ULL,
        .triggered = false,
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
    const auto wr = atk::storage::write_capture_files(bin_path.string(), streams, meta, chunk);
    atk::test::check(wr.has_value(), "write capture fixture from word_fn");
}

void test_vcd_large_low_activity(const std::filesystem::path& dir) {
    // 大而低活动的捕获（>= 20M 采样、1 通道、极少量边沿）：移除最坏上界后，
    // 默认 --max-bytes 256MiB 下 VCD 导出成功且真实体积很小。
    const std::filesystem::path bin_path = dir / "vcd_big.bin";
    constexpr std::uint64_t k_big_samples = 20000000ULL;
    const std::array<std::uint8_t, 1U> enabled = {0U};
    // 每 1M 采样翻转一次 D0，首样值为 0。
    const auto word_fn = [](std::uint64_t index) {
        return static_cast<std::uint16_t>((index / 1000000ULL) & 1ULL);
    };
    write_capture_from_word_fn(bin_path, k_big_samples, word_fn, enabled, 25000000ULL);

    const std::filesystem::path vcd_path = dir / "vcd_big.vcd";
    const auto res = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_path.string(),
        "--format",
        "vcd",
        "--out",
        vcd_path.string(),
        "--json",
    });
    atk::test::check(res.code == atk::cli::ExitCode::ok,
                     "vcd large low-activity export succeeds under default max-bytes");
    atk::test::check(extract_json_uint(res.out, "exported_samples") == k_big_samples,
                     "vcd large capture exported sample count");
    const std::uint64_t written = extract_json_uint(res.out, "bytes_written");
    atk::test::check(written < 10000ULL, "vcd large low-activity output stays small");
    const std::string vcd_text = read_text_file(vcd_path);
    atk::test::check(vcd_text.contains("$timescale 40 ns $end"), "vcd large capture timescale");
    atk::test::check(vcd_text.ends_with("#20000000\n"),
                     "vcd large capture final timestamp is sample count");
}

void test_cli_window_clipping(const std::filesystem::path& dir) {
    const std::filesystem::path bin_path = dir / "win.bin";
    const auto samples = make_pattern_samples(400ULL);
    const std::array<std::uint8_t, 3U> enabled = {0U, 3U, 9U};
    write_capture_from_samples(bin_path, samples, 40ULL, enabled); // 触发在采样 40

    // --from 0ns --to 100ns -> [ceil(0/50), floor(100/50)] + t0 -> 采样 [40..42]
    const std::filesystem::path vcd_path = dir / "win.vcd";
    const auto res = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_path.string(),
        "--format",
        "vcd",
        "--out",
        vcd_path.string(),
        "--from",
        "0ns",
        "--to",
        "100ns",
        "--json",
    });
    atk::test::check(res.code == atk::cli::ExitCode::ok, "window clipped export exit 0");
    atk::test::check(extract_json_uint(res.out, "exported_samples") == 3ULL,
                     "clipped sample count");
    atk::test::check(extract_json_uint(res.out, "from_sample") == 40ULL, "window from_sample");
    atk::test::check(extract_json_uint(res.out, "to_sample") == 42ULL, "window to_sample");
    atk::test::check(extract_json_uint(res.out, "from_ns") == 0ULL, "window from_ns");
    atk::test::check(extract_json_uint(res.out, "to_ns") == 100ULL, "window to_ns");
    // 时间戳相对窗口起点：3 个采样 -> #0 初值 + 收尾 #3（最后一采样之后）。
    const std::string vcd_text = read_text_file(vcd_path);
    atk::test::check(vcd_text.contains("$var wire 1 ! D0 $end"), "vcd names keep original D0");
    atk::test::check(vcd_text.contains(R"($var wire 1 " D3 $end)"),
                     "vcd names keep original D3");
    atk::test::check(vcd_text.contains("$var wire 1 # D9 $end"), "vcd names keep original D9");
    atk::test::check(vcd_text.ends_with("#3\n"), "vcd final timestamp is exported sample count");
}

void test_cli_window_defaults(const std::filesystem::path& dir) {
    const std::filesystem::path bin_path = dir / "win.bin";

    // 省略 --from/--to -> 整个捕获窗口；只给 --from / --to 的半开窗裁剪。
    const auto full_res = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_path.string(),
        "--format",
        "sr",
        "--out",
        (dir / "win.sr").string(),
        "--json",
    });
    atk::test::check(extract_json_uint(full_res.out, "exported_samples") == 400ULL,
                     "omitted window spans full capture");

    const auto from_only = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_path.string(),
        "--format",
        "sr",
        "--out",
        (dir / "win_f.sr").string(),
        "--from",
        "2us",
        "--json",
    });
    atk::test::check(from_only.code == atk::cli::ExitCode::ok, "from-only export exit 0");
    atk::test::check(extract_json_uint(from_only.out, "exported_samples") == 320ULL,
                     "from-only window count (ceil(2000/50)+40=80..399)");

    const auto to_only = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_path.string(),
        "--format",
        "sr",
        "--out",
        (dir / "win_t.sr").string(),
        "--to",
        "100ns",
        "--json",
    });
    atk::test::check(to_only.code == atk::cli::ExitCode::ok, "to-only export exit 0");
    atk::test::check(extract_json_uint(to_only.out, "exported_samples") == 43ULL,
                     "to-only window count (0..floor(100/50)+40)");
}

void test_cli_window_errors(const std::filesystem::path& dir) {
    const std::filesystem::path bin_path = dir / "win.bin";

    // 逆序窗口 -> 2；窗口完全落在捕获范围外 -> 2（空窗）；未启用通道 -> 2。
    const auto reversed = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_path.string(),
        "--format",
        "vcd",
        "--out",
        (dir / "bad.vcd").string(),
        "--from",
        "5ns",
        "--to",
        "1ns",
        "--json",
    });
    atk::test::check(reversed.code == atk::cli::ExitCode::invalid_args, "reversed window exit 2");
    atk::test::check(reversed.out.contains(R"("INVALID_ARGS")"), "reversed window error code");
    assert_no_leftover(dir / "bad.vcd", "reversed window leaves no files");

    const auto beyond = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_path.string(),
        "--format",
        "vcd",
        "--out",
        (dir / "empty.vcd").string(),
        "--from",
        "100s",
        "--json",
    });
    atk::test::check(beyond.code == atk::cli::ExitCode::invalid_args, "empty window exit 2");
    atk::test::check(beyond.out.contains(R"("INVALID_ARGS")"), "empty window error code");
    assert_no_leftover(dir / "empty.vcd", "empty window leaves no files");

    const auto not_enabled = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_path.string(),
        "--format",
        "sr",
        "--out",
        (dir / "bad_ch.sr").string(),
        "--channels",
        "1",
        "--json",
    });
    atk::test::check(not_enabled.code == atk::cli::ExitCode::invalid_args,
                     "non-enabled channel exit 2");
    atk::test::check(not_enabled.out.contains(R"("INVALID_ARGS")"), "non-enabled channel code");
    assert_no_leftover(dir / "bad_ch.sr", "non-enabled channel leaves no files");
}

void test_corrupt_missing_meta_and_length(const std::filesystem::path& dir) {
    const std::filesystem::path base_bin = dir / "corrupt_base.bin";

    // 缺少 .meta.json -> 6
    const std::filesystem::path orphan_bin = dir / "orphan.bin";
    std::filesystem::copy_file(base_bin, orphan_bin,
                               std::filesystem::copy_options::overwrite_existing);
    const auto orphan = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        orphan_bin.string(),
        "--format",
        "vcd",
        "--out",
        (dir / "o.vcd").string(),
        "--json",
    });
    atk::test::check(orphan.code == atk::cli::ExitCode::internal_error, "missing meta exit 6");
    atk::test::check(orphan.out.contains(R"("CORRUPT_INPUT")"), "missing meta error code");
    assert_no_leftover(dir / "o.vcd", "missing meta leaves no output");

    // 文件长度 != captured_samples*2 -> 6
    const std::filesystem::path short_bin = dir / "short.bin";
    std::filesystem::copy_file(base_bin, short_bin,
                               std::filesystem::copy_options::overwrite_existing);
    std::filesystem::copy_file(base_bin.string() + ".meta.json", short_bin.string() + ".meta.json",
                               std::filesystem::copy_options::overwrite_existing);
    std::filesystem::resize_file(short_bin, std::filesystem::file_size(short_bin) - 2U);
    const auto short_res = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        short_bin.string(),
        "--format",
        "vcd",
        "--out",
        (dir / "s.vcd").string(),
        "--json",
    });
    atk::test::check(short_res.code == atk::cli::ExitCode::internal_error,
                     "length mismatch exit 6");
    atk::test::check(short_res.out.contains(R"("CORRUPT_INPUT")"), "length mismatch error code");
    assert_no_leftover(dir / "s.vcd", "length mismatch leaves no output");
}

void test_corrupt_sha(const std::filesystem::path& dir) {
    const std::filesystem::path base_bin = dir / "corrupt_base.bin";

    // SHA-256 不匹配 -> 6；--no-verify 放行退出 0
    const std::filesystem::path sha_bin = dir / "sha.bin";
    std::filesystem::copy_file(base_bin, sha_bin, std::filesystem::copy_options::overwrite_existing);
    std::filesystem::copy_file(base_bin.string() + ".meta.json", sha_bin.string() + ".meta.json",
                               std::filesystem::copy_options::overwrite_existing);
    {
        std::vector<std::uint8_t> bytes = read_file_bytes(sha_bin);
        bytes.at(5U) = static_cast<std::uint8_t>(bytes.at(5U) ^ 0x01U);
        write_bytes_file(sha_bin, bytes);
    }
    const auto sha_res = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        sha_bin.string(),
        "--format",
        "vcd",
        "--out",
        (dir / "sh.vcd").string(),
        "--json",
    });
    atk::test::check(sha_res.code == atk::cli::ExitCode::internal_error, "sha mismatch exit 6");
    atk::test::check(sha_res.out.contains(R"("CORRUPT_INPUT")"), "sha mismatch error code");
    assert_no_leftover(dir / "sh.vcd", "sha mismatch leaves no output");

    const auto nv_res = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        sha_bin.string(),
        "--format",
        "vcd",
        "--out",
        (dir / "nv.vcd").string(),
        "--no-verify",
        "--json",
    });
    atk::test::check(nv_res.code == atk::cli::ExitCode::ok, "--no-verify skips sha check");
    atk::test::check(std::filesystem::exists(dir / "nv.vcd"), "--no-verify wrote output");
}

void test_corrupt_trigger_index(const std::filesystem::path& dir) {
    const std::filesystem::path base_bin = dir / "corrupt_base.bin";

    // trigger_sample_index 越界 -> 6（改写 .meta.json 的触发序号，SHA 仍匹配）
    const std::filesystem::path trig_bin = dir / "trig.bin";
    std::filesystem::copy_file(base_bin, trig_bin, std::filesystem::copy_options::overwrite_existing);
    std::filesystem::copy_file(base_bin.string() + ".meta.json", trig_bin.string() + ".meta.json",
                               std::filesystem::copy_options::overwrite_existing);
    const std::filesystem::path trig_meta = trig_bin.string() + ".meta.json";
    std::string meta_text = read_text_file(trig_meta);
    const std::string needle = R"("trigger_sample_index":10)";
    const std::size_t pos = meta_text.find(needle);
    atk::test::check(pos != std::string::npos, "meta has trigger_sample_index");
    meta_text.replace(pos, needle.size(), R"("trigger_sample_index":99999)");
    const std::vector<std::uint8_t> meta_bytes(meta_text.begin(), meta_text.end());
    write_bytes_file(trig_meta, meta_bytes);
    const auto trig_res = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        trig_bin.string(),
        "--format",
        "vcd",
        "--out",
        (dir / "t.vcd").string(),
        "--json",
    });
    atk::test::check(trig_res.code == atk::cli::ExitCode::internal_error,
                     "trigger index out of range exit 6");
    atk::test::check(trig_res.out.contains(R"("CORRUPT_INPUT")"),
                     "trigger index out of range error code");
    assert_no_leftover(dir / "t.vcd", "trigger index corruption leaves no output");
}

void test_cli_json_contract(const std::filesystem::path& dir) {
    const std::filesystem::path bin_path = dir / "sr_small.bin";

    // --json 成功：stdout 恰好一个 JSON 对象，字段齐备；stderr 为空。
    const auto ok_res = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_path.string(),
        "--format",
        "sr",
        "--out",
        (dir / "contract.sr").string(),
        "--json",
    });
    atk::test::check(ok_res.code == atk::cli::ExitCode::ok, "contract export exit 0");
    assert_single_json_line(ok_res.out, "export --json single object");
    atk::test::check(ok_res.out.contains(R"("schema_version":"1.0")"), "schema_version field");
    atk::test::check(ok_res.out.contains(R"("ok":true)"), "ok field");
    atk::test::check(ok_res.out.contains(R"("command":"export")"), "command field");
    atk::test::check(ok_res.out.contains(R"("format":"sr")"), "format field");
    atk::test::check(ok_res.out.contains(R"("output":")" + (dir / "contract.sr").string()),
                     "output path field");
    atk::test::check(ok_res.out.contains(R"("bytes_written":)"), "bytes_written field");
    atk::test::check(ok_res.out.contains(R"("exported_samples":)"), "exported_samples field");
    atk::test::check(ok_res.out.contains(R"("sample_rate_hz":20000000)"), "sample_rate_hz field");
    atk::test::check(ok_res.out.contains(R"("channels":[0,3,9])"), "channels field");
    atk::test::check(ok_res.out.contains(R"("window":{)"), "window field");
    atk::test::check(ok_res.err.empty(), "export --json stderr empty");
}

void test_cli_text_and_errors(const std::filesystem::path& dir) {
    const std::filesystem::path bin_path = dir / "sr_small.bin";

    // 非 --json 成功：stdout 人类可读文本；stderr 为空。
    const auto text_res = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_path.string(),
        "--format",
        "sr",
        "--out",
        (dir / "contract2.sr").string(),
    });
    atk::test::check(text_res.code == atk::cli::ExitCode::ok, "text export exit 0");
    atk::test::check(text_res.out.starts_with("export: in="), "text output prefix");
    atk::test::check(text_res.out.contains("channels=0,3,9"), "text channels list");
    atk::test::check(text_res.err.empty(), "text export stderr empty");

    // 失败路径：--json 恰好一个错误对象；退出码 2。
    const auto bad_format = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_path.string(),
        "--format",
        "bogus",
        "--out",
        (dir / "x.sr").string(),
        "--json",
    });
    atk::test::check(bad_format.code == atk::cli::ExitCode::invalid_args, "bad format exit 2");
    assert_single_json_line(bad_format.out, "bad format single json");
    atk::test::check(bad_format.out.contains(R"("INVALID_ARGS")"), "bad format error code");

    const auto no_out = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_path.string(),
        "--format",
        "sr",
        "--json",
    });
    atk::test::check(no_out.code == atk::cli::ExitCode::invalid_args, "missing --out exit 2");

    const auto no_format = run_cli_strings({
        "atk-cli",
        "export",
        "--in",
        bin_path.string(),
        "--out",
        (dir / "y.sr").string(),
        "--json",
    });
    atk::test::check(no_format.code == atk::cli::ExitCode::invalid_args, "missing --format exit 2");

    // --help：退出 0，输出用法，无 deferred 字样。
    const auto help_res = run_cli_strings({"atk-cli", "export", "--help"});
    atk::test::check(help_res.code == atk::cli::ExitCode::ok, "export --help exit 0");
    atk::test::check(help_res.out.starts_with("usage: atk-cli export"), "export help usage line");
    atk::test::check(!help_res.out.contains("deferred"), "export help has no deferred note");
}

void write_common_fixtures(const std::filesystem::path& dir) {
    const auto samples = make_pattern_samples(100ULL);
    const std::array<std::uint8_t, 3U> enabled = {0U, 3U, 9U};
    write_capture_from_samples(dir / "sr_small.bin", samples, 0ULL, enabled);
    write_capture_from_samples(dir / "corrupt_base.bin", samples, 10ULL, enabled);
}

void write_window_fixture(const std::filesystem::path& dir) {
    const auto samples = make_pattern_samples(400ULL);
    const std::array<std::uint8_t, 3U> enabled = {0U, 3U, 9U};
    write_capture_from_samples(dir / "win.bin", samples, 40ULL, enabled);
}

} // namespace

int main() {
    const std::filesystem::path tmp_dir =
        std::filesystem::temp_directory_path() / "atk_cli_test_storage_export";
    std::filesystem::remove_all(tmp_dir);
    std::filesystem::create_directories(tmp_dir);

    test_vcd_known_pattern(tmp_dir);
    write_common_fixtures(tmp_dir);
    test_sr_zip_structure(tmp_dir);
    test_sr_unitsize1(tmp_dir);
    test_sr_chunking_large(tmp_dir);
    test_sr_max_bytes(tmp_dir);
    test_vcd_max_bytes(tmp_dir);
    test_vcd_bound_vs_actual(tmp_dir);
    test_vcd_large_low_activity(tmp_dir);
    write_window_fixture(tmp_dir);
    test_cli_window_clipping(tmp_dir);
    test_cli_window_defaults(tmp_dir);
    test_cli_window_errors(tmp_dir);
    test_corrupt_missing_meta_and_length(tmp_dir);
    test_corrupt_sha(tmp_dir);
    test_corrupt_trigger_index(tmp_dir);
    test_cli_json_contract(tmp_dir);
    test_cli_text_and_errors(tmp_dir);

    std::filesystem::remove_all(tmp_dir);
    static_cast<void>(std::puts("test_storage_export: ok"));
    return 0;
}
