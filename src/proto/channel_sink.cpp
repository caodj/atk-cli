#include "proto/channel_sink.hpp"

#include "proto/constants.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <span>

namespace atk::proto {
namespace {

[[nodiscard]] std::uint8_t byte_at(std::span<const std::uint8_t> buf, std::size_t idx) noexcept {
    return buf.subspan(idx, 1U).front();
}

} // namespace

std::expected<void, ProtoError>
ChannelDataSink::configure_channel(std::uint8_t channel,
                                   std::span<std::uint8_t> storage) noexcept {
    if (channel >= k_channel_count) {
        return std::unexpected(ProtoError::invalid_channel);
    }
    ChannelState& state = channels_.at(channel);
    state.storage = storage;
    state.written = 0U;
    state.remaining_skip_bytes = 0ULL;
    state.expanded_before_order3 = 0ULL;
    state.bit_offset = 0U;
    state.enabled = true;
    return {};
}

void ChannelDataSink::reset() noexcept {
    for (ChannelState& state : channels_) {
        state = ChannelState{};
    }
    order3_applied_ = false;
}

std::expected<void, ProtoError> ChannelDataSink::apply_order3_skip_bits(
    const std::array<std::uint64_t, k_channel_count>& skip_bits) noexcept {
    if (order3_applied_) {
        return std::unexpected(ProtoError::duplicate_order3);
    }
    order3_applied_ = true;
    for (std::size_t ch_idx = 0U; ch_idx < k_channel_count; ++ch_idx) {
        channels_.at(ch_idx).remaining_skip_bytes = skip_bits.at(ch_idx) / 8ULL;
        channels_.at(ch_idx).bit_offset = static_cast<std::uint8_t>(skip_bits.at(ch_idx) & 7ULL);
    }
    return {};
}

std::expected<void, ProtoError>
ChannelDataSink::feed_order1(std::span<const std::uint8_t> payload, bool is_rle) noexcept {
    if (payload.size() < k_order1_header_len) {
        return std::unexpected(ProtoError::invalid_frame);
    }
    return feed_channel_data(payload.front(), payload.subspan(k_order1_header_len), is_rle);
}

std::expected<void, ProtoError>
ChannelDataSink::feed_channel_data(std::uint8_t channel, std::span<const std::uint8_t> data,
                                   bool is_rle) noexcept {
    if (channel >= k_channel_count) {
        return std::unexpected(ProtoError::invalid_channel);
    }
    ChannelState& state = channels_.at(channel);
    if (!state.enabled) {
        return {};
    }
    if (is_rle) {
        return feed_rle_bytes(state, data);
    }
    append_raw_bytes(state, data);
    return {};
}

void ChannelDataSink::append_raw_bytes(ChannelState& state,
                                       std::span<const std::uint8_t> data) noexcept {
    std::size_t offset = 0U;
    if (state.remaining_skip_bytes > 0ULL) {
        const std::uint64_t drop =
            std::min<std::uint64_t>(state.remaining_skip_bytes, data.size());
        state.remaining_skip_bytes -= drop;
        offset = static_cast<std::size_t>(drop);
    }

    const std::size_t remaining_in = data.size() - offset;
    const std::size_t capacity_left = state.storage.size() - state.written;
    const std::size_t to_copy = std::min(remaining_in, capacity_left);
    if (to_copy > 0U) {
        const auto src_slice = data.subspan(offset, to_copy);
        std::ranges::copy(src_slice, state.storage.subspan(state.written).begin());
        state.written += to_copy;
    }
}

void ChannelDataSink::append_repeated_byte(ChannelState& state, std::uint8_t value,
                                           std::size_t repeat_count) noexcept {
    std::size_t remaining = repeat_count;
    if (state.remaining_skip_bytes > 0ULL) {
        const std::uint64_t drop =
            std::min<std::uint64_t>(state.remaining_skip_bytes, remaining);
        state.remaining_skip_bytes -= drop;
        remaining -= static_cast<std::size_t>(drop);
    }

    const std::size_t capacity_left = state.storage.size() - state.written;
    const std::size_t to_write = std::min(remaining, capacity_left);
    if (to_write > 0U) {
        std::ranges::fill(state.storage.subspan(state.written, to_write), value);
        state.written += to_write;
    }
}

std::expected<void, ProtoError>
ChannelDataSink::feed_rle_bytes(ChannelState& state,
                                std::span<const std::uint8_t> data) const noexcept {
    if ((data.size() % 2U) != 0U) {
        return std::unexpected(ProtoError::malformed_rle);
    }

    for (std::size_t pair_idx = 0U; pair_idx < data.size(); pair_idx += 2U) {
        const std::size_t repeat_count = byte_at(data, pair_idx);
        const std::uint8_t value = byte_at(data, pair_idx + 1U);
        if (repeat_count == 0U) {
            continue;
        }
        if (!order3_applied_) {
            state.expanded_before_order3 += repeat_count;
            if (state.expanded_before_order3 > k_rle_max_bytes_before_order3) {
                return std::unexpected(ProtoError::malformed_rle);
            }
        }
        append_repeated_byte(state, value, repeat_count);
    }
    return {};
}

bool ChannelDataSink::channel_enabled(std::uint8_t channel) const noexcept {
    if (channel >= k_channel_count) {
        return false;
    }
    return channels_.at(channel).enabled;
}

std::size_t ChannelDataSink::written_bytes(std::uint8_t channel) const noexcept {
    if (channel >= k_channel_count) {
        return 0U;
    }
    return channels_.at(channel).written;
}

std::uint8_t ChannelDataSink::bit_offset(std::uint8_t channel) const noexcept {
    if (channel >= k_channel_count) {
        return 0U;
    }
    return channels_.at(channel).bit_offset;
}

std::uint64_t ChannelDataSink::available_samples(std::uint8_t channel) const noexcept {
    if (channel >= k_channel_count || !channels_.at(channel).enabled) {
        return 0ULL;
    }
    const std::uint64_t total_bits =
        static_cast<std::uint64_t>(channels_.at(channel).written) * 8ULL;
    const std::uint64_t offset = channels_.at(channel).bit_offset;
    if (total_bits <= offset) {
        return 0ULL;
    }
    return total_bits - offset;
}

std::uint64_t ChannelDataSink::captured_samples(std::uint64_t depth) const noexcept {
    bool has_enabled = false;
    std::uint64_t min_samples = std::numeric_limits<std::uint64_t>::max();
    for (std::uint8_t ch_idx = 0U; ch_idx < k_channel_count; ++ch_idx) {
        if (!channels_.at(ch_idx).enabled) {
            continue;
        }
        has_enabled = true;
        min_samples = std::min(min_samples, available_samples(ch_idx));
    }
    if (!has_enabled) {
        return 0ULL;
    }
    return std::min(depth, min_samples);
}

bool ChannelDataSink::all_enabled_have_samples(std::uint64_t target_samples) const noexcept {
    bool has_enabled = false;
    for (std::uint8_t ch_idx = 0U; ch_idx < k_channel_count; ++ch_idx) {
        if (!channels_.at(ch_idx).enabled) {
            continue;
        }
        has_enabled = true;
        if (available_samples(ch_idx) < target_samples) {
            return false;
        }
    }
    return has_enabled;
}

ChannelBitStream ChannelDataSink::channel_stream(std::uint8_t channel) const noexcept {
    if (channel >= k_channel_count || !channels_.at(channel).enabled) {
        return ChannelBitStream{};
    }
    const ChannelState& state = channels_.at(channel);
    return ChannelBitStream{
        .bytes = state.storage.first(state.written),
        .bit_offset = state.bit_offset,
        .enabled = true,
    };
}

std::array<ChannelBitStream, k_channel_count>
ChannelDataSink::all_channel_streams() const noexcept {
    std::array<ChannelBitStream, k_channel_count> streams{};
    for (std::uint8_t ch_idx = 0U; ch_idx < k_channel_count; ++ch_idx) {
        streams.at(ch_idx) = channel_stream(ch_idx);
    }
    return streams;
}

} // namespace atk::proto
