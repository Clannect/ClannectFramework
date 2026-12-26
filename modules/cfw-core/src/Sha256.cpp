#include "cfw/core/Sha256.h"

#include <algorithm>
#include <cstring>

#include "cfw/core/Contract.h"

// x86-64 with GCC or Clang: the CPU's SHA instructions when it has them
// (checked once at run time), the portable rounds otherwise.
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#define CFW_SHA256_NI 1
#include <cpuid.h>
#include <immintrin.h>
#endif

namespace cfw {

namespace {

constexpr std::uint32_t kRoundConstants[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

constexpr std::uint32_t rotr(std::uint32_t x, int n) noexcept { return (x >> n) | (x << (32 - n)); }

#if CFW_SHA256_NI
bool hasShaInstructions() noexcept {
    static const bool has = [] {
        // SHA is bit 29 of EBX in CPUID leaf 7. Read here because Clang 18's
        // __builtin_cpu_supports does not know the name "sha".
        unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
        if (__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx) == 0 || (ebx & (1u << 29)) == 0) {
            return false;
        }
        __builtin_cpu_init();
        return __builtin_cpu_supports("sse4.1") != 0;
    }();
    return has;
}

// The 64 rounds of each block by SHA256RNDS2 (two rounds an instruction)
// and the message schedule by SHA256MSG1/MSG2. The state is kept as the
// instructions want it: ABEF and CDGH.
__attribute__((target("sha,sse4.1"))) void compressNi(std::uint32_t *state, const std::uint8_t *data, std::size_t count) noexcept {
    const __m128i byteSwap = _mm_set_epi64x(0x0c0d0e0f08090a0bLL, 0x0405060700010203LL);
    __m128i tmp = _mm_shuffle_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i *>(state)), 0xB1);      // CDAB
    __m128i cdgh = _mm_shuffle_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i *>(state + 4)), 0x1B); // HGFE
    __m128i abef = _mm_alignr_epi8(tmp, cdgh, 8);
    cdgh = _mm_blend_epi16(cdgh, tmp, 0xF0);
    for (; count > 0; --count, data += 64) {
        const __m128i abefStart = abef;
        const __m128i cdghStart = cdgh;
        __m128i w[16];
        for (int g = 0; g < 4; ++g) {
            w[g] = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i *>(data + 16 * g)), byteSwap);
        }
        for (int g = 4; g < 16; ++g) {
            const __m128i partial = _mm_add_epi32(_mm_sha256msg1_epu32(w[g - 4], w[g - 3]), _mm_alignr_epi8(w[g - 1], w[g - 2], 4));
            w[g] = _mm_sha256msg2_epu32(partial, w[g - 1]);
        }
        for (int g = 0; g < 16; ++g) {
            __m128i k = _mm_add_epi32(w[g], _mm_loadu_si128(reinterpret_cast<const __m128i *>(kRoundConstants + 4 * g)));
            cdgh = _mm_sha256rnds2_epu32(cdgh, abef, k);
            k = _mm_shuffle_epi32(k, 0x0E);
            abef = _mm_sha256rnds2_epu32(abef, cdgh, k);
        }
        abef = _mm_add_epi32(abef, abefStart);
        cdgh = _mm_add_epi32(cdgh, cdghStart);
    }
    tmp = _mm_shuffle_epi32(abef, 0x1B);  // FEBA
    cdgh = _mm_shuffle_epi32(cdgh, 0xB1); // DCHG
    _mm_storeu_si128(reinterpret_cast<__m128i *>(state), _mm_blend_epi16(tmp, cdgh, 0xF0));    // DCBA
    _mm_storeu_si128(reinterpret_cast<__m128i *>(state + 4), _mm_alignr_epi8(cdgh, tmp, 8)); // HGFE
}
#endif

} // namespace

Sha256::Sha256() noexcept
    : m_state{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19} {}

