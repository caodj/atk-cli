#pragma once

// ============================================================================
// 协议层错误码（SPEC REQ-ARCH-02：禁用异常，使用 std::expected）
// ============================================================================

#include <cstdint>
#include <string_view>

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

[[nodiscard]] constexpr std::string_view to_string(ProtoError err) noexcept {
    switch (err) {
    case ProtoError::invalid_argument:
        return "invalid_argument";
    case ProtoError::payload_too_large:
        return "payload_too_large";
    case ProtoError::buffer_too_small:
        return "buffer_too_small";
    case ProtoError::invalid_alignment:
        return "invalid_alignment";
    case ProtoError::corrupt_stream:
        return "corrupt_stream";
    case ProtoError::malformed_rle:
        return "malformed_rle";
    case ProtoError::duplicate_order3:
        return "duplicate_order3";
    case ProtoError::invalid_frame:
        return "invalid_frame";
    case ProtoError::threshold_out_of_range:
        return "threshold_out_of_range";
    case ProtoError::unsupported_rate:
        return "unsupported_rate";
    case ProtoError::unsupported_trigger:
        return "unsupported_trigger";
    case ProtoError::invalid_pwm:
        return "invalid_pwm";
    case ProtoError::invalid_skip_bits:
        return "invalid_skip_bits";
    case ProtoError::invalid_channel:
        return "invalid_channel";
    }
    return "unknown_proto_error";
}

} // namespace atk::proto
