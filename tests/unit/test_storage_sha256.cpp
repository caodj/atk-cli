// ============================================================================
// storage/sha256 单测：FIPS 180-4 标准向量与多粒度流式分块一致性
// ============================================================================

#include "check.hpp"
#include "storage/sha256.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string_view>
#include <vector>

namespace {

[[nodiscard]] std::string_view hash_ascii(std::string_view text) noexcept {
    // 返回静态缓冲仅用于顺序断言，简化向量对比
    static std::array<char, atk::storage::Sha256::k_hex_len> out{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    const auto* ptr = reinterpret_cast<const std::uint8_t*>(text.data());
    out = atk::storage::sha256_hex_lower(std::span<const std::uint8_t>{ptr, text.size()});
    return std::string_view{out.data(), out.size()};
}

void test_nist_vectors() {
    atk::test::check(hash_ascii("") ==
                         "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
                     "SHA-256 empty string vector");

    atk::test::check(hash_ascii("abc") ==
                         "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
                     "SHA-256 'abc' vector");

    atk::test::check(
        hash_ascii("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
            "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
        "SHA-256 448-bit padding boundary vector");

    // 1,000,000 个 'a'（FIPS 180-4 长消息向量）
    atk::storage::Sha256 hasher;
    std::array<std::uint8_t, 1000U> block{};
    block.fill(static_cast<std::uint8_t>('a'));
    for (std::size_t idx = 0U; idx < 1000U; ++idx) {
        hasher.update(block);
    }
    const auto digest = hasher.finalize();
    const auto hex = atk::storage::digest_to_hex_lower(digest);
    atk::test::check(std::string_view{hex.data(), hex.size()} ==
                         "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0",
                     "SHA-256 1M 'a' vector");
}

void test_streaming_chunk_invariance() {
    std::vector<std::uint8_t> data(4096U);
    for (std::size_t idx = 0U; idx < data.size(); ++idx) {
        data.at(idx) = static_cast<std::uint8_t>(((idx * 31U) + 17U) & 0xFFU);
    }
    const auto expected = atk::storage::sha256_hex_lower(data);

    const std::array<std::size_t, 6U> chunk_sizes = {1U, 7U, 63U, 64U, 65U, 1000U};
    for (const std::size_t step : chunk_sizes) {
        atk::storage::Sha256 hasher;
        for (std::size_t pos = 0U; pos < data.size(); pos += step) {
            const std::size_t len = std::min(step, data.size() - pos);
            hasher.update(std::span<const std::uint8_t>{data}.subspan(pos, len));
        }
        const auto digest = hasher.finalize();
        const auto got = atk::storage::digest_to_hex_lower(digest);
        atk::test::check(got == expected, "chunked SHA-256 must match one-shot");
    }
}

} // namespace

int main() {
    test_nist_vectors();
    test_streaming_chunk_invariance();
    static_cast<void>(std::puts("test_storage_sha256: ok"));
    return 0;
}
