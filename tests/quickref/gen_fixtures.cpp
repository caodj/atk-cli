// ============================================================================
// 速查文档离线示例的合成输入生成器（tests/quickref）
//
// 在指定输出目录生成 4 组确定性 .bin + .meta.json 文件，供
// tests/quickref/run_quickref_examples.sh offline 模式执行 docs/AGENT_CHEATSHEET.md
// 中的全部离线分析、导出与 sigrok-cli 解码示例：
//   - cap.bin  : 20 MHz, CH0=100 kHz/50%（t=0 上升沿，period_ns=[10000,10000]）,
//                CH1=100 kHz 延迟 350 ns 且带 ±50 ns 周期抖动（period_ns=[9950,10050]）
//   - uart.bin : 20 MHz, D2=UART 8N1 115200 bps，字节 41 54 4B ("ATK")
//   - i2c.bin  : 4 MHz, D0=SCL(100 kHz), D1=SDA，写地址 0x50，数据 12 34
//   - spi.bin  : 20 MHz, D0=CLK(1 MHz, mode 0), D1=MOSI(9F A5), D2=MISO(1C 5A), D3=CS(低有效)
// ============================================================================

#include "waveform_gen.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <system_error>
#include <vector>

namespace {

using atk::test::sigrok::append_i2c_byte;
using atk::test::sigrok::append_uart_words;
using atk::test::sigrok::expand_i2c_timeline;
using atk::test::sigrok::expand_spi_timeline;
using atk::test::sigrok::I2cTimeline;
using atk::test::sigrok::SpiTimeline;
using atk::test::sigrok::write_capture;

void generate_timing_capture(const std::filesystem::path& out_dir) {
    constexpr std::uint64_t k_rate_hz = 20000000ULL;
    constexpr std::size_t k_total_samples = 20000U;
    constexpr std::uint64_t k_trigger_idx = 2000ULL;
    constexpr std::size_t k_period_samples = 200U;
    constexpr std::size_t k_ch0_high_samples = 100U;
    constexpr std::size_t k_ch1_delay_samples = 7U; // 7 * 50 ns = 350 ns
    constexpr std::size_t k_ch1_high_samples = 60U; // 60 * 50 ns = 3000 ns

    std::vector<std::uint16_t> words(k_total_samples, 0U);
    for (std::size_t index = 0U; index < k_total_samples; ++index) {
        if ((index % k_period_samples) < k_ch0_high_samples) {
            words.at(index) = static_cast<std::uint16_t>(words.at(index) | 1U);
        }
    }

    const std::size_t cycle_count = k_total_samples / k_period_samples;
    for (std::size_t cycle = 0U; cycle < cycle_count; ++cycle) {
        const std::size_t jitter_offset = (cycle % 2U == 1U) ? 1U : 0U;
        const std::size_t rise = (cycle * k_period_samples) + k_ch1_delay_samples + jitter_offset;
        for (std::size_t step = 0U; step < k_ch1_high_samples; ++step) {
            const std::size_t pos = rise + step;
            if (pos < k_total_samples) {
                words.at(pos) = static_cast<std::uint16_t>(words.at(pos) | (1U << 1U));
            }
        }
    }

    write_capture(out_dir / "cap.bin", words, k_rate_hz, k_trigger_idx, {0U, 1U});
}

void generate_uart_capture(const std::filesystem::path& out_dir) {
    constexpr std::uint64_t k_rate_hz = 20000000ULL;
    constexpr std::uint64_t k_baud = 115200ULL;
    constexpr std::uint8_t k_rx_channel = 2U;
    constexpr std::array<std::uint8_t, 3U> k_payload = {0x41U, 0x54U, 0x4BU};
    const auto samples_per_bit = static_cast<std::size_t>((k_rate_hz + (k_baud / 2ULL)) / k_baud);

    std::vector<std::uint16_t> words;
    append_uart_words(words, k_rx_channel, k_payload, samples_per_bit);
    write_capture(out_dir / "uart.bin", words, k_rate_hz, 0ULL, {k_rx_channel});
}

void generate_i2c_capture(const std::filesystem::path& out_dir) {
    constexpr std::uint64_t k_rate_hz = 4000000ULL;
    constexpr std::uint64_t k_half_samples = 20ULL; // 100 kHz SCL
    constexpr std::uint8_t k_scl_channel = 0U;
    constexpr std::uint8_t k_sda_channel = 1U;
    constexpr unsigned k_address = 0x50U;
    constexpr std::array<std::uint8_t, 2U> k_payload = {0x12U, 0x34U};

    I2cTimeline timeline;
    timeline.push_back({1U, 1U});
    timeline.push_back({1U, 1U});
    timeline.push_back({1U, 1U});
    timeline.push_back({1U, 0U}); // START
    append_i2c_byte(timeline, k_address << 1U);
    for (const std::uint8_t byte : k_payload) {
        append_i2c_byte(timeline, byte);
    }
    timeline.push_back({0U, 0U}); // STOP
    timeline.push_back({1U, 0U});
    timeline.push_back({1U, 1U});
    timeline.push_back({1U, 1U});

    const std::vector<std::uint16_t> words =
        expand_i2c_timeline(timeline, k_scl_channel, k_sda_channel, k_half_samples);
    write_capture(out_dir / "i2c.bin", words, k_rate_hz, 0ULL, {k_scl_channel, k_sda_channel});
}

void generate_spi_capture(const std::filesystem::path& out_dir) {
    constexpr std::uint64_t k_rate_hz = 20000000ULL;
    constexpr std::uint64_t k_half_samples = 10ULL; // 1 MHz SCK, mode 0 (CPOL=0, CPHA=0)
    constexpr std::array<std::uint8_t, 2U> k_mosi = {0x9FU, 0xA5U};
    constexpr std::array<std::uint8_t, 2U> k_miso = {0x1CU, 0x5AU};

    SpiTimeline timeline;
    timeline.push_back({0U, 0U, 0U, 1U}); // 空闲
    timeline.push_back({0U, 0U, 0U, 1U});
    timeline.push_back({0U, 0U, 0U, 0U}); // CS 低有效
    const std::size_t total_bits = k_mosi.size() * 8U;
    for (std::size_t bit_index = 0U; bit_index < total_bits; ++bit_index) {
        const std::size_t byte_pos = bit_index / 8U;
        const auto shift = static_cast<unsigned>(7U - (bit_index % 8U));
        const unsigned mosi_bit = (static_cast<unsigned>(k_mosi.at(byte_pos)) >> shift) & 1U;
        const unsigned miso_bit = (static_cast<unsigned>(k_miso.at(byte_pos)) >> shift) & 1U;
        timeline.push_back({0U, mosi_bit, miso_bit, 0U});
        timeline.push_back({1U, mosi_bit, miso_bit, 0U});
    }
    timeline.push_back({0U, 0U, 0U, 0U});
    timeline.push_back({0U, 0U, 0U, 1U});
    timeline.push_back({0U, 0U, 0U, 1U});

    const std::array<std::uint16_t, 4U> bit_words = {
        static_cast<std::uint16_t>(1U << 0U),
        static_cast<std::uint16_t>(1U << 1U),
        static_cast<std::uint16_t>(1U << 2U),
        static_cast<std::uint16_t>(1U << 3U),
    };
    std::vector<std::uint16_t> words;
    expand_spi_timeline(timeline, bit_words, words, k_half_samples);
    write_capture(out_dir / "spi.bin", words, k_rate_hz, 0ULL, {0U, 1U, 2U, 3U});
}

} // namespace

int main(int argc, char* argv[]) {
    if (argc != 2) {
        static_cast<void>(std::fputs("usage: quickref_gen_fixtures <out-dir>\n", stderr));
        return 2;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    const std::filesystem::path out_dir{argv[1]};
    std::error_code dir_error{};
    std::filesystem::create_directories(out_dir, dir_error);
    atk::test::check(!dir_error, "create_directories succeeds");
    generate_timing_capture(out_dir);
    generate_uart_capture(out_dir);
    generate_i2c_capture(out_dir);
    generate_spi_capture(out_dir);
    return 0;
}
