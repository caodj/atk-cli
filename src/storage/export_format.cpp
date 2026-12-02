#include "storage/export_format.hpp"

#include "core/sys_posix.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace atk::storage {
namespace {

constexpr std::uint64_t k_sr_chunk_bytes = 4194304ULL; // .sr 每片 <= 4 MiB（SPEC §5.2 第 7 项）
constexpr std::size_t k_sr_min_unitsize = 1U;
constexpr std::size_t k_sr_max_unitsize = 2U;
constexpr char k_vcd_id_base = '!';                        // 首个通道的 VCD id 字符（'!'..'0'）
constexpr std::uint64_t k_zip32_max_bytes = 4294967295ULL; // ZIP32 偏移/大小上限（4 GiB）
constexpr std::uint16_t k_zip_method_store = 0U;           // STORE（无压缩）
constexpr std::uint16_t k_zip_version_needed = 20U;
constexpr std::uint32_t k_crc32_reflected_poly = 0xEDB88320U; // IEEE 反射多项式
constexpr std::uint64_t k_vcd_initial_line_bytes = 2ULL;  // "#0" + '\n'
constexpr std::uint64_t k_vcd_change_line_bytes = 3ULL;   // 值字符 + id 字符 + '\n'
constexpr std::uint64_t k_vcd_final_line_fixed_bytes = 2ULL; // '#' + '\n'（数值位数另计）

// ============================================================================
// 输出字节流与 CRC-32（IEEE，反射多项式，初值 0xFFFFFFFF、输出按位取反）
// ============================================================================

struct OutSink {
    std::FILE* file{nullptr};
    std::uint64_t bytes{0ULL};
    bool failed{false};

    void write_text(std::string_view text) noexcept {
        if (failed || text.empty()) {
            return;
        }
        if (std::fwrite(text.data(), 1U, text.size(), file) != text.size()) {
            failed = true;
            return;
        }
        bytes += static_cast<std::uint64_t>(text.size());
    }

    void write_bytes(const void* data, std::size_t len) noexcept {
        if (failed || len == 0U) {
            return;
        }
        if (std::fwrite(data, 1U, len, file) != len) {
            failed = true;
            return;
        }
        bytes += static_cast<std::uint64_t>(len);
    }

    void write_u16_le(std::uint16_t value) noexcept {
        const std::array<std::uint8_t, 2U> raw = {
            static_cast<std::uint8_t>(value & 0xFFU),
            static_cast<std::uint8_t>(value >> 8U),
        };
        write_bytes(raw.data(), raw.size());
    }

    void write_u32_le(std::uint32_t value) noexcept {
        const std::array<std::uint8_t, 4U> raw = {
            static_cast<std::uint8_t>(value & 0xFFU),
            static_cast<std::uint8_t>((value >> 8U) & 0xFFU),
            static_cast<std::uint8_t>((value >> 16U) & 0xFFU),
            static_cast<std::uint8_t>((value >> 24U) & 0xFFU),
        };
        write_bytes(raw.data(), raw.size());
    }
};

using Crc32Table = std::array<std::uint32_t, 256U>;

[[nodiscard]] Crc32Table make_crc32_table() noexcept {
    Crc32Table table{};
    for (std::size_t index = 0U; index < table.size(); ++index) {
        auto value = static_cast<std::uint32_t>(index);
        for (unsigned bit = 0U; bit < 8U; ++bit) {
            value = ((value & 1U) != 0U) ? ((value >> 1U) ^ k_crc32_reflected_poly) : (value >> 1U);
        }
        table.at(index) = value;
    }
    return table;
}

class Crc32 {
  public:
    explicit Crc32(const Crc32Table& table) noexcept : table_(&table) {}

