// Baseline JPEG encoder: JFIF, YCbCr with optional 4:2:0 subsampling, the
// IJG quality scale, and the standard Huffman tables. The DCT is Arai, Agui
// and Nakajima's (5 multiplications a row), in float, its scale folded into
// the quantiser; each step works on eight rows or columns at once (loops the
// compiler vectorises).

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <new>

#include "JpegTables.h"
#include "Simd.h"
#include "cfw/image/Jpeg.h"

namespace cfw {

namespace {

using jpeg::kZigzag;

struct HuffmanCode {
    std::array<std::uint16_t, 256> code{};
    std::array<std::uint8_t, 256> size{};

    explicit HuffmanCode(const jpeg::StandardHuffman &table) {
        std::uint16_t c = 0;
        std::size_t k = 0;
        for (unsigned len = 1; len <= 16; ++len) {
            for (unsigned i = 0; i < table.counts[len - 1]; ++i, ++k, ++c) {
                code[table.values[k]] = c;
                size[table.values[k]] = static_cast<std::uint8_t>(len);
            }
            c = static_cast<std::uint16_t>(c << 1);
        }
    }
};

// Writes the entropy-coded data after what `out` holds: 32 bits at a time
// when none of their bytes is 0xFF (which needs a stuffed zero after it).
class BitWriter {
public:
    explicit BitWriter(std::vector<std::byte> &out) : m_out(out), m_size(out.size()) {}

    // Room for one block's worth (at most 64 codes of 27 bits, each byte
    // possibly stuffed) before it is written.
    void reserveBlock() {
        if (m_out.size() - m_size < 512) {
            m_out.resize(std::max<std::size_t>(m_out.size() * 2, m_size + 4096));
        }
    }

    // n (at most 27) bits, the low ones of `bits`.
    void put(std::uint32_t bits, unsigned n) {
        m_bits = (m_bits << n) | (bits & ((1u << n) - 1u));
        m_count += n;
        if (m_count >= 32) {
            m_count -= 32;
            const auto word = static_cast<std::uint32_t>(m_bits >> m_count);
            if (!hasFF(word)) {
                std::byte *o = m_out.data() + m_size;
                o[0] = static_cast<std::byte>(word >> 24);
                o[1] = static_cast<std::byte>(word >> 16);
                o[2] = static_cast<std::byte>(word >> 8);
                o[3] = static_cast<std::byte>(word);
                m_size += 4;
            } else {
                for (int shift = 24; shift >= 0; shift -= 8) {
                    emit(static_cast<std::uint8_t>(word >> shift));
                }
            }
        }
    }
    // Pads the last byte with 1 bits (T.81 F.1.2.3); leaves `out` holding
    // exactly what was written.
    void flush() {
        while (m_count >= 8) {
            m_count -= 8;
            emit(static_cast<std::uint8_t>(m_bits >> m_count));
        }
        if (m_count > 0) {
            emit(static_cast<std::uint8_t>((m_bits << (8 - m_count)) | (0xFFu >> m_count)));
            m_count = 0;
        }
        m_out.resize(m_size);
    }

private:
    static bool hasFF(std::uint32_t w) noexcept {
        const std::uint32_t x = ~w; // 0xFF bytes become zero
        return ((x - 0x01010101u) & ~x & 0x80808080u) != 0;
    }
    void emit(std::uint8_t byte) {
        m_out[m_size++] = static_cast<std::byte>(byte);
        if (byte == 0xFF) {
            m_out[m_size++] = std::byte{0}; // byte stuffing
        }
    }

