#include "cfw/core/Checksum.h"

#include <algorithm>
#include <array>

// x86-64 with GCC or Clang: AVX2 for Adler-32 when the CPU has it, chosen at
// run time (CFW's own code through the compiler's intrinsics).
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define CFW_CHECKSUM_AVX2 1
#endif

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

#ifdef CFW_CHECKSUM_AVX2
bool hasAvx2() noexcept {
    static const bool yes = [] {
        __builtin_cpu_init();
        return __builtin_cpu_supports("avx2") != 0;
    }();
    return yes;
}

// Steps of 32 bytes over p (`steps` of them, at most 173 so nothing below
// overflows 32 bits a lane). For step k with byte sum S_k and weighted sum
// W_k (byte i weighted 32 - i), a grows by the sum of S_k and b by
// 32 * steps * a, plus 32 times the sum of the S_j before each step, plus
// the sum of W_k. Returns the three sums; the caller does the arithmetic.
struct AdlerSums {
    std::uint64_t bytes;   // sum of S_k
    std::uint64_t prefix;  // sum over k of the S_j for j < k
    std::uint64_t weighted; // sum of W_k
};

// The eight 32-bit lanes of v, summed.
__attribute__((target("avx2"))) std::uint64_t laneSum(__m256i v) {
    alignas(32) std::uint32_t lanes[8];
    _mm256_store_si256(reinterpret_cast<__m256i *>(lanes), v);
    std::uint64_t total = 0;
    for (const std::uint32_t lane : lanes) {
        total += lane;
    }
    return total;
}

__attribute__((target("avx2"))) AdlerSums adlerStepsAvx2(const std::uint8_t *p, std::size_t steps) {
    const __m256i weights = _mm256_setr_epi8(32, 31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18, 17, 16, 15, 14,
                                             13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1);
    const __m256i ones = _mm256_set1_epi16(1);
    const __m256i zero = _mm256_setzero_si256();
    __m256i bytes = zero;    // S so far, in four 64-bit lanes (as 32-bit: the high halves stay 0)
    __m256i prefix = zero;   // sum of the S before each step
    __m256i weighted = zero; // sum of W, in eight 32-bit lanes
    for (std::size_t k = 0; k < steps; ++k) {
        const __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + k * 32));
        prefix = _mm256_add_epi32(prefix, bytes);
        bytes = _mm256_add_epi32(bytes, _mm256_sad_epu8(x, zero));
        weighted = _mm256_add_epi32(weighted, _mm256_madd_epi16(_mm256_maddubs_epi16(x, weights), ones));
    }
    return {laneSum(bytes), laneSum(prefix), laneSum(weighted)};
}
#endif

std::uint32_t adler32(Span<const std::byte> data, std::uint32_t previous) noexcept {
    constexpr std::uint32_t kMod = 65521;
    // 5552 is the largest block for which the sums cannot overflow 32 bits.
    constexpr std::size_t kBlock = 5552;
    std::uint32_t a = previous & 0xFFFFu;
    std::uint32_t b = previous >> 16;
    const auto *p = reinterpret_cast<const std::uint8_t *>(data.data());
    std::size_t n = data.size();
#ifdef CFW_CHECKSUM_AVX2
    if (hasAvx2()) {
        // Blocks of 173 steps of 32 bytes (5,536 bytes, within kBlock).
        while (n >= 32) {
            const std::size_t steps = std::min<std::size_t>(n / 32, 173);
            const AdlerSums sums = adlerStepsAvx2(p, steps);
            const std::uint64_t b64 = b + 32u * steps * std::uint64_t{a} + 32u * sums.prefix + sums.weighted;
            a = static_cast<std::uint32_t>((a + sums.bytes) % kMod);
            b = static_cast<std::uint32_t>(b64 % kMod);
            p += steps * 32;
            n -= steps * 32;
        }
    }
#endif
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