void Sha256::compress(const std::uint8_t *block) noexcept {
    std::uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = static_cast<std::uint32_t>(block[i * 4]) << 24 | static_cast<std::uint32_t>(block[i * 4 + 1]) << 16 |
               static_cast<std::uint32_t>(block[i * 4 + 2]) << 8 | static_cast<std::uint32_t>(block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
        const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    std::uint32_t a = m_state[0], b = m_state[1], c = m_state[2], d = m_state[3];
    std::uint32_t e = m_state[4], f = m_state[5], g = m_state[6], h = m_state[7];
    for (int i = 0; i < 64; ++i) {
        const std::uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        const std::uint32_t ch = (e & f) ^ (~e & g);
        const std::uint32_t t1 = h + s1 + ch + kRoundConstants[i] + w[i];
        const std::uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const std::uint32_t t2 = s0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    m_state[0] += a; m_state[1] += b; m_state[2] += c; m_state[3] += d;
    m_state[4] += e; m_state[5] += f; m_state[6] += g; m_state[7] += h;
}

void Sha256::compressBlocks(const std::uint8_t *blocks, std::size_t count) noexcept {
#if CFW_SHA256_NI
    if (hasShaInstructions()) {
        compressNi(m_state.data(), blocks, count);
        return;
    }
#endif
    for (; count > 0; --count, blocks += 64) {
        compress(blocks);
    }
}

void Sha256::update(Span<const std::byte> data) noexcept {
    debugCheck(!m_finished, "Sha256::update after finish");
    const auto *bytes = reinterpret_cast<const std::uint8_t *>(data.data());
    std::size_t remaining = data.size();
    m_totalBytes += remaining;

    if (m_buffered > 0) {
        const std::size_t take = std::min(remaining, m_buffer.size() - m_buffered);
        std::memcpy(m_buffer.data() + m_buffered, bytes, take);
        m_buffered += take;
        bytes += take;
        remaining -= take;
        if (m_buffered < m_buffer.size()) {
            return;
        }
        compressBlocks(m_buffer.data(), 1);
        m_buffered = 0;
    }
    if (remaining >= 64) {
        const std::size_t blocks = remaining / 64;
        compressBlocks(bytes, blocks);
        bytes += blocks * 64;
        remaining -= blocks * 64;
    }
    if (remaining > 0) {
        std::memcpy(m_buffer.data(), bytes, remaining);
        m_buffered = remaining;
    }
}

void Sha256::update(StringView text) noexcept {
    update(Span<const std::byte>(reinterpret_cast<const std::byte *>(text.data()), text.size()));
}

Sha256::Digest Sha256::finish() noexcept {
    debugCheck(!m_finished, "Sha256::finish called twice");
    const std::uint64_t bitLength = m_totalBytes * 8;

    // Padding: 0x80, zeros to 56 mod 64, then the 64-bit big-endian length.
    m_buffer[m_buffered++] = 0x80;
    if (m_buffered > 56) {
        std::memset(m_buffer.data() + m_buffered, 0, m_buffer.size() - m_buffered);
        compressBlocks(m_buffer.data(), 1);
        m_buffered = 0;
    }
    std::memset(m_buffer.data() + m_buffered, 0, 56 - m_buffered);
    for (int i = 0; i < 8; ++i) {
        m_buffer[static_cast<std::size_t>(56 + i)] = static_cast<std::uint8_t>(bitLength >> (56 - 8 * i));
    }
    compressBlocks(m_buffer.data(), 1);
    m_finished = true;

    Digest digest{};
    for (std::size_t i = 0; i < 8; ++i) {
        digest[i * 4] = static_cast<std::uint8_t>(m_state[i] >> 24);
        digest[i * 4 + 1] = static_cast<std::uint8_t>(m_state[i] >> 16);
        digest[i * 4 + 2] = static_cast<std::uint8_t>(m_state[i] >> 8);
        digest[i * 4 + 3] = static_cast<std::uint8_t>(m_state[i]);
    }
    return digest;
}

Sha256::Digest Sha256::hash(Span<const std::byte> data) noexcept {
    Sha256 sha;
    sha.update(data);
    return sha.finish();
}

Sha256::Digest Sha256::hash(StringView text) noexcept {
    Sha256 sha;
    sha.update(text);
    return sha.finish();
}

String Sha256::toHex(const Digest &digest) {
    constexpr char kHex[] = "0123456789abcdef";
    String out;
    out.reserve(64);
    for (std::uint8_t byte : digest) {
        out += kHex[byte >> 4];
        out += kHex[byte & 0x0F];
    }
    return out;
}

Sha256::Digest hmacSha256(Span<const std::byte> key, Span<const std::byte> message) noexcept {
    std::array<std::uint8_t, 64> block{};
    if (key.size() > block.size()) {
        const Sha256::Digest hashed = Sha256::hash(key);
        std::copy(hashed.begin(), hashed.end(), block.begin());
    } else {
        for (std::size_t i = 0; i < key.size(); ++i) {
            block[i] = static_cast<std::uint8_t>(key[i]);
        }
    }
    std::array<std::byte, 64> pad{};
    for (std::size_t i = 0; i < pad.size(); ++i) {
        pad[i] = static_cast<std::byte>(block[i] ^ 0x36u);
    }
    Sha256 inner;
    inner.update(Span<const std::byte>(pad.data(), pad.size()));
    inner.update(message);
    const Sha256::Digest innerDigest = inner.finish();
    for (std::size_t i = 0; i < pad.size(); ++i) {
        pad[i] = static_cast<std::byte>(block[i] ^ 0x5Cu);
    }
    Sha256 outer;
    outer.update(Span<const std::byte>(pad.data(), pad.size()));
    outer.update(Span<const std::byte>(reinterpret_cast<const std::byte *>(innerDigest.data()), innerDigest.size()));
    return outer.finish();
}

Sha256::Digest hmacSha256(StringView key, StringView message) noexcept {
    return hmacSha256(Span<const std::byte>(reinterpret_cast<const std::byte *>(key.data()), key.size()),
                      Span<const std::byte>(reinterpret_cast<const std::byte *>(message.data()), message.size()));
}

} // namespace cfw
