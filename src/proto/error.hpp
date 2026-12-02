#pragma once

// ============================================================================
// 协议层错误码（SPEC REQ-ARCH-02：禁用异常，使用 std::expected）
// ============================================================================

#include <cstdint>

namespace atk::proto {

enum class ProtoError : std::uint8_t {
    invalid_argument,
    payload_too_large,
    buffer_too_small,
    invalid_alignment,
    corrupt_stream,
    malformed_rle,
    duplicate_order3,
    invalid_frame,
    threshold_out_of_range,
    unsupported_rate,
    unsupported_trigger,
    invalid_pwm,
    invalid_skip_bits,
    invalid_channel,
};

} // namespace atk::proto
