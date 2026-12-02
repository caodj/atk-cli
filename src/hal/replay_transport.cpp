#include "hal/replay_transport.hpp"

#include "proto/constants.hpp"
#include "proto/frame.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace atk::hal {
namespace {

constexpr std::size_t k_max_frames_file_bytes =
    std::size_t{256U} * std::size_t{1024U} * std::size_t{1024U};

struct FileCloser {
    void operator()(std::FILE* file) const noexcept {
        if (file != nullptr) {
            // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
            static_cast<void>(std::fclose(file));
        }
    }
};

using UniqueFile = std::unique_ptr<std::FILE, FileCloser>;

[[nodiscard]] ReplayParseError make_parse_error(std::size_t line_number,
                                                std::string_view text) noexcept {
    ReplayParseError err{};
    err.line_number = line_number;
    const std::size_t copy_len = std::min(text.size(), ReplayParseError::k_max_message_len);
    std::ranges::copy(text.substr(0U, copy_len), err.message.begin());
    err.message_len = copy_len;
    return err;
}

[[nodiscard]] std::optional<std::uint8_t> parse_hex_nibble(char ch) noexcept {
    if (ch >= '0' && ch <= '9') {
        return static_cast<std::uint8_t>(ch - '0');
    }
    if (ch >= 'a' && ch <= 'f') {
        return static_cast<std::uint8_t>(10 + (ch - 'a'));
    }
    if (ch >= 'A' && ch <= 'F') {
        return static_cast<std::uint8_t>(10 + (ch - 'A'));
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<std::uint64_t> parse_u64_decimal(std::string_view token) noexcept {
    if (token.empty()) {
        return std::nullopt;
    }
    constexpr std::uint64_t k_max = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t acc = 0ULL;
    for (const char ch : token) {
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
        const auto digit = static_cast<std::uint64_t>(ch - '0');
        if (acc > (k_max - digit) / 10ULL) {
            return std::nullopt;
        }
        acc = (acc * 10ULL) + digit;
    }
    return acc;
}

[[nodiscard]] std::optional<std::int32_t> parse_i32_decimal(std::string_view token) noexcept {
    if (token.empty()) {
        return std::nullopt;
    }
    bool negative = false;
    std::string_view digits = token;
    if (digits.front() == '-') {
        negative = true;
        digits.remove_prefix(1U);
    }
    const auto mag = parse_u64_decimal(digits);
    if (!mag.has_value()) {
        return std::nullopt;
    }
    constexpr auto k_max_pos = static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max());
    if (!negative) {
        if (*mag > k_max_pos) {
            return std::nullopt;
        }
        return static_cast<std::int32_t>(*mag);
    }
    constexpr std::uint64_t k_max_neg = k_max_pos + 1ULL;
    if (*mag > k_max_neg) {
        return std::nullopt;
    }
    if (*mag == k_max_neg) {
        return std::numeric_limits<std::int32_t>::min();
    }
    return -static_cast<std::int32_t>(*mag);
}

[[nodiscard]] std::optional<std::uint8_t> parse_endpoint_hex(std::string_view token) noexcept {
    std::string_view hex = token;
    if (hex.size() >= 2U && hex.at(0) == '0' && (hex.at(1) == 'x' || hex.at(1) == 'X')) {
        hex.remove_prefix(2U);
    }
    if (hex.size() != 2U) {
        return std::nullopt;
    }
    const auto high = parse_hex_nibble(hex.at(0));
    const auto low = parse_hex_nibble(hex.at(1));
    if (!high.has_value() || !low.has_value()) {
        return std::nullopt;
    }
    return static_cast<std::uint8_t>((static_cast<unsigned>(*high) << 4U) |
                                     static_cast<unsigned>(*low));
}

[[nodiscard]] std::optional<std::vector<std::uint8_t>>
parse_hex_payload(std::string_view hex, std::size_t expected_len) noexcept {
    if (hex.size() != expected_len * 2U) {
        return std::nullopt;
    }
    std::vector<std::uint8_t> out;
    out.reserve(expected_len);
    for (std::size_t idx = 0U; idx < expected_len; ++idx) {
        const auto high = parse_hex_nibble(hex.at(idx * 2U));
        const auto low = parse_hex_nibble(hex.at((idx * 2U) + 1U));
        if (!high.has_value() || !low.has_value()) {
            return std::nullopt;
        }
        out.push_back(static_cast<std::uint8_t>((static_cast<unsigned>(*high) << 4U) |
                                                static_cast<unsigned>(*low)));
    }
    return out;
}

struct LineTokens {
    std::array<std::string_view, 6U> fields{};
    std::size_t count{0U};
};

[[nodiscard]] std::optional<LineTokens> split_single_space_fields(std::string_view line) noexcept {
    LineTokens tokens{};
    std::size_t pos = 0U;
    for (std::size_t idx = 0U; idx < 6U; ++idx) {
        const std::size_t space_pos = line.find(' ', pos);
        if (space_pos == std::string_view::npos) {
            tokens.fields.at(idx) = line.substr(pos);
            tokens.count = idx + 1U;
            return tokens;
        }
        tokens.fields.at(idx) = line.substr(pos, space_pos - pos);
        pos = space_pos + 1U;
        if (idx == 5U) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

[[nodiscard]] std::expected<ReplayRecord, ReplayParseError>
parse_frames_line(std::string_view line, std::size_t line_number) noexcept {
    const auto tokens = split_single_space_fields(line);
    if (!tokens.has_value() || tokens->count < 5U) {
        return std::unexpected(make_parse_error(line_number, "malformed .frames field count"));
    }

    const auto t_us = parse_u64_decimal(tokens->fields.at(0));
    if (!t_us.has_value()) {
        return std::unexpected(make_parse_error(line_number, "invalid t_us field"));
    }

    Direction dir = Direction::in;
    if (tokens->fields.at(1) == "OUT") {
        dir = Direction::out;
    } else if (tokens->fields.at(1) == "IN") {
        dir = Direction::in;
    } else {
        return std::unexpected(make_parse_error(line_number, "invalid direction (expected OUT/IN)"));
    }

    const auto ep = parse_endpoint_hex(tokens->fields.at(2));
    if (!ep.has_value()) {
        return std::unexpected(make_parse_error(line_number, "invalid endpoint hex"));
    }

    const auto status = parse_i32_decimal(tokens->fields.at(3));
    if (!status.has_value()) {
        return std::unexpected(make_parse_error(line_number, "invalid status field"));
    }

    const auto len_u64 = parse_u64_decimal(tokens->fields.at(4));
    if (!len_u64.has_value() || *len_u64 > proto::k_async_transfer_size) {
        return std::unexpected(make_parse_error(line_number, "invalid or oversized len field"));
    }
    const auto expected_len = static_cast<std::size_t>(*len_u64);

    const std::string_view hex_field = (tokens->count == 6U) ? tokens->fields.at(5) : std::string_view{};
    auto payload = parse_hex_payload(hex_field, expected_len);
    if (!payload.has_value()) {
        return std::unexpected(make_parse_error(line_number, "invalid or mismatched hex payload"));
    }

    return ReplayRecord{
        .t_us = *t_us,
        .direction = dir,
        .endpoint = *ep,
        .status = *status,
        .payload = std::move(*payload),
    };
}

} // namespace

std::expected<std::vector<ReplayRecord>, ReplayParseError>
parse_frames_text(std::string_view content) noexcept {
    std::vector<ReplayRecord> records;
    std::size_t pos = 0U;
    std::size_t line_number = 0U;

    while (pos < content.size()) {
        ++line_number;
        const std::size_t nl_pos = content.find('\n', pos);
        std::string_view line = (nl_pos == std::string_view::npos)
                                    ? content.substr(pos)
                                    : content.substr(pos, nl_pos - pos);
        pos = (nl_pos == std::string_view::npos) ? content.size() : (nl_pos + 1U);

        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1U);
        }
        if (line.empty()) {
            continue;
        }

        auto parsed = parse_frames_line(line, line_number);
        if (!parsed.has_value()) {
            return std::unexpected(parsed.error());
        }
        records.push_back(std::move(*parsed));
    }
    return records;
}

std::expected<std::vector<ReplayRecord>, ReplayParseError>
load_frames_file(const char* path) noexcept {
    if (path == nullptr || *path == '\0') {
        return std::unexpected(make_parse_error(0U, "empty .frames file path"));
    }
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    const UniqueFile file{std::fopen(path, "rb")};
    if (file == nullptr) {
        return std::unexpected(make_parse_error(0U, "failed to open .frames file"));
    }
    if (std::fseek(file.get(), 0L, SEEK_END) != 0) {
        return std::unexpected(make_parse_error(0U, "failed to seek .frames file"));
    }
    const long size_long = std::ftell(file.get());
    if (size_long < 0L || std::cmp_greater(size_long, k_max_frames_file_bytes)) {
        return std::unexpected(make_parse_error(0U, "invalid or oversized .frames file"));
    }
    if (std::fseek(file.get(), 0L, SEEK_SET) != 0) {
        return std::unexpected(make_parse_error(0U, "failed to rewind .frames file"));
    }

    const auto file_size = static_cast<std::size_t>(size_long);
    std::vector<char> raw_text(file_size);
    if (file_size > 0U && std::fread(raw_text.data(), 1U, file_size, file.get()) != file_size) {
        return std::unexpected(make_parse_error(0U, "I/O error reading .frames file"));
    }

    return parse_frames_text(std::string_view{raw_text.data(), raw_text.size()});
}

ReplayTransport::ReplayTransport(std::vector<ReplayRecord> records, VirtualClock& clock) noexcept
    : records_(std::move(records)), clock_(&clock) {
    recorded_outs_.reserve(k_max_recorded_outs);
    drain_scratch_.resize(proto::k_async_transfer_size);
}

ReplayTransport::ReplayTransport(ReplayGenerator& generator, VirtualClock& clock) noexcept
    : generator_(&generator), clock_(&clock) {
    recorded_outs_.reserve(k_max_recorded_outs);
    drain_scratch_.resize(proto::k_async_transfer_size);
}

void ReplayTransport::set_detail(std::string_view text) noexcept {
    const std::size_t copy_len = std::min(text.size(), k_max_detail_len);
    std::ranges::copy(text.substr(0U, copy_len), detail_.begin());
    detail_len_ = copy_len;
}

void ReplayTransport::record_out_write(std::span<const std::uint8_t> data) noexcept {
    ++out_write_count_;
    if (recorded_outs_.size() >= k_max_recorded_outs) {
        return;
    }
    RecordedOut rec{};
    const std::size_t copy_len = std::min(data.size(), rec.bytes.size());
    std::ranges::copy(data.first(copy_len), rec.bytes.begin());
    rec.size = copy_len;
    recorded_outs_.push_back(rec);
}

std::expected<void, HalError> ReplayTransport::open() noexcept {
    is_open_ = true;
    opened_once_ = true;
    return {};
}

std::expected<void, HalError> ReplayTransport::close() noexcept {
    is_open_ = false;
    if (mismatch_) {
        return std::unexpected(HalError::replay_mismatch);
    }
    if (generator_ != nullptr) {
        const auto res = generator_->on_close();
        if (!res.has_value() && res.error() == HalError::replay_mismatch) {
            mismatch_ = true;
            set_detail("replay mismatch on generator close");
        }
        return res;
    }
    if (cursor_ < records_.size()) {
        mismatch_ = true;
        set_detail("replay mismatch: unconsumed records remain at close");
        return std::unexpected(HalError::replay_mismatch);
    }
    return {};
}

std::expected<void, HalError> ReplayTransport::write(std::span<const std::uint8_t> data,
                                                     std::uint32_t /*timeout_ms*/) noexcept {
    record_out_write(data);
    if (!is_open_) {
        set_detail("transport is not open");
        return std::unexpected(HalError::not_open);
    }
    if (generator_ != nullptr) {
        const auto res = generator_->on_write(data);
        if (!res.has_value() && res.error() == HalError::replay_mismatch) {
            mismatch_ = true;
            set_detail("replay mismatch: generator rejected OUT bytes");
        }
        return res;
    }
    if (cursor_ >= records_.size()) {
        mismatch_ = true;
        set_detail("replay mismatch: unexpected OUT write after end of fixture");
        return std::unexpected(HalError::replay_mismatch);
    }

    const ReplayRecord& expected = records_.at(cursor_);
    if (expected.direction != Direction::out || expected.endpoint != proto::k_endpoint_out) {
        mismatch_ = true;
        set_detail("replay mismatch: expected IN record or wrong endpoint for OUT write");
        return std::unexpected(HalError::replay_mismatch);
    }
    if (expected.payload.size() != data.size() || !std::ranges::equal(expected.payload, data)) {
        mismatch_ = true;
        set_detail("replay mismatch: OUT wire bytes differ from fixture");
        return std::unexpected(HalError::replay_mismatch);
    }

    ++cursor_;
    if (expected.status != 0) {
        set_detail("replay OUT transfer returned nonzero USB status");
        return std::unexpected(HalError::io_error);
    }
    return {};
}

std::expected<std::size_t, HalError> ReplayTransport::read(std::span<std::uint8_t> buffer,
                                                           std::uint32_t timeout_ms) noexcept {
    if (!is_open_) {
        set_detail("transport is not open");
        return std::unexpected(HalError::not_open);
    }
    if (generator_ != nullptr) {
        const auto res = generator_->on_read(buffer, timeout_ms);
        if (!res.has_value() && res.error() == HalError::timeout) {
            clock_->advance_ms(timeout_ms);
        }
        return res;
    }
    if (cursor_ >= records_.size()) {
        clock_->advance_ms(timeout_ms);
        return std::unexpected(HalError::timeout);
    }

    const ReplayRecord& next = records_.at(cursor_);
    if (next.direction != Direction::in || next.endpoint != proto::k_endpoint_in) {
        clock_->advance_ms(timeout_ms);
        return std::unexpected(HalError::timeout);
    }

    ++cursor_;
    if (next.status != 0) {
        set_detail("replay IN transfer returned nonzero USB status");
        return std::unexpected(HalError::io_error);
    }
    if (next.payload.size() > buffer.size()) {
        set_detail("replay IN payload exceeds caller buffer");
        return std::unexpected(HalError::buffer_too_small);
    }
    std::ranges::copy(next.payload, buffer.begin());
    return next.payload.size();
}

void ReplayTransport::cancel_all() noexcept {}

std::expected<void, HalError> ReplayTransport::drain(std::uint32_t read_timeout_ms,
                                                     std::size_t max_reads) noexcept {
    for (std::size_t iter = 0U; iter < max_reads; ++iter) {
        const auto res = read(drain_scratch_, read_timeout_ms);
        if (!res.has_value()) {
            if (res.error() == HalError::timeout) {
                return {};
            }
            return std::unexpected(res.error());
        }
        if (*res == 0U) {
            return {};
        }
    }
    return {};
}

std::string_view ReplayTransport::device_usb_path() const noexcept {
    return "replay";
}

std::string_view ReplayTransport::last_error_detail() const noexcept {
    return std::string_view{detail_.data(), detail_len_};
}

std::optional<std::size_t> extract_fpga_out_payload(const RecordedOut& record,
                                                    std::uint8_t expected_opcode,
                                                    std::span<std::uint8_t> out_payload) noexcept {
    if (record.size != proto::k_fpga_block_size) {
        return std::nullopt;
    }
    std::array<std::uint8_t, proto::k_fpga_block_size> decoded{};
    if (!proto::convert_to_pc(record.span(), decoded).has_value()) {
        return std::nullopt;
    }
    if (decoded.at(proto::k_fpga_preamble_len) != proto::k_frame_header) {
        return std::nullopt;
    }
    const std::uint8_t opcode = decoded.at(proto::k_fpga_preamble_len + 1U);
    const std::uint8_t len_plus_one = decoded.at(proto::k_fpga_preamble_len + 2U);
    if (opcode != expected_opcode || len_plus_one == 0U) {
        return std::nullopt;
    }
    const std::size_t payload_len = static_cast<std::size_t>(len_plus_one) - 1U;
    if (payload_len > out_payload.size()) {
        return std::nullopt;
    }
    const std::size_t payload_offset = proto::k_fpga_preamble_len + 3U;
    std::ranges::copy(std::span<const std::uint8_t>{decoded}.subspan(payload_offset, payload_len),
                      out_payload.begin());
    return payload_len;
}

bool recorded_contains_fpga_opcode(std::span<const RecordedOut> outs,
                                   std::uint8_t opcode) noexcept {
    std::array<std::uint8_t, proto::k_fpga_max_payload_len> scratch{};
    for (const RecordedOut& rec : outs) {
        if (extract_fpga_out_payload(rec, opcode, scratch).has_value()) {
            return true;
        }
    }
    return false;
}

bool recorded_contains_mcu_cmd(std::span<const RecordedOut> outs, std::uint8_t opcode,
                               std::optional<std::uint8_t> arg0) noexcept {
    for (const RecordedOut& rec : outs) {
        if (rec.size != proto::k_mcu_frame_size) {
            continue;
        }
        if (rec.bytes.at(0) != proto::k_frame_header || rec.bytes.at(1) != opcode) {
            continue;
        }
        if (arg0.has_value() && rec.bytes.at(2) != *arg0) {
            continue;
        }
        return true;
    }
    return false;
}

} // namespace atk::hal