    std::vector<std::byte> &m_out;
    std::size_t m_size; // bytes written
    std::uint64_t m_bits = 0;
    unsigned m_count = 0;
};

void putByte(std::vector<std::byte> &out, unsigned b) { out.push_back(static_cast<std::byte>(b & 0xFFu)); }
void put16(std::vector<std::byte> &out, unsigned v) {
    putByte(out, v >> 8);
    putByte(out, v);
}

std::array<std::uint8_t, 64> scaledQuant(const std::array<std::uint8_t, 64> &base, int quality) {
    quality = std::clamp(quality, 1, 100);
    const int scale = quality < 50 ? 5000 / quality : 200 - quality * 2;
    std::array<std::uint8_t, 64> out{};
    for (std::size_t i = 0; i < 64; ++i) {
        out[i] = static_cast<std::uint8_t>(std::clamp((base[i] * scale + 50) / 100, 1, 255));
    }
    return out;
}

// One AAN DCT pass over eight vectors of eight (vector k: in + k stride;
// lane i of each is column i), into d (vector k at d + 8k).
void aanPass(const float *in, std::size_t stride, float *d) {
    for (std::size_t i = 0; i < 8; ++i) {
        const float *c = in + i;
        const float t0 = c[0] + c[7 * stride], t7 = c[0] - c[7 * stride];
        const float t1 = c[stride] + c[6 * stride], t6 = c[stride] - c[6 * stride];
        const float t2 = c[2 * stride] + c[5 * stride], t5 = c[2 * stride] - c[5 * stride];
        const float t3 = c[3 * stride] + c[4 * stride], t4 = c[3 * stride] - c[4 * stride];
        // Even part.
        const float t10 = t0 + t3, t13 = t0 - t3, t11 = t1 + t2, t12 = t1 - t2;
        d[i] = t10 + t11;
        d[32 + i] = t10 - t11;
        const float z1 = (t12 + t13) * 0.707106781f;
        d[16 + i] = t13 + z1;
        d[48 + i] = t13 - z1;
        // Odd part.
        const float o10 = t4 + t5, o11 = t5 + t6, o12 = t6 + t7;
        const float z5 = (o10 - o12) * 0.382683433f;
        const float z2 = 0.541196100f * o10 + z5;
        const float z4 = 1.306562965f * o12 + z5;
        const float z3 = o11 * 0.707106781f;
        const float z11 = t7 + z3, z13 = t7 - z3;
        d[40 + i] = z13 + z2;
        d[24 + i] = z13 - z2;
        d[8 + i] = z11 + z4;
        d[56 + i] = z11 - z4;
    }
}

// The quantiser of each coefficient as the DCT leaves it (row u, column v:
// horizontal frequency v... see fdctQuantize), times the AAN scale.
std::array<float, 64> divisors(const std::array<std::uint8_t, 64> &q) {
    std::array<double, 8> scale{};
    for (std::size_t k = 0; k < 8; ++k) {
        scale[k] = k == 0 ? 1.0 : std::cos(static_cast<double>(k) * 3.14159265358979323846 / 16.0) * std::sqrt(2.0);
    }
    std::array<float, 64> out{};
    for (std::size_t u = 0; u < 8; ++u) {     // horizontal frequency
        for (std::size_t v = 0; v < 8; ++v) { // vertical frequency
            out[u * 8 + v] = static_cast<float>(1.0 / (q[v * 8 + u] * scale[u] * scale[v] * 8.0));
        }
    }
    return out;
}

// For zigzag position k: where fdctQuantize leaves that coefficient (it
// leaves horizontal frequency u, vertical v at u * 8 + v).
constexpr std::array<std::uint8_t, 64> transposedZigzag() {
    std::array<std::uint8_t, 64> out{};
    for (std::size_t k = 0; k < 64; ++k) {
        const unsigned n = kZigzag[k];
        out[k] = static_cast<std::uint8_t>((n % 8) * 8 + n / 8);
    }
    return out;
}
constexpr std::array<std::uint8_t, 64> kZigzagT = transposedZigzag();

// The other way: for where fdctQuantize leaves a coefficient, its zigzag
// position.
constexpr std::array<std::uint8_t, 64> zigzagPositions() {
    std::array<std::uint8_t, 64> out{};
    for (std::size_t k = 0; k < 64; ++k) {
        out[kZigzagT[k]] = static_cast<std::uint8_t>(k);
    }
    return out;
}
constexpr std::array<std::uint8_t, 64> kZigzagPosition = zigzagPositions();

// Forward DCT of an 8x8 block of level-shifted samples (rows `stride`
// apart), then quantisation, rounded to nearest. Leaves the coefficient of
// horizontal frequency u and vertical v at out[u * 8 + v].
// Which of the 64 (as stored) are not zero, bit i for out[i].
std::uint64_t nonzeroMask(const std::array<int, 64> &coef) {
    std::array<std::uint8_t, 64> flags;
    for (std::size_t i = 0; i < 64; ++i) {
        flags[i] = coef[i] != 0 ? 1 : 0;
    }
    std::uint64_t stored = 0;
    for (std::size_t g = 0; g < 8; ++g) {
        // Eight flags (one per byte) to eight bits: the multiplication moves
        // byte i's bit to bit 56 + i, with no two terms on one bit.
        std::uint64_t eight = 0; // flag i in byte i (one load where bytes are little-endian)
        for (std::size_t i = 0; i < 8; ++i) {
            eight |= static_cast<std::uint64_t>(flags[g * 8 + i]) << (8 * i);
        }
        stored |= ((eight * 0x0102040810204080u) >> 56) << (g * 8);
    }
    return stored;
}

void fdctQuantize(const float *samples, std::size_t stride, const std::array<float, 64> &divisor,
                  std::array<int, 64> &out) {
    std::array<float, 64> block;
    aanPass(samples, stride, block.data()); // down each column: block[v * 8 + x]
    std::array<float, 64> t;
    for (std::size_t r = 0; r < 8; ++r) {
        for (std::size_t c = 0; c < 8; ++c) {
            t[c * 8 + r] = block[r * 8 + c];
        }
    }
    aanPass(t.data(), 8, block.data()); // along each row: block[u * 8 + v]
    for (std::size_t i = 0; i < 64; ++i) {
        // Baseline allows 11-bit DC and 10-bit AC magnitudes: clamped first
        // (the same as after rounding), then rounded to nearest, halves up
        // (the offset keeps the truncation a floor).
        const float limit = i == 0 ? 2047.0f : 1023.0f;
        const float v = std::min(std::max(block[i] * divisor[i], -limit), limit);
        out[i] = static_cast<int>(v + 16384.5f) - 16384;
    }
}

#ifdef CFW_IMAGE_X86
// fdctQuantize with AVX2: each row of eight is one vector, so a pass is the
// same float operations on eight lanes at once, in the same order and
// without fused multiply-adds: the coefficients are identical. Also returns
// nonzeroMask(out).
CFW_IMAGE_AVX2 inline void aanPassAvx2(const __m256 *c, __m256 *d) {
    const __m256 t0 = _mm256_add_ps(c[0], c[7]), t7 = _mm256_sub_ps(c[0], c[7]);
    const __m256 t1 = _mm256_add_ps(c[1], c[6]), t6 = _mm256_sub_ps(c[1], c[6]);
    const __m256 t2 = _mm256_add_ps(c[2], c[5]), t5 = _mm256_sub_ps(c[2], c[5]);
    const __m256 t3 = _mm256_add_ps(c[3], c[4]), t4 = _mm256_sub_ps(c[3], c[4]);
    const __m256 t10 = _mm256_add_ps(t0, t3), t13 = _mm256_sub_ps(t0, t3);
    const __m256 t11 = _mm256_add_ps(t1, t2), t12 = _mm256_sub_ps(t1, t2);
    d[0] = _mm256_add_ps(t10, t11);
    d[4] = _mm256_sub_ps(t10, t11);
    const __m256 z1 = _mm256_mul_ps(_mm256_add_ps(t12, t13), _mm256_set1_ps(0.707106781f));
    d[2] = _mm256_add_ps(t13, z1);
    d[6] = _mm256_sub_ps(t13, z1);
    const __m256 o10 = _mm256_add_ps(t4, t5), o11 = _mm256_add_ps(t5, t6), o12 = _mm256_add_ps(t6, t7);
    const __m256 z5 = _mm256_mul_ps(_mm256_sub_ps(o10, o12), _mm256_set1_ps(0.382683433f));
    const __m256 z2 = _mm256_add_ps(_mm256_mul_ps(_mm256_set1_ps(0.541196100f), o10), z5);
    const __m256 z4 = _mm256_add_ps(_mm256_mul_ps(_mm256_set1_ps(1.306562965f), o12), z5);
    const __m256 z3 = _mm256_mul_ps(o11, _mm256_set1_ps(0.707106781f));
    const __m256 z11 = _mm256_add_ps(t7, z3), z13 = _mm256_sub_ps(t7, z3);
    d[5] = _mm256_add_ps(z13, z2);
    d[3] = _mm256_sub_ps(z13, z2);
    d[1] = _mm256_add_ps(z11, z4);
    d[7] = _mm256_sub_ps(z11, z4);
}

CFW_IMAGE_AVX2 inline void transpose8x8(__m256 *r) {
    const __m256 t0 = _mm256_unpacklo_ps(r[0], r[1]), t1 = _mm256_unpackhi_ps(r[0], r[1]);
    const __m256 t2 = _mm256_unpacklo_ps(r[2], r[3]), t3 = _mm256_unpackhi_ps(r[2], r[3]);
    const __m256 t4 = _mm256_unpacklo_ps(r[4], r[5]), t5 = _mm256_unpackhi_ps(r[4], r[5]);
    const __m256 t6 = _mm256_unpacklo_ps(r[6], r[7]), t7 = _mm256_unpackhi_ps(r[6], r[7]);
    const __m256 u0 = _mm256_shuffle_ps(t0, t2, 0x44), u1 = _mm256_shuffle_ps(t0, t2, 0xEE);
    const __m256 u2 = _mm256_shuffle_ps(t1, t3, 0x44), u3 = _mm256_shuffle_ps(t1, t3, 0xEE);
    const __m256 u4 = _mm256_shuffle_ps(t4, t6, 0x44), u5 = _mm256_shuffle_ps(t4, t6, 0xEE);
    const __m256 u6 = _mm256_shuffle_ps(t5, t7, 0x44), u7 = _mm256_shuffle_ps(t5, t7, 0xEE);
    r[0] = _mm256_permute2f128_ps(u0, u4, 0x20);
    r[1] = _mm256_permute2f128_ps(u1, u5, 0x20);
    r[2] = _mm256_permute2f128_ps(u2, u6, 0x20);
    r[3] = _mm256_permute2f128_ps(u3, u7, 0x20);
    r[4] = _mm256_permute2f128_ps(u0, u4, 0x31);
    r[5] = _mm256_permute2f128_ps(u1, u5, 0x31);
    r[6] = _mm256_permute2f128_ps(u2, u6, 0x31);
    r[7] = _mm256_permute2f128_ps(u3, u7, 0x31);
}

CFW_IMAGE_AVX2 std::uint64_t fdctQuantizeAvx2(const float *samples, std::size_t stride, const std::array<float, 64> &divisor,
                                              std::array<int, 64> &out) {
    __m256 rows[8];
    for (std::size_t r = 0; r < 8; ++r) {
        rows[r] = _mm256_loadu_ps(samples + r * stride);
    }
    __m256 d[8];
    aanPassAvx2(rows, d); // down each column: d[v] lane x
    transpose8x8(d);      // d[x] lane v
    aanPassAvx2(d, rows); // along each row: rows[u] lane v
    std::uint64_t mask = 0;
    for (std::size_t u = 0; u < 8; ++u) {
        const __m256 limit = u == 0 ? _mm256_setr_ps(2047, 1023, 1023, 1023, 1023, 1023, 1023, 1023) : _mm256_set1_ps(1023);
        const __m256 scaled = _mm256_mul_ps(rows[u], _mm256_loadu_ps(divisor.data() + u * 8));
        const __m256 v = _mm256_min_ps(_mm256_max_ps(scaled, _mm256_sub_ps(_mm256_setzero_ps(), limit)), limit);
        const __m256i q = _mm256_sub_epi32(_mm256_cvttps_epi32(_mm256_add_ps(v, _mm256_set1_ps(16384.5f))),
                                           _mm256_set1_epi32(16384));
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(out.data() + u * 8), q);
        const __m256i zero = _mm256_cmpeq_epi32(q, _mm256_setzero_si256());
        const auto set = static_cast<std::uint64_t>(~_mm256_movemask_ps(_mm256_castsi256_ps(zero)) & 0xFF);
        mask |= set << (u * 8);
    }
    return mask;
}
#endif

// The quantised coefficients of a block and which of them are not zero.
std::uint64_t transformBlock(const float *samples, std::size_t stride, const std::array<float, 64> &divisor,
                             std::array<int, 64> &out) {
#ifdef CFW_IMAGE_X86
    if (imagesimd::hasAvx2()) {
        return fdctQuantizeAvx2(samples, stride, divisor, out);
    }
#endif
    fdctQuantize(samples, stride, divisor, out);
    return nonzeroMask(out);
}

unsigned bitLength(unsigned v) noexcept { return static_cast<unsigned>(std::bit_width(v)); }

// `stored`: which of `coef` are not zero (nonzeroMask).
void encodeBlock(BitWriter &w, const std::array<int, 64> &coef, std::uint64_t stored, int &predictor,
                 const HuffmanCode &dc, const HuffmanCode &ac) {
    w.reserveBlock();
    // Each code and the bits after it in one put (at most 16 + 11 bits).
    const auto extra = [](int v, unsigned size) {
        return static_cast<std::uint32_t>(v < 0 ? v - 1 : v) & ((1u << size) - 1u);
    };
    const int diff = coef[0] - predictor;
    predictor = coef[0];
    const unsigned dcSize = bitLength(static_cast<unsigned>(std::abs(diff)));
    w.put(static_cast<std::uint32_t>(dc.code[dcSize]) << dcSize | extra(diff, dcSize), dc.size[dcSize] + dcSize);
    // The AC coefficients that are not zero (most are zero), by zigzag position.
    stored &= ~std::uint64_t{1}; // the DC coefficient is coded above
    std::uint64_t nonzero = 0;
    for (; stored != 0; stored &= stored - 1) {
        nonzero |= std::uint64_t{1} << kZigzagPosition[static_cast<std::size_t>(std::countr_zero(stored))];
    }
    unsigned last = 0; // the last coefficient coded
    while (nonzero != 0) {
        const auto k = static_cast<unsigned>(std::countr_zero(nonzero));
        nonzero &= nonzero - 1;
        unsigned run = k - last - 1;
        for (; run > 15; run -= 16) {
            w.put(ac.code[0xF0], ac.size[0xF0]); // 16 zeros
        }
        const int v = coef[kZigzagT[k]];
        const unsigned size = bitLength(static_cast<unsigned>(std::abs(v)));
        const unsigned symbol = run << 4 | size;
        w.put(static_cast<std::uint32_t>(ac.code[symbol]) << size | extra(v, size), ac.size[symbol] + size);
        last = k;
    }
    if (last != 63) {
        w.put(ac.code[0x00], ac.size[0x00]); // end of block
    }
}

void writeHuffmanTable(std::vector<std::byte> &out, unsigned classAndId, const jpeg::StandardHuffman &t) {
    putByte(out, classAndId);
    for (const std::uint8_t c : t.counts) {
        putByte(out, c);
    }
    for (std::size_t i = 0; i < t.valueCount; ++i) {
        putByte(out, t.values[i]);
    }
}

Result<std::vector<std::byte>> encode(const Image &source, const JpegEncodeOptions &options) {
    if (source.empty()) {
        return Error(ErrorCode::InvalidArgument, "jpeg: cannot encode an empty image");
    }
    if (source.width() > 65535 || source.height() > 65535) {
        return Error(ErrorCode::InvalidArgument, "jpeg: images are limited to 65535 pixels a side");
    }
    const Image *image = &source;
    Image straight;
    if (source.alphaMode() == AlphaMode::Premultiplied) {
        Result<Image> copy = source.copy();
        if (!copy) {
            return std::move(copy).error();
        }
        straight = std::move(copy).value();
        straight.unpremultiply();
        image = &straight;
    }
    const std::size_t width = image->width();
    const std::size_t height = image->height();
    const std::size_t mcu = options.subsampleChroma ? 16 : 8;
    const std::size_t paddedW = (width + mcu - 1) / mcu * mcu;
    const std::size_t paddedH = (height + mcu - 1) / mcu * mcu;

    // Y, Cb, Cr of one row of MCUs (jccolor.c constants, less 128: level
    // shifted), edges replicated: made as each row of MCUs is coded.
    // Subsampled chroma is that of each 2x2 average.
    const std::size_t chromaW = options.subsampleChroma ? paddedW / 2 : paddedW;
    const std::size_t chromaRows = options.subsampleChroma ? mcu / 2 : mcu;
    std::vector<float> planes[3];
    planes[0].resize(paddedW * mcu);
    planes[1].resize(chromaW * chromaRows);
    planes[2].resize(chromaW * chromaRows);
    const auto convertRows = [&](std::size_t y0) {
        const auto sourceRow = [&](std::size_t r) { // below the image: the last row again
            return image->row(static_cast<std::uint32_t>(std::min(y0 + r, height - 1))).data();
        };
        // A pixel as one word, red in its low byte (one load each where bytes
        // are little-endian: the loops vectorise).
        const auto word = [](const std::uint8_t *p) {
            if constexpr (std::endian::native == std::endian::little) {
                std::uint32_t w;
                std::memcpy(&w, p, 4);
                return w;
            } else {
                return static_cast<std::uint32_t>(p[0]) | static_cast<std::uint32_t>(p[1]) << 8 |
                       static_cast<std::uint32_t>(p[2]) << 16 | static_cast<std::uint32_t>(p[3]) << 24;
            }
        };
        for (std::size_t r = 0; r < mcu; ++r) {
            float *py = planes[0].data() + r * paddedW;
            const std::uint8_t *px = sourceRow(r);
            for (std::size_t x = 0; x < width; ++x) {
                const std::uint32_t w = word(px + x * 4);
                py[x] = 0.29900f * static_cast<float>(w & 0xFFu) + 0.58700f * static_cast<float>((w >> 8) & 0xFFu) +
                        0.11400f * static_cast<float>((w >> 16) & 0xFFu) - 128.0f;
            }
            std::fill(py + width, py + paddedW, py[width - 1]); // right of it: the last column again
        }
        for (std::size_t r = 0; r < chromaRows; ++r) {
            float *pb = planes[1].data() + r * chromaW;
            float *pr = planes[2].data() + r * chromaW;
            if (!options.subsampleChroma) {
                const std::uint8_t *px = sourceRow(r);
                for (std::size_t x = 0; x < width; ++x, px += 4) {
                    const float red = px[0], green = px[1], blue = px[2];
                    pb[x] = -0.16874f * red - 0.33126f * green + 0.50000f * blue;
                    pr[x] = 0.50000f * red - 0.41869f * green - 0.08131f * blue;
                }
                std::fill(pb + width, pb + paddedW, pb[width - 1]);
                std::fill(pr + width, pr + paddedW, pr[width - 1]);
                continue;
            }
            const std::uint8_t *top = sourceRow(2 * r);
            const std::uint8_t *bottom = sourceRow(2 * r + 1);
            const std::size_t pairs = width / 2; // whole 2x2 squares
            for (std::size_t x = 0; x < pairs; ++x) {
                const std::uint32_t a0 = word(top + x * 8), a1 = word(top + x * 8 + 4);
                const std::uint32_t b0 = word(bottom + x * 8), b1 = word(bottom + x * 8 + 4);
                // Red and blue summed in 16-bit halves, green on its own
                // (four bytes sum to at most 1020).
                const std::uint32_t rb = (a0 & 0x00FF00FFu) + (a1 & 0x00FF00FFu) + (b0 & 0x00FF00FFu) + (b1 & 0x00FF00FFu);
                const std::uint32_t g =
                    ((a0 >> 8) & 0xFFu) + ((a1 >> 8) & 0xFFu) + ((b0 >> 8) & 0xFFu) + ((b1 >> 8) & 0xFFu);
                const float red = static_cast<float>(rb & 0xFFFFu) * 0.25f;
                const float green = static_cast<float>(g) * 0.25f;
                const float blue = static_cast<float>(rb >> 16) * 0.25f;
                pb[x] = -0.16874f * red - 0.33126f * green + 0.50000f * blue;
                pr[x] = 0.50000f * red - 0.41869f * green - 0.08131f * blue;
            }
            for (std::size_t x = pairs; x < chromaW; ++x) { // the last column replicated into the rest
                const std::size_t x0 = std::min(2 * x, width - 1) * 4, x1 = std::min(2 * x + 1, width - 1) * 4;
                const float red = static_cast<float>(top[x0] + top[x1] + bottom[x0] + bottom[x1]) * 0.25f;
                const float green = static_cast<float>(top[x0 + 1] + top[x1 + 1] + bottom[x0 + 1] + bottom[x1 + 1]) * 0.25f;
                const float blue = static_cast<float>(top[x0 + 2] + top[x1 + 2] + bottom[x0 + 2] + bottom[x1 + 2]) * 0.25f;
                pb[x] = -0.16874f * red - 0.33126f * green + 0.50000f * blue;
                pr[x] = 0.50000f * red - 0.41869f * green - 0.08131f * blue;
            }
        }
    };

    const auto lumQ = scaledQuant(jpeg::kLuminanceQuant, options.quality);
    const auto chromQ = scaledQuant(jpeg::kChrominanceQuant, options.quality);
    const auto lumDivisors = divisors(lumQ);
    const auto chromDivisors = divisors(chromQ);
    const HuffmanCode dcLum(jpeg::kDcLuminance);
    const HuffmanCode acLum(jpeg::kAcLuminance);
    const HuffmanCode dcChrom(jpeg::kDcChrominance);
    const HuffmanCode acChrom(jpeg::kAcChrominance);

    std::vector<std::byte> out;
    out.reserve(width * height / 4 + 1024);
    put16(out, 0xFFD8);
    // APP0 JFIF 1.01, no density.
    put16(out, 0xFFE0);
    put16(out, 16);
    for (const char c : {'J', 'F', 'I', 'F', '\0'}) {
        putByte(out, static_cast<unsigned>(c));
    }
    putByte(out, 1);
    putByte(out, 1);
    putByte(out, 0);
    put16(out, 1);
    put16(out, 1);
    putByte(out, 0);
    putByte(out, 0);
    // DQT: both tables, zigzag order.
    put16(out, 0xFFDB);
    put16(out, 2 + 2 * 65);
    for (unsigned id = 0; id < 2; ++id) {
        putByte(out, id);
        const auto &q = id == 0 ? lumQ : chromQ;
        for (std::size_t k = 0; k < 64; ++k) {
            putByte(out, q[kZigzag[k]]);
        }
    }
    // SOF0.
    put16(out, 0xFFC0);
    put16(out, 8 + 3 * 3);
    putByte(out, 8);
    put16(out, static_cast<unsigned>(height));
    put16(out, static_cast<unsigned>(width));
    putByte(out, 3);
    putByte(out, 1);
    putByte(out, options.subsampleChroma ? 0x22u : 0x11u);
    putByte(out, 0);
    putByte(out, 2);
    putByte(out, 0x11);
    putByte(out, 1);
    putByte(out, 3);
    putByte(out, 0x11);
    putByte(out, 1);
    // DHT: the four standard tables.
    put16(out, 0xFFC4);
    put16(out, 2 + (17 + 12) * 2 + (17 + 162) * 2);
    writeHuffmanTable(out, 0x00, jpeg::kDcLuminance);
    writeHuffmanTable(out, 0x10, jpeg::kAcLuminance);
    writeHuffmanTable(out, 0x01, jpeg::kDcChrominance);
    writeHuffmanTable(out, 0x11, jpeg::kAcChrominance);
    // SOS.
    put16(out, 0xFFDA);
    put16(out, 6 + 2 * 3);
    putByte(out, 3);
    putByte(out, 1);
    putByte(out, 0x00);
    putByte(out, 2);
    putByte(out, 0x11);
    putByte(out, 3);
    putByte(out, 0x11);
    putByte(out, 0);
    putByte(out, 63);
    putByte(out, 0);

    BitWriter w(out);
    std::array<int, 3> predictors{};
    std::array<int, 64> coef{};
    for (std::size_t my = 0; my < paddedH; my += mcu) {
        convertRows(my);
        for (std::size_t mx = 0; mx < paddedW; mx += mcu) {
            for (std::size_t by = 0; by < mcu; by += 8) {
                for (std::size_t bx = 0; bx < mcu; bx += 8) {
                    const std::uint64_t stored = transformBlock(planes[0].data() + by * paddedW + mx + bx, paddedW, lumDivisors, coef);
                    encodeBlock(w, coef, stored, predictors[0], dcLum, acLum);
                }
            }
            const std::size_t cx = options.subsampleChroma ? mx / 2 : mx;
            for (std::size_t c = 1; c < 3; ++c) {
                const std::uint64_t stored = transformBlock(planes[c].data() + cx, chromaW, chromDivisors, coef);
                encodeBlock(w, coef, stored, predictors[c], dcChrom, acChrom);
            }
        }
    }
    w.flush();
    put16(out, 0xFFD9);
    return out;
}

} // namespace

Result<std::vector<std::byte>> encodeJpeg(const Image &image, const JpegEncodeOptions &options) {
    try {
        return encode(image, options);
    } catch (const std::bad_alloc &) {
        return Error(ErrorCode::OutOfMemory, "jpeg: out of memory");
    }
}

} // namespace cfw
