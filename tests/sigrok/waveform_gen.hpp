#pragma once

// ============================================================================
// 共享合成波形生成器（供 tests/sigrok 与 tests/quickref 离线测试共用）
// ============================================================================

#include "check.hpp"
#include "proto/constants.hpp"
#include "proto/transpose.hpp"
#include "storage/capture_writer.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

namespace atk::test::sigrok {

// 合成捕获落盘（真实 storage writer：转置 + SHA-256 + 原子 .bin/.meta.json）。
inline void write_capture(const std::filesystem::path& bin_path,
                          const std::vector<std::uint16_t>& words, std::uint64_t sample_rate_hz,
                          std::uint64_t trigger_idx, const std::vector<std::uint8_t>& enabled) {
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

// UART 8N1（空闲高）：start(0) + 8 数据位（LSB 在先）+ stop(1)，两端各留 1 bit 空闲。
inline void append_uart_words(std::vector<std::uint16_t>& words, std::uint8_t channel,
                              std::span<const std::uint8_t> payload, std::size_t samples_per_bit) {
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

using I2cTimeline = std::vector<std::array<unsigned, 2U>>;

inline void append_i2c_byte(I2cTimeline& timeline, unsigned value) {
    for (unsigned bit_select = 0U; bit_select < 8U; ++bit_select) {
        const unsigned bit_value = (value >> (7U - bit_select)) & 1U;
        timeline.push_back({0U, bit_value}); // SCL 低，放数据
        timeline.push_back({1U, bit_value}); // SCL 高，被采样
    }
    timeline.push_back({0U, 0U}); // ACK（主机驱动，恒 0）
    timeline.push_back({1U, 0U});
}

inline std::vector<std::uint16_t> expand_i2c_timeline(const I2cTimeline& timeline,
                                                      std::uint8_t scl_channel,
                                                      std::uint8_t sda_channel,
                                                      std::uint64_t half) {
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

using SpiTimeline = std::vector<std::array<unsigned, 4U>>; // {clk, mosi, miso, cs}

// 每项重复 half 个采样展开为采样字（lane 顺序与 bit_words 对应）。
inline void expand_spi_timeline(const SpiTimeline& timeline,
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

} // namespace atk::test::sigrok
