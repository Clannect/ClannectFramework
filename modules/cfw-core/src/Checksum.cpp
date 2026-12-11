#include "cfw/core/Checksum.h"

#include <array>

namespace cfw {

namespace {

// Slicing-by-4 tables for the reflected polynomial 0xEDB88320.
constexpr std::array<std::array<std::uint32_t, 256>, 4> makeCrcTables() {
    std::array<std::array<std::uint32_t, 256>, 4> t{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t c = i;
        for (int k = 0; k < 8; ++k) {
            c = (c & 1u) != 0 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        }
        t[0][i] = c;
    }
    for (std::uint32_t i = 0; i < 256; ++i) {
        for (std::size_t s = 1; s < 4; ++s) {
            t[s][i] = (t[s - 1][i] >> 8) ^ t[0][t[s - 1][i] & 0xFFu];
        }
    }
    return t;
}

constexpr auto kCrcTables = makeCrcTables();

} // namespace

std::uint32_t crc32(Span<const std::byte> data, std::uint32_t previous) noexcept {
    std::uint32_t c = ~previous;
    const auto *p = reinterpret_cast<const std::uint8_t *>(data.data());
    std::size_t n = data.size();
    while (n >= 4) {
        c ^= static_cast<std::uint32_t>(p[0]) | static_cast<std::uint32_t>(p[1]) << 8 |
             static_cast<std::uint32_t>(p[2]) << 16 | static_cast<std::uint32_t>(p[3]) << 24;
        c = kCrcTables[3][c & 0xFFu] ^ kCrcTables[2][(c >> 8) & 0xFFu] ^ kCrcTables[1][(c >> 16) & 0xFFu] ^
            kCrcTables[0][c >> 24];
        p += 4;
        n -= 4;
    }
    while (n-- > 0) {
        c = kCrcTables[0][(c ^ *p++) & 0xFFu] ^ (c >> 8);
    }
    return ~c;
}

std::uint32_t adler32(Span<const std::byte> data, std::uint32_t previous) noexcept {
    constexpr std::uint32_t kMod = 65521;
    // 5552 is the largest block for which the sums cannot overflow 32 bits.
    constexpr std::size_t kBlock = 5552;
    std::uint32_t a = previous & 0xFFFFu;
    std::uint32_t b = previous >> 16;
    const auto *p = reinterpret_cast<const std::uint8_t *>(data.data());
    std::size_t n = data.size();
    while (n > 0) {
        const std::size_t block = n < kBlock ? n : kBlock;
        const std::size_t steps = block / 16;
        // Sixteen columns: column k's sum of the bytes at k mod 16, and the
        // sum of those sums after each step (lane by lane: the loops
        // vectorise). A byte at step s of m, column k, adds 16 (m - s) - k
        // to b, which is 16 run[k] - k col[k] summed.
        std::array<std::uint32_t, 16> col{};
        std::array<std::uint32_t, 16> run{};
        for (std::size_t s = 0; s < steps; ++s) {
            const std::uint8_t *q = p + s * 16;
            for (std::size_t k = 0; k < 16; ++k) {
                col[k] += q[k];
                run[k] += col[k];
            }
        }
        // At most 347 steps: col below 2^17 and run below 2^25; the totals
        // in 64 bits.
        std::uint64_t sum = 0;
        std::uint64_t weighted = 0;
        for (std::size_t k = 0; k < 16; ++k) {
            sum += col[k];
            weighted += 16u * std::uint64_t{run[k]} - k * std::uint64_t{col[k]};
        }
        const std::size_t whole = steps * 16;
        std::uint64_t b64 = b + std::uint64_t{whole} * a + weighted;
        std::uint64_t a64 = a + sum;
        for (std::size_t i = whole; i < block; ++i) {
            a64 += p[i];
            b64 += a64;
        }
        a = static_cast<std::uint32_t>(a64 % kMod);
        b = static_cast<std::uint32_t>(b64 % kMod);
        p += block;
        n -= block;
    }
    return b << 16 | a;
}

} // namespace cfw