    void update(const void* data, std::size_t len) noexcept {
        if (len == 0U) {
            return;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        const auto* base = static_cast<const std::uint8_t*>(data);
        const std::span<const std::uint8_t> bytes{base, len};
        std::uint32_t crc = running_;
        for (const std::uint8_t byte : bytes) {
            crc = table_->at((crc ^ byte) & 0xFFU) ^ (crc >> 8U);
        }
        running_ = crc;
    }

    // 标准 IEEE CRC-32 输出（与 ZIP 规范一致）。
    [[nodiscard]] std::uint32_t value() const noexcept { return ~running_; }

  private:
    const Crc32Table* table_;
    std::uint32_t running_{0xFFFFFFFFULL};
};

// ============================================================================
// 失败清理与落盘收尾（任何失败删除 .tmp，不留半成品）
// ============================================================================

[[nodiscard]] std::string tmp_path_for(std::string_view out_path) noexcept {
    std::string tmp{out_path};
    tmp.append(".tmp");
    return tmp;
}

void close_quiet(OutSink& sink) noexcept {
    if (sink.file != nullptr) {
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
        static_cast<void>(std::fclose(sink.file));
        sink.file = nullptr;
    }
}

[[nodiscard]] std::expected<ExportResult, ExportError>
fail_export(OutSink& sink, const std::string& tmp_path, ExportError err) noexcept {
    close_quiet(sink);
    static_cast<void>(std::remove(tmp_path.c_str()));
    return std::unexpected(err);
}

[[nodiscard]] std::expected<ExportResult, ExportError>
finish_export(OutSink& sink, const ExportOptions& options, const std::string& out_path,
              const std::string& tmp_path) noexcept {
    if (sink.failed) {
        return fail_export(sink, tmp_path, ExportError::write_failed);
    }
    const bool synced = core::sync_file(sink.file);
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    const int close_rc = std::fclose(sink.file);
    sink.file = nullptr;
    if (!synced || close_rc != 0) {
        static_cast<void>(std::remove(tmp_path.c_str()));
        return std::unexpected(ExportError::sync_failed);
    }
    if (std::rename(tmp_path.c_str(), out_path.c_str()) != 0) {
        static_cast<void>(std::remove(tmp_path.c_str()));
        return std::unexpected(ExportError::rename_failed);
    }
    return ExportResult{.bytes_written = sink.bytes, .samples_exported = options.sample_count};
}

// ============================================================================
// 公共校验
// ============================================================================

[[nodiscard]] std::uint16_t channel_bit(std::uint8_t channel) noexcept {
    return static_cast<std::uint16_t>(1U << channel);
}

[[nodiscard]] std::expected<std::uint16_t, ExportError>
build_channel_mask(std::span<const std::uint8_t> channels) noexcept {
    std::uint16_t mask = 0U;
    for (const std::uint8_t channel : channels) {
        if (channel >= 16U) {
            return std::unexpected(ExportError::invalid_argument);
        }
        const std::uint16_t bit = channel_bit(channel);
        if ((mask & bit) != 0U) {
            return std::unexpected(ExportError::invalid_argument); // 调用方保证升序无重复
        }
        mask = static_cast<std::uint16_t>(mask | bit);
    }
    return mask;
}

[[nodiscard]] std::expected<std::uint16_t, ExportError>
validate_export_options(const CaptureInput& input, const ExportOptions& options) noexcept {
    if (options.channels.empty() || options.sample_count == 0ULL || options.period_ns == 0ULL ||
        options.sample_rate_hz == 0ULL || options.out_path.empty() || options.max_bytes == 0ULL) {
        return std::unexpected(ExportError::invalid_argument);
    }
    const CaptureMetadata& meta = input.metadata();
    if (options.from_sample > meta.captured_samples ||
        options.sample_count > meta.captured_samples - options.from_sample) {
        return std::unexpected(ExportError::invalid_argument);
    }
    return build_channel_mask(options.channels);
}

[[nodiscard]] std::size_t decimal_digit_count(std::uint64_t value) noexcept {
    std::size_t digits = 1U;
    while (value >= 10ULL) {
        value /= 10ULL;
        ++digits;
    }
    return digits;
}

// ============================================================================
// VCD 写出
// ============================================================================

[[nodiscard]] std::string build_vcd_header(const ExportOptions& options) noexcept {
    std::string text;
    text.append("$version atk-cli ");
    text.append(options.tool_version);
    text.append(" $end\n$timescale ");
    // $timescale 取采样周期本身（period_ns ns）时，sigrok 以 1e12 / (period_ns ps)
    // 恢复出精确采样率，且采样序号时间戳逐点对齐（SPEC §5.2 第 7 项 ④）。
    text.append(std::to_string(options.period_ns));
    text.append(" ns $end\n$scope module logic $end\n");
    std::size_t index = 0U;
    for (const std::uint8_t channel : options.channels) {
        text.append("$var wire 1 ");
        text.push_back(static_cast<char>(k_vcd_id_base + static_cast<char>(index)));
        text.append(" D");
        text.append(std::to_string(channel));
        text.append(" $end\n");
        ++index;
    }
    text.append("$upscope $end\n$enddefinitions $end\n");
    return text;
}

// VCD 预检体积的真实下界：头 + "#0" 初值行 + 收尾时间戳行。仅变化行只会增加字节数，
// 低活动信号的真实输出就等于该下界；不采用最坏情形上界（会错误拒绝低活动大捕获）。
[[nodiscard]] std::uint64_t vcd_output_lower_bound(std::size_t header_bytes,
                                                   const ExportOptions& options) noexcept {
    const std::uint64_t initial_lines =
        k_vcd_initial_line_bytes + (k_vcd_change_line_bytes * options.channels.size());
    const std::uint64_t final_line =
        k_vcd_final_line_fixed_bytes + static_cast<std::uint64_t>(decimal_digit_count(options.sample_count));
    return static_cast<std::uint64_t>(header_bytes) + initial_lines + final_line;
}

void emit_vcd_timestamp(OutSink& sink, std::uint64_t sample_index) noexcept {
    std::string text = "#";
    text.append(std::to_string(sample_index));
    text.push_back('\n');
    sink.write_text(text);
}

void emit_vcd_change(OutSink& sink, std::size_t channel_index, unsigned level) noexcept {
    const std::array<char, 3U> line = {
        (level != 0U) ? '1' : '0',
        static_cast<char>(k_vcd_id_base + static_cast<char>(channel_index)),
        '\n',
    };
    sink.write_text(std::string_view{line.data(), line.size()});
}

void emit_vcd_sample_changes(OutSink& sink, const ExportOptions& options, std::uint64_t sample_index,
                             std::uint16_t word, std::uint16_t prev) noexcept {
    const auto changed = static_cast<std::uint16_t>(word ^ prev);
    if (changed == 0U) {
        return;
    }
    emit_vcd_timestamp(sink, sample_index);
    std::size_t index = 0U;
    for (const std::uint8_t channel : options.channels) {
        const std::uint16_t bit = channel_bit(channel);
        if ((changed & bit) == 0U) {
            ++index;
            continue;
        }
        emit_vcd_change(sink, index, (word & bit) != 0U ? 1U : 0U);
        ++index;
    }
}

void emit_vcd_initial_values(OutSink& sink, const ExportOptions& options,
                             std::uint16_t first_word) noexcept {
    emit_vcd_timestamp(sink, 0ULL);
    std::size_t index = 0U;
    for (const std::uint8_t channel : options.channels) {
        emit_vcd_change(sink, index, ((static_cast<unsigned>(first_word) >> channel) & 1U) != 0U
                                         ? 1U
                                         : 0U); // #0 初值
        ++index;
    }
}

// VCD 流式扫描状态（避免超参函数签名）。
struct VcdStreamState {
    OutSink* sink{nullptr};
    const ExportOptions* options{nullptr};
    std::uint16_t mask{0U};
    std::uint16_t prev{0U};
    std::uint64_t next_index{1ULL};
    bool exceeded{false};
};

// 扫描一个读块：仅对发生变化的采样发时间戳与变化行；超出预算即置 exceeded。
void scan_vcd_samples(VcdStreamState& state, std::span<const std::uint16_t> samples) noexcept {
    for (const std::uint16_t raw_word : samples) {
        const auto word = static_cast<std::uint16_t>(raw_word & state.mask);
        if (word != state.prev) {
            emit_vcd_sample_changes(*state.sink, *state.options, state.next_index, word, state.prev);
            state.prev = word;
        }
        if (state.sink->bytes > state.options->max_bytes) {
            state.exceeded = true;
            return;
        }
        ++state.next_index;
    }
}

[[nodiscard]] std::expected<void, ExportError>
stream_vcd_body(CaptureInput& input, OutSink& sink, const ExportOptions& options,
                std::uint16_t mask) noexcept {
    if (!input.seek_sample(options.from_sample).has_value()) {
        return std::unexpected(ExportError::read_failed);
    }
    std::vector<std::uint16_t> block(k_stream_read_chunk_samples);
    const auto first_res = input.read_samples(std::span<std::uint16_t>{block}.first(1U));
    if (!first_res.has_value() || *first_res != 1U) {
        return std::unexpected(ExportError::read_failed);
    }
    const auto first_word = static_cast<std::uint16_t>(block.front() & mask);
    emit_vcd_initial_values(sink, options, first_word);

    VcdStreamState state{.sink = &sink, .options = &options, .mask = mask, .prev = first_word};
    std::uint64_t remaining = options.sample_count - 1ULL;
    while (remaining > 0ULL) {
        if (core::interrupt_requested()) {
            return std::unexpected(ExportError::interrupted);
        }
        const auto want = static_cast<std::size_t>(
            std::min<std::uint64_t>(remaining, static_cast<std::uint64_t>(block.size())));
        const auto got = input.read_samples(std::span<std::uint16_t>{block}.first(want));
        if (!got.has_value() || *got != want) {
            return std::unexpected(ExportError::read_failed);
        }
        scan_vcd_samples(state, std::span<const std::uint16_t>{block}.first(want));
        if (state.exceeded) {
            return std::unexpected(ExportError::exceeds_max_bytes);
        }
        remaining -= static_cast<std::uint64_t>(want);
    }
    // 收尾时间戳为导出采样数（最后一采样之后）：sigrok 的 VCD 输入按
    // 最终时间戳 / 采样周期恢复采样数，写成 <导出采样数> 恰好还原全部采样。
    emit_vcd_timestamp(sink, options.sample_count);
    if (sink.bytes > options.max_bytes) {
        return std::unexpected(ExportError::exceeds_max_bytes);
    }
    return {};
}

[[nodiscard]] std::expected<ExportResult, ExportError>
write_vcd_export(CaptureInput& input, const ExportOptions& options, std::uint16_t mask,
                 const std::string& out_path, const std::string& tmp_path) noexcept {
    const std::string header = build_vcd_header(options);
    if (vcd_output_lower_bound(header.size(), options) > options.max_bytes) {
        return std::unexpected(ExportError::exceeds_max_bytes);
    }
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    std::FILE* file = std::fopen(tmp_path.c_str(), "wb");
    if (file == nullptr) {
        return std::unexpected(ExportError::open_failed);
    }
    OutSink sink{.file = file, .bytes = 0ULL, .failed = false};
    sink.write_text(header);
    const auto body = stream_vcd_body(input, sink, options, mask);
    if (!body.has_value()) {
        return fail_export(sink, tmp_path, body.error());
    }
    return finish_export(sink, options, out_path, tmp_path);
}

// ============================================================================
// .sr 写出（最小 ZIP STORE）
// ============================================================================

struct ZipEntry {
    std::string name;
    std::uint32_t crc{0U};
    std::uint32_t size{0U};
    std::uint64_t offset{0ULL};
};

struct RatePrefix {
    std::uint64_t base;
    std::string_view suffix;
};

void append_samplerate_text(std::string& dst, std::uint64_t rate_hz) noexcept {
    // sigrok 会话文件惯例形如 "20 MHz"；表 4.6 各档位均可被 1e6 整除，落到 MHz 分支。
    constexpr std::array<RatePrefix, 4U> prefixes = {
        RatePrefix{.base = 1000000000ULL, .suffix = " GHz"},
        RatePrefix{.base = 1000000ULL, .suffix = " MHz"},
        RatePrefix{.base = 1000ULL, .suffix = " kHz"},
        RatePrefix{.base = 1ULL, .suffix = " Hz"},
    };
    for (const RatePrefix& prefix : prefixes) {
        if (rate_hz >= prefix.base && ((rate_hz % prefix.base) == 0ULL)) {
            dst.append(std::to_string(rate_hz / prefix.base));
            dst.append(prefix.suffix);
            return;
        }
    }
    dst.append(std::to_string(rate_hz)); // 不可整除时退化为纯整数 Hz（sigrok 兼容）
}

[[nodiscard]] std::string build_sr_metadata(const ExportOptions& options, std::size_t total_probes,
                                            std::size_t unitsize) noexcept {
    // sigrok 会话格式：GKeyFile 兼容的 [global]/[device 1] 两节（sigrok.org Session file format）。
    std::string text;
    text.append("[global]\nsigrok version=");
    text.append(options.tool_version);
    text.append("\n\n[device 1]\ncapturefile=logic-1\ntotal probes=");
    text.append(std::to_string(total_probes));
    text.append("\nsamplerate=");
    append_samplerate_text(text, options.sample_rate_hz);
    text.append("\ntotal analog=0\n");
    for (const std::uint8_t channel : options.channels) {
        // probe 映射：保留原始位位置（probe k 对应采样字 bit k-1），probe 行只写选中通道。
        text.append("probe");
        text.append(std::to_string(static_cast<unsigned>(channel) + 1U));
        text.append("=D");
        text.append(std::to_string(channel));
        text.push_back('\n');
    }
    text.append("unitsize=");
    text.append(std::to_string(unitsize));
    text.push_back('\n');
    return text;
}

[[nodiscard]] std::uint64_t zip_entry_cost(std::size_t name_len, std::uint64_t data_len) noexcept {
    // 本地头 30 + 名字 + 数据 + 中央目录项 46 + 名字。
    return 76ULL + (2ULL * static_cast<std::uint64_t>(name_len)) + data_len;
}

void write_zip_local_header(OutSink& sink, std::string_view name, std::uint32_t crc,
                            std::uint32_t size) noexcept {
    sink.write_u32_le(0x04034B50U); // 本地文件头签名
    sink.write_u16_le(k_zip_version_needed);
    sink.write_u16_le(0U); // flags
    sink.write_u16_le(k_zip_method_store);
    sink.write_u16_le(0U); // 修改时间（固定 0 保持确定性输出）
    sink.write_u16_le(0U); // 修改日期
    sink.write_u32_le(crc);
    sink.write_u32_le(size); // 压缩大小 == 原始大小（STORE）
    sink.write_u32_le(size);
    sink.write_u16_le(static_cast<std::uint16_t>(name.size()));
    sink.write_u16_le(0U); // extra 长度
    sink.write_text(name);
}

void write_zip_central_directory(OutSink& sink, std::span<const ZipEntry> entries) noexcept {
    for (const ZipEntry& entry : entries) {
        sink.write_u32_le(0x02014B50U); // 中央目录项签名
        sink.write_u16_le(k_zip_version_needed); // version made by
        sink.write_u16_le(k_zip_version_needed); // version needed
        sink.write_u16_le(0U); // flags
        sink.write_u16_le(k_zip_method_store);
        sink.write_u16_le(0U); // 时间
        sink.write_u16_le(0U); // 日期
        sink.write_u32_le(entry.crc);
        sink.write_u32_le(entry.size);
        sink.write_u32_le(entry.size);
        sink.write_u16_le(static_cast<std::uint16_t>(entry.name.size()));
        sink.write_u16_le(0U); // extra
        sink.write_u16_le(0U); // comment
        sink.write_u16_le(0U); // 起始盘号
        sink.write_u16_le(0U); // 内部属性
        sink.write_u32_le(0U); // 外部属性
        sink.write_u32_le(static_cast<std::uint32_t>(entry.offset));
        sink.write_text(entry.name);
    }
}

void write_zip_eocd(OutSink& sink, std::size_t entry_count, std::uint64_t cd_size,
                    std::uint64_t cd_offset) noexcept {
    sink.write_u32_le(0x06054B50U); // EOCD 签名
    sink.write_u16_le(0U); // 盘号
    sink.write_u16_le(0U); // 中央目录所在盘
    sink.write_u16_le(static_cast<std::uint16_t>(entry_count));
    sink.write_u16_le(static_cast<std::uint16_t>(entry_count));
    sink.write_u32_le(static_cast<std::uint32_t>(cd_size));
    sink.write_u32_le(static_cast<std::uint32_t>(cd_offset));
    sink.write_u16_le(0U); // comment 长度
}

void write_fixed_zip_entry(OutSink& sink, const Crc32Table& table, std::vector<ZipEntry>& entries,
                           std::string_view name, std::string_view data) noexcept {
    Crc32 crc{table};
    crc.update(data.data(), data.size());
    ZipEntry entry{};
    entry.name = std::string{name};
    entry.offset = sink.bytes;
    entry.crc = crc.value();
    entry.size = static_cast<std::uint32_t>(data.size());
    write_zip_local_header(sink, name, entry.crc, entry.size);
    sink.write_bytes(data.data(), data.size());
    entries.push_back(std::move(entry));
}

// 读取一个 .sr 分片的采样并转换为掩码后的 LE 字节，恰好填满 dst 的前 bytes 字节。
[[nodiscard]] std::expected<void, ExportError>
fill_sr_chunk_bytes(CaptureInput& input, std::uint16_t mask, std::size_t unitsize,
                    std::vector<std::uint8_t>& dst, std::size_t bytes) noexcept {
    std::vector<std::uint16_t> word_block(k_stream_read_chunk_samples);
    std::size_t pos = 0U;
    while (pos < bytes) {
        const std::size_t want = std::min<std::size_t>(word_block.size(), (bytes - pos) / unitsize);
        const auto got = input.read_samples(std::span<std::uint16_t>{word_block}.first(want));
        if (!got.has_value() || *got != want) {
            return std::unexpected(ExportError::read_failed);
        }
        for (const std::uint16_t raw_word : std::span<const std::uint16_t>{word_block}.first(want)) {
            const auto masked = static_cast<std::uint16_t>(raw_word & mask);
            dst.at(pos) = static_cast<std::uint8_t>(masked & 0xFFU);
            if (unitsize == k_sr_max_unitsize) {
                dst.at(pos + 1U) = static_cast<std::uint8_t>(masked >> 8U);
                pos += 2U;
            } else {
                pos += 1U;
            }
        }
    }
    return {};
}

[[nodiscard]] std::uint64_t sr_chunk_bytes_at(std::uint64_t chunk_index, std::uint64_t chunk_total,
                                              std::uint64_t data_bytes) noexcept {
    const std::uint64_t remainder = data_bytes % k_sr_chunk_bytes;
    const bool is_last = (chunk_index + 1ULL == chunk_total);
    return (is_last && (remainder != 0ULL)) ? remainder : k_sr_chunk_bytes;
}

// .sr 分片写入上下文（避免超参函数签名）。
struct SrChunkContext {
    CaptureInput* input{nullptr};
    OutSink* sink{nullptr};
    const ExportOptions* options{nullptr};
    std::vector<ZipEntry>* entries{nullptr};
    std::uint16_t mask{0U};
    std::size_t unitsize{k_sr_min_unitsize};
    std::uint64_t data_bytes{0ULL};
    std::uint64_t chunk_total{0ULL};
};

[[nodiscard]] std::expected<void, ExportError> write_sr_chunks(const SrChunkContext& ctx) noexcept {
    const Crc32Table table = make_crc32_table();
    std::vector<std::uint8_t> byte_block(static_cast<std::size_t>(
        std::min<std::uint64_t>(ctx.data_bytes, k_sr_chunk_bytes)));
    std::string chunk_name;
    for (std::uint64_t chunk_index = 0ULL; chunk_index < ctx.chunk_total; ++chunk_index) {
        if (core::interrupt_requested()) {
            return std::unexpected(ExportError::interrupted);
        }
        chunk_name.clear();
        chunk_name.append("logic-1-");
        chunk_name.append(std::to_string(chunk_index + 1ULL));
        const auto bytes = static_cast<std::size_t>(
            sr_chunk_bytes_at(chunk_index, ctx.chunk_total, ctx.data_bytes));
        ZipEntry entry{};
        entry.name = chunk_name;
        entry.offset = ctx.sink->bytes;
        const auto filled =
            fill_sr_chunk_bytes(*ctx.input, ctx.mask, ctx.unitsize, byte_block, bytes);
        if (!filled.has_value()) {
            return std::unexpected(filled.error());
        }
        Crc32 crc{table};
        crc.update(byte_block.data(), bytes);
        entry.crc = crc.value();
        entry.size = static_cast<std::uint32_t>(bytes);
        write_zip_local_header(*ctx.sink, chunk_name, entry.crc, entry.size);
        ctx.sink->write_bytes(byte_block.data(), bytes);
        ctx.entries->push_back(std::move(entry));
        if (ctx.sink->failed) {
            return std::unexpected(ExportError::write_failed);
        }
        if (ctx.sink->bytes > ctx.options->max_bytes) {
            return std::unexpected(ExportError::exceeds_max_bytes);
        }
    }
    return {};
}

[[nodiscard]] std::expected<ExportResult, ExportError>
write_sr_export(CaptureInput& input, const ExportOptions& options, std::uint16_t mask,
                const std::string& out_path, const std::string& tmp_path) noexcept {
    const auto max_channel = options.channels.back();
    const std::size_t unitsize = (max_channel >= 8U) ? k_sr_max_unitsize : k_sr_min_unitsize;
    if (options.sample_count >
        (std::numeric_limits<std::uint64_t>::max() / static_cast<std::uint64_t>(unitsize))) {
        return std::unexpected(ExportError::invalid_argument);
    }
    const std::string metadata_text =
        build_sr_metadata(options, static_cast<std::size_t>(max_channel) + 1U, unitsize);
    const std::uint64_t data_bytes = options.sample_count * unitsize;
    const std::uint64_t chunk_total =
        (data_bytes / k_sr_chunk_bytes) + (((data_bytes % k_sr_chunk_bytes) != 0ULL) ? 1ULL : 0ULL);

    std::uint64_t predicted =
        zip_entry_cost(7U, 1ULL) + zip_entry_cost(8U, metadata_text.size()) + 22ULL;
    for (std::uint64_t chunk_index = 0ULL; chunk_index < chunk_total; ++chunk_index) {
        const std::uint64_t bytes = sr_chunk_bytes_at(chunk_index, chunk_total, data_bytes);
        predicted += zip_entry_cost(8U + decimal_digit_count(chunk_index + 1ULL), bytes);
    }
    if (predicted > options.max_bytes) {
        return std::unexpected(ExportError::exceeds_max_bytes);
    }
    if (predicted > k_zip32_max_bytes) {
        return std::unexpected(ExportError::invalid_argument); // v1 .sr 走 ZIP32，偏移上限 4 GiB
    }

    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    std::FILE* file = std::fopen(tmp_path.c_str(), "wb");
    if (file == nullptr) {
        return std::unexpected(ExportError::open_failed);
    }
    OutSink sink{.file = file, .bytes = 0ULL, .failed = false};
    if (!input.seek_sample(options.from_sample).has_value()) {
        return fail_export(sink, tmp_path, ExportError::read_failed);
    }

    const Crc32Table table = make_crc32_table();
    std::vector<ZipEntry> entries;
    entries.reserve(static_cast<std::size_t>(chunk_total) + 2U);
    write_fixed_zip_entry(sink, table, entries, "version", "2");
    write_fixed_zip_entry(sink, table, entries, "metadata", metadata_text);
    if (sink.failed) {
        return fail_export(sink, tmp_path, ExportError::write_failed);
    }

    const SrChunkContext ctx{.input = &input,
                             .sink = &sink,
                             .options = &options,
                             .entries = &entries,
                             .mask = mask,
                             .unitsize = unitsize,
                             .data_bytes = data_bytes,
                             .chunk_total = chunk_total,
    };
    if (const auto chunks = write_sr_chunks(ctx); !chunks.has_value()) {
        return fail_export(sink, tmp_path, chunks.error());
    }
    const std::uint64_t cd_offset = sink.bytes;
    write_zip_central_directory(sink, entries);
    write_zip_eocd(sink, entries.size(), sink.bytes - cd_offset, cd_offset);
    return finish_export(sink, options, out_path, tmp_path);
}

} // namespace

std::expected<ExportResult, ExportError> write_export_file(CaptureInput& input,
                                                           const ExportOptions& options) noexcept {
    const auto mask = validate_export_options(input, options);
    if (!mask.has_value()) {
        return std::unexpected(mask.error());
    }
    const std::string out_path{options.out_path};
    const std::string tmp_path = tmp_path_for(options.out_path);
    if (options.format == ExportFormat::vcd) {
        return write_vcd_export(input, options, *mask, out_path, tmp_path);
    }
    return write_sr_export(input, options, *mask, out_path, tmp_path);
}

} // namespace atk::storage
