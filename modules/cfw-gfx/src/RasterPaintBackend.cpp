#include "cfw/gfx/RasterPaintBackend.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>

#include "cfw/image/Image.h"

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#define CFW_GFX_STREAM_FILL 1
#define CFW_GFX_SSE2 1
#endif
// AVX2 (eight pixels at a time) where the CPU has it, chosen at run time:
// GCC and Clang on x86-64 only.
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define CFW_GFX_AVX2 1
#endif

namespace cfw {

namespace {

// A fill this large (more than the caches keep) is streamed.
bool largeFill(int rows, int count) {
    return static_cast<std::size_t>(rows) * static_cast<std::size_t>(count) * 4u >= (std::size_t{1} << 20);
}

// Fills `rows` rows of `count` pixels with one colour. `stream` (a large
// area: largeFill) writes with streaming stores, which do not read each
// line in first, as memset does.
void fillRows(std::uint8_t *first, std::size_t stride, int rows, int count, std::uint32_t colour, bool stream) {
#ifdef CFW_GFX_STREAM_FILL
    if (stream) {
        const __m128i v = _mm_set1_epi32(static_cast<int>(colour));
        for (int y = 0; y < rows; ++y) {
            auto *row = reinterpret_cast<std::uint32_t *>(first + static_cast<std::size_t>(y) * stride);
            int i = 0;
            while (i < count && (reinterpret_cast<std::uintptr_t>(row + i) & 15u) != 0) {
                row[i++] = colour;
            }
            for (; i + 4 <= count; i += 4) {
                _mm_stream_si128(reinterpret_cast<__m128i *>(row + i), v);
            }
            for (; i < count; ++i) {
                row[i] = colour;
            }
        }
        return; // the caller fences (streamFence) when done
    }
#endif
    (void)stream;
    for (int y = 0; y < rows; ++y) {
        std::fill_n(reinterpret_cast<std::uint32_t *>(first + static_cast<std::size_t>(y) * stride), count, colour);
    }
}

// After streamed fills: they are in memory before anything reads them.
void streamFence(bool stream) {
#ifdef CFW_GFX_STREAM_FILL
    if (stream) {
        _mm_sfence();
    }
#endif
    (void)stream;
}

// x * y / 255, rounded, for x, y in [0, 255].
inline std::uint32_t mul255(std::uint32_t x, std::uint32_t y) noexcept {
    const std::uint32_t t = x * y + 128u;
    return (t + (t >> 8)) >> 8;
}

inline std::uint8_t toByte(std::uint32_t v) noexcept { return static_cast<std::uint8_t>(std::min(v, 255u)); }

inline std::uint8_t unitToByte(float v) noexcept {
    if (!(v > 0.0f)) {
        return 0;
    }
    return static_cast<std::uint8_t>(std::lround(std::min(v, 1.0f) * 255.0f));
}

// Premultiplied 8-bit RGBA of a straight sRGB colour.
std::array<std::uint8_t, 4> premultiplied(const Color &c) noexcept {
    const std::array<std::uint8_t, 4> s = c.toRgba8();
    return {static_cast<std::uint8_t>(mul255(s[0], s[3])), static_cast<std::uint8_t>(mul255(s[1], s[3])),
            static_cast<std::uint8_t>(mul255(s[2], s[3])), s[3]};
}

// ---- Blending: premultiplied source over destination, mixed by coverage. ----

// The per-channel result of each mode at full coverage.
template <BlendMode M>
inline std::uint32_t op(std::uint32_t s, std::uint32_t d, std::uint32_t sa, std::uint32_t da) noexcept {
    if constexpr (M == BlendMode::Source) {
        return s;
    } else if constexpr (M == BlendMode::DestinationIn) {
        return mul255(d, sa);
    } else if constexpr (M == BlendMode::DestinationOut) {
        return mul255(d, 255u - sa);
    } else if constexpr (M == BlendMode::Multiply) {
        return std::min((s * d + s * (255u - da) + d * (255u - sa) + 127u) / 255u, 255u);
    } else if constexpr (M == BlendMode::Screen) {
        return s + d - mul255(s, d);
    } else if constexpr (M == BlendMode::Plus) {
        return std::min(s + d, 255u);
    } else if constexpr (M == BlendMode::Difference) {
        // Qt's: s + d - 2 min(s da, d sa) / 255 (the alpha channel is
        // blended as source-over: see blendRow).
        const std::uint32_t m = std::min(s * da, d * sa) + 128u;
        return s + d - 2u * ((m + (m >> 8)) >> 8);
    } else {
        return s + mul255(d, 255u - sa);
    }
}

// mul255 on the four bytes of a pixel, two at a time (identical results:
// each 16-bit lane holds at most 255 * 255 + 128 + 254).
inline std::uint32_t mul255Packed(std::uint32_t x, std::uint32_t a) noexcept {
    std::uint32_t lo = (x & 0x00FF00FFu) * a + 0x00800080u;
    lo = ((lo + ((lo >> 8) & 0x00FF00FFu)) >> 8) & 0x00FF00FFu;
    std::uint32_t hi = ((x >> 8) & 0x00FF00FFu) * a + 0x00800080u;
    hi = (hi + ((hi >> 8) & 0x00FF00FFu)) & 0xFF00FF00u;
    return lo | hi;
}

// Source-over of one solid premultiplied colour (the text and plain-fill
// case). Premultiplied sums cannot exceed 255, so lanes never carry.
inline void blendSolidOverPixel(std::uint8_t *d, std::uint32_t src, std::uint32_t srcAlpha, std::uint32_t c) {
    if (c == 0) {
        return;
    }
    const std::uint32_t sc = c == 255 ? src : mul255Packed(src, c);
    const std::uint32_t a = c == 255 ? srcAlpha : mul255(srcAlpha, c);
    std::uint32_t out = sc;
    if (a != 255) {
        std::uint32_t dst;
        std::memcpy(&dst, d, 4);
        out = sc + mul255Packed(dst, 255u - a);
    }
    std::memcpy(d, &out, 4);
}

#ifdef CFW_GFX_SSE2
// mul255 in each 16-bit lane: (t + (t >> 8)) >> 8 with t = x * y + 128,
// as the scalar one (every intermediate fits in 16 bits).
inline __m128i mul255x8(__m128i x, __m128i y) {
    const __m128i t = _mm_add_epi16(_mm_mullo_epi16(x, y), _mm_set1_epi16(128));
    return _mm_srli_epi16(_mm_add_epi16(t, _mm_srli_epi16(t, 8)), 8);
}

// Two pixels (16-bit lanes): colour times coverage, plus the destination
// times what that leaves (255 - the covered alpha, lane 3 of each pixel).
inline __m128i overTwo(__m128i src, __m128i dst, __m128i cov) {
    const __m128i sc = mul255x8(src, cov);
    __m128i a = _mm_shufflelo_epi16(sc, _MM_SHUFFLE(3, 3, 3, 3));
    a = _mm_shufflehi_epi16(a, _MM_SHUFFLE(3, 3, 3, 3));
    return _mm_add_epi16(sc, mul255x8(dst, _mm_sub_epi16(_mm_set1_epi16(255), a)));
}
#endif

#ifdef CFW_GFX_SSE2
// Bilinear samples of two pixels, with the scalar arithmetic exactly: texels
// premultiplied if straight (mul255 by their alpha; alpha by 255, so kept),
// top = p00 (256 - fx) + p10 fx and bottom likewise in 16-bit lanes (at most
// 65280), then (top (256 - fy) + bottom fy + 32768) >> 16 from full 32-bit
// products. `ta`/`tb`: p00, p10, p01, p11 as RGBA words. Writes 8 bytes.
inline __m128i texelPair(std::uint32_t a, std::uint32_t b, bool straight) {
    const __m128i zero = _mm_setzero_si128();
    __m128i v = _mm_unpacklo_epi8(_mm_set_epi32(0, 0, static_cast<int>(b), static_cast<int>(a)), zero);
    if (straight) {
        __m128i alpha = _mm_shufflelo_epi16(v, _MM_SHUFFLE(3, 3, 3, 3));
        alpha = _mm_shufflehi_epi16(alpha, _MM_SHUFFLE(3, 3, 3, 3));
        const __m128i alphaLanes = _mm_set_epi16(-1, 0, 0, 0, -1, 0, 0, 0);
        alpha = _mm_or_si128(_mm_andnot_si128(alphaLanes, alpha), _mm_and_si128(alphaLanes, _mm_set1_epi16(255)));
        v = mul255x8(v, alpha);
    }
    return v;
}

inline void bilinearTwo(const std::uint32_t ta[4], std::uint32_t fxa, std::uint32_t fya, const std::uint32_t tb[4],
                        std::uint32_t fxb, std::uint32_t fyb, bool straight, std::uint8_t *out) {
    // Opaque texels premultiply to themselves: skipped.
    straight = straight && ((ta[0] & ta[1] & ta[2] & ta[3] & tb[0] & tb[1] & tb[2] & tb[3]) >> 24) != 255u;
    const __m128i p00 = texelPair(ta[0], tb[0], straight);
    const __m128i p10 = texelPair(ta[1], tb[1], straight);
    const __m128i p01 = texelPair(ta[2], tb[2], straight);
    const __m128i p11 = texelPair(ta[3], tb[3], straight);
    const auto lanes = [](std::uint32_t a, std::uint32_t b) {
        const auto x = static_cast<short>(a), y = static_cast<short>(b);
        return _mm_set_epi16(y, y, y, y, x, x, x, x);
    };
    const __m128i fx = lanes(fxa, fxb);
    const __m128i ifx = _mm_sub_epi16(_mm_set1_epi16(256), fx);
    const __m128i top = _mm_add_epi16(_mm_mullo_epi16(p00, ifx), _mm_mullo_epi16(p10, fx));
    const __m128i bottom = _mm_add_epi16(_mm_mullo_epi16(p01, ifx), _mm_mullo_epi16(p11, fx));
    const __m128i fy = lanes(fya, fyb);
    const __m128i ify = _mm_sub_epi16(_mm_set1_epi16(256), fy);
    const __m128i tl = _mm_mullo_epi16(top, ify), th = _mm_mulhi_epu16(top, ify);
    const __m128i bl = _mm_mullo_epi16(bottom, fy), bh = _mm_mulhi_epu16(bottom, fy);
    const __m128i half = _mm_set1_epi32(32768);
    __m128i lo = _mm_add_epi32(_mm_unpacklo_epi16(tl, th), _mm_unpacklo_epi16(bl, bh));
    __m128i hi = _mm_add_epi32(_mm_unpackhi_epi16(tl, th), _mm_unpackhi_epi16(bl, bh));
    lo = _mm_srli_epi32(_mm_add_epi32(lo, half), 16);
    hi = _mm_srli_epi32(_mm_add_epi32(hi, half), 16);
    _mm_storel_epi64(reinterpret_cast<__m128i *>(out), _mm_packus_epi16(_mm_packs_epi32(lo, hi), _mm_setzero_si128()));
}
#endif

#ifdef CFW_GFX_AVX2
bool hasAvx2() noexcept {
    static const bool yes = [] {
        __builtin_cpu_init();
        return __builtin_cpu_supports("avx2") != 0;
    }();
    return yes;
}

// mul255x8 in sixteen lanes.
__attribute__((target("avx2"))) inline __m256i mul255x16(__m256i x, __m256i y) {
    const __m256i t = _mm256_add_epi16(_mm256_mullo_epi16(x, y), _mm256_set1_epi16(128));
    return _mm256_srli_epi16(_mm256_add_epi16(t, _mm256_srli_epi16(t, 8)), 8);
}

// texelPair's premultiplication, four pixels in 16-bit lanes.
__attribute__((target("avx2"))) inline __m256i premultiplyFour(__m256i v) {
    __m256i alpha = _mm256_shufflelo_epi16(v, _MM_SHUFFLE(3, 3, 3, 3));
    alpha = _mm256_shufflehi_epi16(alpha, _MM_SHUFFLE(3, 3, 3, 3));
    const __m256i alphaLanes = _mm256_set_epi16(-1, 0, 0, 0, -1, 0, 0, 0, -1, 0, 0, 0, -1, 0, 0, 0);
    alpha = _mm256_blendv_epi8(alpha, _mm256_set1_epi16(255), alphaLanes);
    return mul255x16(v, alpha);
}

// bilinearTwo's arithmetic for four pixels in 16-bit lanes (fx, fy: each
// pixel's weight in its four lanes): the four results, still 16-bit.
__attribute__((target("avx2"))) inline __m256i bilinearFour(__m256i p00, __m256i p10, __m256i p01, __m256i p11, __m256i fx,
                                                            __m256i fy) {
    const __m256i ifx = _mm256_sub_epi16(_mm256_set1_epi16(256), fx);
    const __m256i top = _mm256_add_epi16(_mm256_mullo_epi16(p00, ifx), _mm256_mullo_epi16(p10, fx));
    const __m256i bottom = _mm256_add_epi16(_mm256_mullo_epi16(p01, ifx), _mm256_mullo_epi16(p11, fx));
    const __m256i ify = _mm256_sub_epi16(_mm256_set1_epi16(256), fy);
    const __m256i tl = _mm256_mullo_epi16(top, ify), th = _mm256_mulhi_epu16(top, ify);
    const __m256i bl = _mm256_mullo_epi16(bottom, fy), bh = _mm256_mulhi_epu16(bottom, fy);
    const __m256i half = _mm256_set1_epi32(32768);
    __m256i lo = _mm256_add_epi32(_mm256_unpacklo_epi16(tl, th), _mm256_unpacklo_epi16(bl, bh));
    __m256i hi = _mm256_add_epi32(_mm256_unpackhi_epi16(tl, th), _mm256_unpackhi_epi16(bl, bh));
    lo = _mm256_srli_epi32(_mm256_add_epi32(lo, half), 16);
    hi = _mm256_srli_epi32(_mm256_add_epi32(hi, half), 16);
    return _mm256_packs_epi32(lo, hi);
}

// Eight bilinear samples (bilinearTwo's arithmetic): texels p00, p10, p01,
// p11 of each pixel (RGBA words), weights fx and fy (0..255, one per 32-bit
// lane). Writes 32 bytes.
__attribute__((target("avx2"))) inline void bilinearEight(__m256i g00, __m256i g10, __m256i g01, __m256i g11, __m256i fx,
                                                          __m256i fy, bool straight, std::uint8_t *out) {
    const __m256i zero = _mm256_setzero_si256();
    const __m256i alphaMask = _mm256_set1_epi32(static_cast<int>(0xff000000u));
    // Opaque texels premultiply to themselves: skipped.
    const __m256i alphas = _mm256_and_si256(_mm256_and_si256(_mm256_and_si256(g00, g10), _mm256_and_si256(g01, g11)), alphaMask);
    const bool premultiply = straight && _mm256_movemask_epi8(_mm256_cmpeq_epi32(alphas, alphaMask)) != -1;
    // Each pixel's weights in both halves of its 32-bit lane.
    const __m256i fxw = _mm256_or_si256(fx, _mm256_slli_epi32(fx, 16));
    const __m256i fyw = _mm256_or_si256(fy, _mm256_slli_epi32(fy, 16));
    // Pixels 0, 1, 4, 5 (low) and 2, 3, 6, 7 (high), as the unpacks give them.
    __m256i lo00 = _mm256_unpacklo_epi8(g00, zero), lo10 = _mm256_unpacklo_epi8(g10, zero);
    __m256i lo01 = _mm256_unpacklo_epi8(g01, zero), lo11 = _mm256_unpacklo_epi8(g11, zero);
    __m256i hi00 = _mm256_unpackhi_epi8(g00, zero), hi10 = _mm256_unpackhi_epi8(g10, zero);
    __m256i hi01 = _mm256_unpackhi_epi8(g01, zero), hi11 = _mm256_unpackhi_epi8(g11, zero);
    if (premultiply) {
        lo00 = premultiplyFour(lo00);
        lo10 = premultiplyFour(lo10);
        lo01 = premultiplyFour(lo01);
        lo11 = premultiplyFour(lo11);
        hi00 = premultiplyFour(hi00);
        hi10 = premultiplyFour(hi10);
        hi01 = premultiplyFour(hi01);
        hi11 = premultiplyFour(hi11);
    }
    const __m256i low = bilinearFour(lo00, lo10, lo01, lo11, _mm256_unpacklo_epi32(fxw, fxw), _mm256_unpacklo_epi32(fyw, fyw));
    const __m256i high = bilinearFour(hi00, hi10, hi01, hi11, _mm256_unpackhi_epi32(fxw, fxw), _mm256_unpackhi_epi32(fyw, fyw));
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(out), _mm256_packus_epi16(low, high));
}

// fetchImageRow's smooth loop, eight pixels at a time while every column is
// one (columnA >= 0): rows a and b, the columns' texels and weights, the
// rows' weight fy. Returns how many were done (a multiple of eight).
__attribute__((target("avx2"))) int imageRowEightsAvx2(const std::uint8_t *rowA, const std::uint8_t *rowB, const int *columnA,
                                                       const int *columnB, const std::uint32_t *weight, std::uint32_t fy,
                                                       bool straight, int count, std::uint8_t *out) {
    const __m256i fyv = _mm256_set1_epi32(static_cast<int>(fy));
    const auto *a = reinterpret_cast<const int *>(rowA);
    const auto *b = reinterpret_cast<const int *>(rowB);
    int done = 0;
    for (; done + 8 <= count; done += 8) {
        const __m256i ca = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(columnA + done));
        if (_mm256_movemask_ps(_mm256_castsi256_ps(ca)) != 0) {
            break; // a column of none (negative): the scalar loop takes it
        }
        const __m256i cb = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(columnB + done));
        const __m256i fx = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(weight + done));
        bilinearEight(_mm256_i32gather_epi32(a, ca, 4), _mm256_i32gather_epi32(a, cb, 4), _mm256_i32gather_epi32(b, ca, 4),
                      _mm256_i32gather_epi32(b, cb, 4), fx, fyv, straight, out + static_cast<std::size_t>(done) * 4u);
    }
    return done;
}

// The integer part (floor, as fetch()'s) and the weight (0..255) of four
// coordinates less a half.
__attribute__((target("avx2"))) inline void splitFour(const double *p, __m128i &whole, __m128i &weight) {
    const __m256d f = _mm256_sub_pd(_mm256_loadu_pd(p), _mm256_set1_pd(0.5));
    __m128i i = _mm256_cvttpd_epi32(f);
    const __m256i below = _mm256_castpd_si256(_mm256_cmp_pd(f, _mm256_cvtepi32_pd(i), _CMP_LT_OQ));
    // The low half of each 64-bit mask: -1 where the cast rounded up.
    const __m128i step = _mm256_castsi256_si128(_mm256_permutevar8x32_epi32(below, _mm256_setr_epi32(0, 2, 4, 6, 0, 2, 4, 6)));
    i = _mm_add_epi32(i, step);
    whole = i;
    weight = _mm256_cvttpd_epi32(_mm256_mul_pd(_mm256_sub_pd(f, _mm256_cvtepi32_pd(i)), _mm256_set1_pd(256.0)));
}

// fetch()'s smooth transformed-image loop for whole runs of eight pixels
// whose texels are all inside [x0, x1) x [y0, y1) (byte offsets fit in
// 32 bits: the caller checks): u and v step by du and dv one pixel at a
// time, as there, and are left after the last pixel done. Returns how many
// were done (a multiple of eight; it stops at a run reaching outside).
__attribute__((target("avx2"))) int imageEightsAvx2(const std::uint8_t *base, std::size_t stride, int x0, int y0, int x1,
                                                    int y1, bool straight, double &u, double &v, double du, double dv,
                                                    int count, std::uint8_t *out) {
    // Inside: x0 <= ix <= x1 - 2 (ix + 1 < x1), likewise iy.
    const __m256i lowX = _mm256_set1_epi32(x0), highX = _mm256_set1_epi32(x1 - 2);
    const __m256i lowY = _mm256_set1_epi32(y0), highY = _mm256_set1_epi32(y1 - 2);
    const __m256i rowBytes = _mm256_set1_epi32(static_cast<int>(stride));
    const auto *b00 = reinterpret_cast<const int *>(base);
    const auto *b10 = reinterpret_cast<const int *>(base + 4);
    const auto *b01 = reinterpret_cast<const int *>(base + stride);
    const auto *b11 = reinterpret_cast<const int *>(base + stride + 4);
    int done = 0;
    for (; done + 8 <= count; done += 8) {
        double us[8], vs[8];
        double a = u, b = v;
        for (int j = 0; j < 8; ++j) {
            us[j] = a;
            vs[j] = b;
            a += du;
            b += dv;
        }
        __m128i ixLo, ixHi, fxLo, fxHi, iyLo, iyHi, fyLo, fyHi;
        splitFour(us, ixLo, fxLo);
        splitFour(us + 4, ixHi, fxHi);
        splitFour(vs, iyLo, fyLo);
        splitFour(vs + 4, iyHi, fyHi);
        const __m256i ix = _mm256_set_m128i(ixHi, ixLo), iy = _mm256_set_m128i(iyHi, iyLo);
        const __m256i outside = _mm256_or_si256(
            _mm256_or_si256(_mm256_cmpgt_epi32(ix, highX), _mm256_cmpgt_epi32(lowX, ix)),
            _mm256_or_si256(_mm256_cmpgt_epi32(iy, highY), _mm256_cmpgt_epi32(lowY, iy)));
        if (!_mm256_testz_si256(outside, outside)) {
            break;
        }
        u = a;
        v = b;
        const __m256i offset = _mm256_add_epi32(_mm256_mullo_epi32(iy, rowBytes), _mm256_slli_epi32(ix, 2));
        const __m256i g00 = _mm256_i32gather_epi32(b00, offset, 1);
        const __m256i g10 = _mm256_i32gather_epi32(b10, offset, 1);
        const __m256i g01 = _mm256_i32gather_epi32(b01, offset, 1);
        const __m256i g11 = _mm256_i32gather_epi32(b11, offset, 1);
        bilinearEight(g00, g10, g01, g11, _mm256_set_m128i(fxHi, fxLo), _mm256_set_m128i(fyHi, fyLo), straight,
                      out + static_cast<std::size_t>(done) * 4u);
    }
    return done;
}

// fetch()'s padded radial gradient, four pixels at a time with the same
// double arithmetic as its SSE2 loop (pixel i: q = p0 + i d). Returns how
// many were done (a multiple of four).
__attribute__((target("avx2"))) int radialFoursAvx2(const std::uint8_t *table, double pdx0, double pdy0, double du, double dv,
                                                    double cdx, double cdy, double a, int count, std::uint8_t *out) {
    const __m256d vcdx = _mm256_set1_pd(cdx), vcdy = _mm256_set1_pd(cdy), va = _mm256_set1_pd(a);
    const __m256d zero = _mm256_setzero_pd(), top = _mm256_set1_pd(1023.0), half = _mm256_set1_pd(0.5);
    const __m256d x0 = _mm256_set1_pd(pdx0), y0 = _mm256_set1_pd(pdy0), sx = _mm256_set1_pd(du), sy = _mm256_set1_pd(dv);
    const auto *words = reinterpret_cast<const int *>(table);
    int i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m256d k = _mm256_set_pd(i + 3, i + 2, i + 1, i);
        const __m256d qx = _mm256_add_pd(x0, _mm256_mul_pd(k, sx));
        const __m256d qy = _mm256_add_pd(y0, _mm256_mul_pd(k, sy));
        const __m256d b = _mm256_add_pd(_mm256_mul_pd(qx, vcdx), _mm256_mul_pd(qy, vcdy));
        const __m256d c = _mm256_add_pd(_mm256_mul_pd(qx, qx), _mm256_mul_pd(qy, qy));
        const __m256d disc = _mm256_max_pd(_mm256_sub_pd(_mm256_mul_pd(b, b), _mm256_mul_pd(va, c)), zero);
        const __m256d t = _mm256_div_pd(_mm256_sub_pd(b, _mm256_sqrt_pd(disc)), va);
        const __m256d at = _mm256_min_pd(_mm256_max_pd(_mm256_add_pd(_mm256_mul_pd(t, top), half), zero), top);
        const __m128i index = _mm256_cvttpd_epi32(at);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(out + static_cast<std::size_t>(i) * 4u),
                         _mm_i32gather_epi32(words, index, 4));
    }
    return i;
}
#endif

void blendSolidOver(std::uint8_t *d, const std::uint8_t *s, const std::uint8_t *coverage, int count) {
    std::uint32_t src;
    std::memcpy(&src, s, 4);
    const std::uint32_t srcAlpha = s[3];
    int i = 0;
#ifdef CFW_GFX_SSE2
    // Four pixels at a time, the same arithmetic in 16-bit lanes; four
    // empty ones skipped, four full ones of an opaque colour stored.
    const __m128i zero = _mm_setzero_si128();
    const __m128i src16 = _mm_unpacklo_epi8(_mm_set1_epi32(static_cast<int>(src)), zero);
    const __m128i full = _mm_set1_epi32(static_cast<int>(src));
    for (; i + 4 <= count; i += 4) {
        std::uint32_t four;
        std::memcpy(&four, coverage + i, 4);
        if (four == 0) {
            continue;
        }
        std::uint8_t *p = d + static_cast<std::size_t>(i) * 4u;
        if (four == 0xFFFFFFFFu && srcAlpha == 255) {
            _mm_storeu_si128(reinterpret_cast<__m128i *>(p), full);
            continue;
        }
        // Each coverage byte repeated over its pixel's four channels.
        __m128i c = _mm_cvtsi32_si128(static_cast<int>(four));
        c = _mm_unpacklo_epi8(c, c);
        c = _mm_unpacklo_epi16(c, c);
        const __m128i dst = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p));
        const __m128i lo = overTwo(src16, _mm_unpacklo_epi8(dst, zero), _mm_unpacklo_epi8(c, zero));
        const __m128i hi = overTwo(src16, _mm_unpackhi_epi8(dst, zero), _mm_unpackhi_epi8(c, zero));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(p), _mm_packus_epi16(lo, hi));
    }
#endif
    for (; i < count; ++i) {
        blendSolidOverPixel(d + static_cast<std::size_t>(i) * 4u, src, srcAlpha, coverage[i]);
    }
}

// One solid colour, source-over, over `count` fully covered pixels: what
// blendSolidOver does with coverage 255 (colour times 255 is the colour),
// without the coverage.
void blendSolidFull(std::uint8_t *d, const std::uint8_t *s, int count) {
    std::uint32_t src;
    std::memcpy(&src, s, 4);
    const std::uint32_t srcAlpha = s[3];
    int i = 0;
#ifdef CFW_GFX_SSE2
    const __m128i zero = _mm_setzero_si128();
    const __m128i src16 = _mm_unpacklo_epi8(_mm_set1_epi32(static_cast<int>(src)), zero);
    const __m128i keep = _mm_set1_epi16(static_cast<short>(255 - srcAlpha));
    for (; i + 4 <= count; i += 4) {
        std::uint8_t *p = d + static_cast<std::size_t>(i) * 4u;
        const __m128i dst = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p));
        const __m128i lo = _mm_add_epi16(src16, mul255x8(_mm_unpacklo_epi8(dst, zero), keep));
        const __m128i hi = _mm_add_epi16(src16, mul255x8(_mm_unpackhi_epi8(dst, zero), keep));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(p), _mm_packus_epi16(lo, hi));
    }
#endif
    for (; i < count; ++i) {
        blendSolidOverPixel(d + static_cast<std::size_t>(i) * 4u, src, srcAlpha, 255);
    }
}

// A glyph mask (or any coverage block) of one solid colour, source-over,
// straight into the target: the text case, row by row without a call
// through the blend table.
void blendMaskOver(std::uint8_t *target, std::size_t stride, const std::uint8_t *s, const std::uint8_t *mask,
                   std::ptrdiff_t maskStride, int width, int height) {
    for (int y = 0; y < height; ++y, target += stride, mask += maskStride) {
        blendSolidOver(target, s, mask, width);
    }
}

// `step` is 4 for a row of source pixels, 0 for one solid colour.
template <BlendMode M>
void blendRow(std::uint8_t *d, const std::uint8_t *s, int step, const std::uint8_t *coverage, int count) {
    if constexpr (M == BlendMode::SourceOver) {
        if (step == 0) {
            blendSolidOver(d, s, coverage, count);
            return;
        }
#ifdef CFW_GFX_SSE2
        // A row of source pixels (an image, a gradient): four at a time, the
        // same arithmetic as below. Four opaque pixels fully covered are
        // stored as they are.
        const __m128i zero = _mm_setzero_si128();
        const __m128i alpha = _mm_set1_epi32(static_cast<int>(0xFF000000u));
        int i = 0;
        for (; i + 4 <= count; i += 4) {
            std::uint32_t four;
            std::memcpy(&four, coverage + i, 4);
            if (four == 0) {
                continue;
            }
            std::uint8_t *p = d + static_cast<std::size_t>(i) * 4u;
            const __m128i src = _mm_loadu_si128(reinterpret_cast<const __m128i *>(s + static_cast<std::size_t>(i) * 4u));
            if (four == 0xFFFFFFFFu && _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_and_si128(src, alpha), alpha)) == 0xFFFF) {
                _mm_storeu_si128(reinterpret_cast<__m128i *>(p), src);
                continue;
            }
            __m128i c = _mm_cvtsi32_si128(static_cast<int>(four));
            c = _mm_unpacklo_epi8(c, c);
            c = _mm_unpacklo_epi16(c, c);
            const __m128i dst = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p));
            const __m128i lo = overTwo(_mm_unpacklo_epi8(src, zero), _mm_unpacklo_epi8(dst, zero), _mm_unpacklo_epi8(c, zero));
            const __m128i hi = overTwo(_mm_unpackhi_epi8(src, zero), _mm_unpackhi_epi8(dst, zero), _mm_unpackhi_epi8(c, zero));
            _mm_storeu_si128(reinterpret_cast<__m128i *>(p), _mm_packus_epi16(lo, hi));
        }
        d += static_cast<std::size_t>(i) * 4u;
        s += static_cast<std::size_t>(i) * 4u;
        coverage += i;
        count -= i;
#endif
    }
    for (int i = 0; i < count; ++i, d += 4, s += step) {
        const std::uint32_t c = coverage[i];
        if (c == 0) {
            continue;
        }
        if constexpr (M == BlendMode::SourceOver) {
            std::uint32_t s0 = s[0];
            std::uint32_t s1 = s[1];
            std::uint32_t s2 = s[2];
            std::uint32_t sa = s[3];
            if (c != 255) {
                s0 = mul255(s0, c);
                s1 = mul255(s1, c);
                s2 = mul255(s2, c);
                sa = mul255(sa, c);
            }
            if (sa == 255) {
                d[0] = static_cast<std::uint8_t>(s0);
                d[1] = static_cast<std::uint8_t>(s1);
                d[2] = static_cast<std::uint8_t>(s2);
                d[3] = 255;
            } else {
                const std::uint32_t inv = 255u - sa;
                d[0] = toByte(s0 + mul255(d[0], inv));
                d[1] = toByte(s1 + mul255(d[1], inv));
                d[2] = toByte(s2 + mul255(d[2], inv));
                d[3] = toByte(sa + mul255(d[3], inv));
            }
        } else {
            const std::uint32_t sa = s[3];
            const std::uint32_t da = d[3];
            for (int k = 0; k < 4; ++k) {
                std::uint32_t r = op<M>(s[k], d[k], sa, da);
                if constexpr (M == BlendMode::Difference) {
                    if (k == 3) {
                        r = sa + da - mul255(sa, da);
                    }
                }
                d[k] = c == 255 ? toByte(r) : toByte(mul255(r, c) + mul255(d[k], 255u - c));
            }
        }
    }
}

using BlendFn = void (*)(std::uint8_t *, const std::uint8_t *, int, const std::uint8_t *, int);

BlendFn blendFor(BlendMode mode) noexcept {
    switch (mode) {
    case BlendMode::SourceOver: return blendRow<BlendMode::SourceOver>;
    case BlendMode::Source: return blendRow<BlendMode::Source>;
    case BlendMode::DestinationIn: return blendRow<BlendMode::DestinationIn>;
    case BlendMode::DestinationOut: return blendRow<BlendMode::DestinationOut>;
    case BlendMode::Multiply: return blendRow<BlendMode::Multiply>;
    case BlendMode::Screen: return blendRow<BlendMode::Screen>;
    case BlendMode::Plus: return blendRow<BlendMode::Plus>;
    case BlendMode::Difference: return blendRow<BlendMode::Difference>;
    }
    return blendRow<BlendMode::SourceOver>;
}

// The colour-table entry for gradient offset t. Spreading works on table
// indices, exactly as Qt's qt_gradient_pixel does: the index is
// int(t * 1023 + 0.5), and Repeat and Reflect wrap it modulo 1024 and 2048
// (so t = 1 is the last colour, not the first).
std::size_t gradientIndex(double t, GradientSpread spread) noexcept {
    if (!std::isfinite(t)) {
        return 0;
    }
    double x = t * 1023.0 + 0.5;
    if (std::abs(x) > 1e9) {
        x = std::fmod(x, 2048.0); // a whole number of periods of either spread
    }
    int i = static_cast<int>(x); // truncates towards zero, as Qt's cast does
    switch (spread) {
    case GradientSpread::Pad: i = std::clamp(i, 0, 1023); break;
    case GradientSpread::Repeat:
        i %= 1024;
        i = i < 0 ? i + 1024 : i;
        break;
    case GradientSpread::Reflect:
        i %= 2048;
        i = i < 0 ? i + 2048 : i;
        i = i >= 1024 ? 2047 - i : i;
        break;
    }
    return static_cast<std::size_t>(i);
}

int wrap(int i, int begin, int period) noexcept {
    int m = (i - begin) % period;
    if (m < 0) {
        m += period;
    }
    return begin + m;
}

// Jobs this large (pixels) are shared out between threads: below it, waking
// them costs more than it saves.
constexpr std::size_t kLargeJob = 256u * 1024u;

// Whether a shape with these device bounds may cover a large job's pixels
// inside the clip box.
bool coversMuch(const RectF &bounds, const Recti &box) noexcept {
    const auto clamped = [](float v, int lo, int hi) {
        return std::isfinite(v) ? std::clamp(static_cast<double>(v), static_cast<double>(lo), static_cast<double>(hi))
                                : static_cast<double>(lo);
    };
    const double w = clamped(bounds.right(), box.x, box.right()) - clamped(bounds.x, box.x, box.right());
    const double h = clamped(bounds.bottom(), box.y, box.bottom()) - clamped(bounds.y, box.y, box.bottom());
    return w > 0.0 && h > 0.0 && w * h >= static_cast<double>(kLargeJob);
}

// Up to four threads (this one and three workers, started on first use)
// for large paint jobs, shared by every backend. One job at a time: a
// second backend painting meanwhile does its job on its own thread.
class PaintThreads {
public:
    using Fn = void (*)(void *context, unsigned part);

    static PaintThreads &instance() {
        static PaintThreads threads;
        return threads;
    }

    // How many parts run at once.
    unsigned lanes() const noexcept { return static_cast<unsigned>(m_workers.size()) + 1u; }

    // fn(context, part) for every part in [0, parts), this thread taking
    // its share; returns once all are done. False (nothing run) when another
    // job holds the threads.
    bool run(unsigned parts, Fn fn, void *context) {
        std::unique_lock<std::mutex> busy(m_busy, std::try_to_lock);
        if (!busy.owns_lock()) {
            return false;
        }
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            m_fn = fn;
            m_context = context;
            m_parts = parts;
            m_next.store(0, std::memory_order_relaxed);
            m_finished = 0;
            ++m_generation;
        }
        m_wake.notify_all();
        work();
        std::unique_lock<std::mutex> lock(m_mutex);
        m_done.wait(lock, [&] { return m_finished == m_workers.size(); });
        return true;
    }

    PaintThreads(const PaintThreads &) = delete;
    PaintThreads &operator=(const PaintThreads &) = delete;

private:
    PaintThreads() {
        const unsigned cores = std::thread::hardware_concurrency();
        const unsigned workers = std::min(cores, 4u) > 1u ? std::min(cores, 4u) - 1u : 0u;
        for (unsigned i = 0; i < workers; ++i) {
            try {
                m_workers.emplace_back([this] { loop(); });
            } catch (...) {
                break; // fewer workers; this thread still does the rest
            }
        }
    }

    ~PaintThreads() {
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            m_stop = true;
        }
        m_wake.notify_all();
        for (std::thread &t : m_workers) {
            t.join();
        }
    }

    void work() {
        for (unsigned part; (part = m_next.fetch_add(1, std::memory_order_relaxed)) < m_parts;) {
            m_fn(m_context, part);
        }
    }

    void loop() {
        std::uint64_t seen = 0;
        std::unique_lock<std::mutex> lock(m_mutex);
        for (;;) {
            m_wake.wait(lock, [&] { return m_stop || m_generation != seen; });
            if (m_stop) {
                return;
            }
            seen = m_generation;
            lock.unlock();
            work();
            lock.lock();
            if (++m_finished == m_workers.size()) {
                m_done.notify_one();
            }
        }
    }

    std::vector<std::thread> m_workers;
    std::mutex m_busy; // held by the running job
    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::condition_variable m_done;
    Fn m_fn = nullptr;
    void *m_context = nullptr;
    unsigned m_parts = 0;
    std::atomic<unsigned> m_next{0};
    std::size_t m_finished = 0;
    std::uint64_t m_generation = 0;
    bool m_stop = false;
};

} // namespace

// What fetch() reads: a gradient or an image, mapped from device pixels.
struct RasterPaintBackend::Source {
    SourceKind kind = SourceKind::Solid;
    std::array<std::uint8_t, 4> color{};
    Transform2D inverse; // device -> gradient or image space
    bool affine = true;
    GradientSpread spread = GradientSpread::Pad;
    // Linear: t = (u - start) . d / |d|^2.
    double sx = 0, sy = 0, dx = 0, dy = 0, invLength2 = 0;
    // Linear, affine, and the same t along a row (a vertical gradient, say):
    // each product in t's x-step is exactly zero.
    bool rowConstant = false;
    // A gradient whose every colour is opaque (affine: every pixel from the
    // table): over full coverage it replaces what is there.
    bool opaque = false;
    // Radial: focal f, centre - focal cd, radius r, a = cd.cd - r^2.
    double fx = 0, fy = 0, cdx = 0, cdy = 0, a = 0;
    bool degenerate = false;
    // Image.
    const Image *image = nullptr;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0; // texels [x0, x1) x [y0, y1)
    bool tile = false;
    bool smooth = true;
    bool straight = false;
    bool tinted = false;
    std::array<std::uint32_t, 4> tint{255, 255, 255, 255};
};

RasterPaintBackend::RasterPaintBackend(Image &target) : m_target(target) {
    if (m_target.alphaMode() != AlphaMode::Premultiplied) {
        m_target.premultiply();
    }
    m_width = static_cast<int>(m_target.width());
    m_height = static_cast<int>(m_target.height());
    m_full.assign(static_cast<std::size_t>(m_width), 255);
    ensureLanes(1);
}

void RasterPaintBackend::ensureLanes(std::size_t count) {
    while (m_lanes.size() < count) {
        Lane &lane = m_lanes.emplace_back();
        lane.coverage.resize(static_cast<std::size_t>(m_width));
        lane.pixels.resize(static_cast<std::size_t>(m_width) * 4u);
    }
}

template <class Body>
void RasterPaintBackend::forRows(int y0, int y1, std::size_t pixels, Body &&body) {
    if (pixels >= kLargeJob && y1 - y0 >= 16) {
        PaintThreads &threads = PaintThreads::instance();
        const unsigned parts = threads.lanes();
        if (parts > 1) {
            ensureLanes(parts);
            struct Job {
                RasterPaintBackend *self;
                Body *body;
                int y0, rows;
                unsigned parts;
            } job{this, &body, y0, y1 - y0, parts};
            const auto band = [](void *context, unsigned part) {
                Job &j = *static_cast<Job *>(context);
                const int first = j.y0 + static_cast<int>(static_cast<long long>(j.rows) * part / j.parts);
                const int end = j.y0 + static_cast<int>(static_cast<long long>(j.rows) * (part + 1) / j.parts);
                (*j.body)(first, end, j.self->m_lanes[part]);
            };
            if (threads.run(parts, band, &job)) {
                return;
            }
        }
    }
    body(y0, y1, m_lanes[0]);
}

Vec2i RasterPaintBackend::size() const noexcept { return {m_width, m_height}; }

Recti RasterPaintBackend::clipBox() const noexcept {
    return m_clips.empty() ? Recti{0, 0, m_width, m_height} : m_clips.back().box;
}

const std::uint8_t *RasterPaintBackend::clipMask() const noexcept {
    if (m_clips.empty() || m_clips.back().mask < 0) {
        return nullptr;
    }
    return m_masks[static_cast<std::size_t>(m_clips.back().mask)].data();
}

void RasterPaintBackend::buildGradientTable(const Brush &brush) {
    const Span<const GradientStop> stops = brush.stops();
    // The same stops as last time (a background repainted): the table stands.
    if (m_gradientBuilt && std::equal(stops.begin(), stops.end(), m_gradientStops.begin(), m_gradientStops.end())) {
        return;
    }
    m_gradientStops.assign(stops.begin(), stops.end());
    m_gradientBuilt = true;
    std::size_t k = 0;
    const auto premul = [](const Color &c) {
        const float a = std::clamp(c.a, 0.0f, 1.0f);
        return std::array<float, 4>{std::clamp(c.r, 0.0f, 1.0f) * a, std::clamp(c.g, 0.0f, 1.0f) * a,
                                    std::clamp(c.b, 0.0f, 1.0f) * a, a};
    };
    for (std::size_t i = 0; i < 1024; ++i) {
        const float t = static_cast<float>(i) / 1023.0f;
        while (k < stops.size() && stops[k].offset <= t) {
            ++k;
        }
        std::array<float, 4> c{};
        if (k == 0) {
            c = premul(stops.front().color);
        } else if (k == stops.size()) {
            c = premul(stops.back().color);
        } else {
            const GradientStop &lo = stops[k - 1];
            const GradientStop &hi = stops[k];
            const float span = hi.offset - lo.offset;
            const float f = span > 0.0f ? (t - lo.offset) / span : 1.0f;
            const std::array<float, 4> p = premul(lo.color);
            const std::array<float, 4> q = premul(hi.color);
            for (int j = 0; j < 4; ++j) {
                c[static_cast<std::size_t>(j)] = p[static_cast<std::size_t>(j)] +
                                                 (q[static_cast<std::size_t>(j)] - p[static_cast<std::size_t>(j)]) * f;
            }
        }
        for (std::size_t j = 0; j < 4; ++j) {
            m_gradient[i * 4 + j] = unitToByte(c[j]);
        }
    }
    m_gradientOpaque = true;
    for (std::size_t i = 3; i < m_gradient.size(); i += 4) {
        m_gradientOpaque = m_gradientOpaque && m_gradient[i] == 255;
    }
}

bool RasterPaintBackend::makeSource(const Brush &brush, const Transform2D &brushTransform, Source &source) {
    switch (brush.kind()) {
    case Brush::Kind::None: return false;
    case Brush::Kind::Solid:
        source.kind = SourceKind::Solid;
        source.color = premultiplied(brush.color());
        break;
    case Brush::Kind::LinearGradient:
    case Brush::Kind::RadialGradient: {
        const std::optional<Transform2D> inverse = brushTransform.inverse();
        if (!inverse) {
            return false;
        }
        source.inverse = *inverse;
        source.affine = inverse->isAffine();
        source.spread = brush.spread();
        buildGradientTable(brush);
        source.opaque = m_gradientOpaque && source.affine;
        if (brush.kind() == Brush::Kind::LinearGradient) {
            source.kind = SourceKind::Linear;
            source.sx = brush.start().x;
            source.sy = brush.start().y;
            source.dx = static_cast<double>(brush.end().x) - brush.start().x;
            source.dy = static_cast<double>(brush.end().y) - brush.start().y;
            const double l2 = source.dx * source.dx + source.dy * source.dy;
            source.invLength2 = l2 > 0.0 ? 1.0 / l2 : 0.0;
            const double du = inverse->operator()(0, 0);
            const double dv = inverse->operator()(1, 0);
            source.rowConstant = source.affine && (du == 0.0 || source.dx == 0.0) && (dv == 0.0 || source.dy == 0.0);
        } else {
            source.kind = SourceKind::Radial;
            source.fx = brush.focal().x;
            source.fy = brush.focal().y;
            source.cdx = static_cast<double>(brush.center().x) - brush.focal().x;
            source.cdy = static_cast<double>(brush.center().y) - brush.focal().y;
            const double r = brush.radius();
            source.a = source.cdx * source.cdx + source.cdy * source.cdy - r * r;
            source.degenerate = !(r > 0.0);
        }
        break;
    }
    }
    return true;
}

void RasterPaintBackend::fillPath(const PainterPath &path, const Transform2D &transform, FillRule rule, const Brush &brush,
                                  const Transform2D &brushTransform, const CompositeState &state) {
    Source source;
    if (brush.isNone() || clipBox().isEmpty() || !makeSource(brush, brushTransform, source)) {
        return;
    }
    // A rectangle on whole pixels covers them fully: no rasterizer (the
    // pixels are the same).
    RectF rect;
    if (transform.isAffine() && transform(0, 1) == 0.0 && transform(1, 0) == 0.0 && path.isRect(rect)) {
        const RectF r = transform.mapRect(rect);
        const auto whole = [](float v) { return std::isfinite(v) && std::abs(v) < 1e8f && v == std::floor(v); };
        if (whole(r.x) && whole(r.y) && whole(r.right()) && whole(r.bottom())) {
            const int opacity = static_cast<int>(std::lround(std::clamp(state.opacity, 0.0f, 1.0f) * 256.0f));
            const Recti box = clipBox();
            const int x0 = std::max(static_cast<int>(r.x), box.x);
            const int x1 = std::min(static_cast<int>(r.right()), box.right());
            const int y0 = std::max(static_cast<int>(r.y), box.y);
            const int y1 = std::min(static_cast<int>(r.bottom()), box.bottom());
            if (opacity == 0 || x0 >= x1 || y0 >= y1) {
                return;
            }
            const std::size_t area = static_cast<std::size_t>(x1 - x0) * static_cast<std::size_t>(y1 - y0);
            // An opaque colour over or in place of what is there: the pixel
            // is the colour, row after row.
            if (source.kind == SourceKind::Solid && source.color[3] == 255 && opacity == 256 && clipMask() == nullptr &&
                (state.blend == BlendMode::SourceOver || state.blend == BlendMode::Source)) {
                std::uint32_t colour;
                std::memcpy(&colour, source.color.data(), 4);
                fillRows(m_target.pixels().data() + static_cast<std::size_t>(y0) * m_target.stride() +
                             static_cast<std::size_t>(x0) * 4u,
                         m_target.stride(), y1 - y0, x1 - x0, colour, largeFill(y1 - y0, x1 - x0));
                streamFence(largeFill(y1 - y0, x1 - x0));
                return;
            }
            // A translucent colour over what is there: blended row by row,
            // with no coverage to apply.
            if (source.kind == SourceKind::Solid && opacity == 256 && clipMask() == nullptr &&
                state.blend == BlendMode::SourceOver) {
                forRows(y0, y1, area, [&](int first, int end, Lane &) {
                    std::uint8_t *row = m_target.pixels().data() + static_cast<std::size_t>(first) * m_target.stride() +
                                        static_cast<std::size_t>(x0) * 4u;
                    for (int y = first; y < end; ++y, row += m_target.stride()) {
                        blendSolidFull(row, source.color.data(), x1 - x0);
                    }
                });
                return;
            }
            // A gradient with one colour per row (a top-to-bottom one): each
            // opaque row written as that colour, the rest blended.
            const bool replaces = opacity == 256 && clipMask() == nullptr &&
                                  (state.blend == BlendMode::SourceOver || state.blend == BlendMode::Source);
            if (source.rowConstant && replaces) {
                const bool large = largeFill(y1 - y0, x1 - x0); // streamed, row by row
                forRows(y0, y1, area, [&](int first, int end, Lane &lane) {
                    for (int y = first; y < end; ++y) {
                        std::uint8_t c[4];
                        fetch(source, y, x0, 1, c, lane);
                        if (c[3] == 255 || state.blend == BlendMode::Source) {
                            std::uint32_t colour;
                            std::memcpy(&colour, c, 4);
                            fillRows(m_target.pixels().data() + static_cast<std::size_t>(y) * m_target.stride() +
                                         static_cast<std::size_t>(x0) * 4u,
                                     m_target.stride(), 1, x1 - x0, colour, large);
                        } else {
                            paintSpan(source, state, opacity, y, x0, x1 - x0, m_full.data(), lane);
                        }
                    }
                    streamFence(large); // on the thread that streamed
                });
                return;
            }
            // An opaque gradient: its pixels are the result (source-over of
            // an opaque colour at full coverage is that colour), fetched
            // straight into the target.
            if (source.opaque && replaces && (source.kind == SourceKind::Linear || source.kind == SourceKind::Radial)) {
                forRows(y0, y1, area, [&](int first, int end, Lane &lane) {
                    std::uint8_t *row = m_target.pixels().data() + static_cast<std::size_t>(first) * m_target.stride() +
                                        static_cast<std::size_t>(x0) * 4u;
                    for (int y = first; y < end; ++y, row += m_target.stride()) {
                        fetch(source, y, x0, x1 - x0, row, lane);
                    }
                });
                return;
            }
            forRows(y0, y1, area, [&](int first, int end, Lane &lane) {
                for (int y = first; y < end; ++y) {
                    paintSpan(source, state, opacity, y, x0, x1 - x0, m_full.data(), lane);
                }
            });
            return;
        }
    }
    m_rasterizer.reset(m_width, m_height);
    m_rasterizer.addPath(path, transform);
    paint(source, rule, state, coversMuch(transform.mapRect(path.controlBounds()), clipBox()));
}

void RasterPaintBackend::fillMasks(Span<const MaskBlit> masks, const Brush &brush, const Transform2D &brushTransform,
                                   const CompositeState &state) {
    Source source;
    if (masks.empty() || brush.isNone() || clipBox().isEmpty() || !makeSource(brush, brushTransform, source)) {
        return;
    }
    const int opacity = static_cast<int>(std::lround(std::clamp(state.opacity, 0.0f, 1.0f) * 256.0f));
    if (opacity == 0) {
        return;
    }
    const Recti box = clipBox();
    // The common case (solid brush, no clip mask, full opacity) blends mask
    // rows straight into the target.
    const bool direct = source.kind == SourceKind::Solid && clipMask() == nullptr && opacity == 256;
    const BlendFn blend = blendFor(state.blend);
    std::uint8_t *pixels = m_target.pixels().data();
    const std::size_t stride = m_target.stride();
    if (direct && state.blend == BlendMode::SourceOver) {
        for (const MaskBlit &m : masks) {
            const Recti r = m.target.intersected(box);
            if (r.width > 0 && r.height > 0) {
                blendMaskOver(pixels + static_cast<std::size_t>(r.y) * stride + static_cast<std::size_t>(r.x) * 4u, stride,
                              source.color.data(),
                              m.pixels + static_cast<std::ptrdiff_t>(r.y - m.target.y) * m.stride + (r.x - m.target.x), m.stride,
                              r.width, r.height);
            }
        }
        return;
    }
    for (const MaskBlit &m : masks) {
        const Recti r = m.target.intersected(box);
        for (int y = r.y; y < r.bottom(); ++y) {
            const std::uint8_t *row = m.pixels + static_cast<std::ptrdiff_t>(y - m.target.y) * m.stride + (r.x - m.target.x);
            if (direct) {
                blend(pixels + static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(r.x) * 4u, source.color.data(), 0,
                      row, r.width);
            } else {
                paintSpan(source, state, opacity, y, r.x, r.width, row, m_lanes[0]);
            }
        }
    }
}

void RasterPaintBackend::drawImage(const Image &image, const RectF &source, const RectF &target,
                                   const Transform2D &transform, const ImageOptions &options,
                                   const CompositeState &state) {
    if (image.empty() || clipBox().isEmpty() || !(target.width > 0.0f) || !(target.height > 0.0f) ||
        !(source.width > 0.0f) || !(source.height > 0.0f)) {
        return;
    }
    Source s;
    s.kind = SourceKind::Image;
    s.image = &image;
    s.smooth = options.smooth;
    s.straight = image.alphaMode() != AlphaMode::Premultiplied;
    const int w = static_cast<int>(image.width());
    const int h = static_cast<int>(image.height());
    const auto finiteRect = [](const RectF &r) {
        return std::isfinite(r.x) && std::isfinite(r.y) && std::isfinite(r.right()) && std::isfinite(r.bottom());
    };
    if (!finiteRect(source) || !finiteRect(target) || !std::isfinite(options.tileSize.x) ||
        !std::isfinite(options.tileSize.y)) {
        return;
    }
    // Clamped as doubles first: a float outside int's range must not be cast.
    const auto texel = [](double v, int limit) { return static_cast<int>(std::clamp(v, 0.0, static_cast<double>(limit))); };
    s.x0 = texel(std::floor(source.x), w);
    s.y0 = texel(std::floor(source.y), h);
    s.x1 = texel(std::ceil(source.right()), w);
    s.y1 = texel(std::ceil(source.bottom()), h);
    if (s.x1 <= s.x0 || s.y1 <= s.y0) {
        return;
    }
    s.tile = options.tileSize.x > 0.0f && options.tileSize.y > 0.0f;
    // Image space -> target space.
    const double scaleX = s.tile ? options.tileSize.x / static_cast<double>(s.x1 - s.x0) : target.width / source.width;
    const double scaleY = s.tile ? options.tileSize.y / static_cast<double>(s.y1 - s.y0) : target.height / source.height;
    const double originX = s.tile ? static_cast<double>(s.x0) : static_cast<double>(source.x);
    const double originY = s.tile ? static_cast<double>(s.y0) : static_cast<double>(source.y);
    const Transform2D toTarget = Transform2D::translation(target.x, target.y) * Transform2D::scaling(scaleX, scaleY) *
                                 Transform2D::translation(-originX, -originY);
    const std::optional<Transform2D> inverse = (transform * toTarget).inverse();
    if (!inverse) {
        return;
    }
    s.inverse = *inverse;
    s.affine = inverse->isAffine();
    const Color &t = options.tint;
    if (!(t.r >= 1.0f && t.g >= 1.0f && t.b >= 1.0f && t.a >= 1.0f)) {
        const std::array<std::uint8_t, 4> p = premultiplied(t);
        s.tint = {p[0], p[1], p[2], p[3]};
        s.tinted = true;
    }
    m_scratch.clear();
    m_scratch.addRect(target);
    m_rasterizer.reset(m_width, m_height);
    m_rasterizer.addPath(m_scratch, transform);
    paint(s, FillRule::NonZero, state, coversMuch(transform.mapRect(target), clipBox()));
}

void RasterPaintBackend::fetch(const Source &s, int y, int x, int count, std::uint8_t *out, Lane &lane) const {
    // Pixel centres mapped back: incrementally for affine maps.
    const Transform2D &m = s.inverse;
    const double px = x + 0.5;
    const double py = y + 0.5;
    double u = m(0, 0) * px + m(0, 1) * py + m(0, 2);
    double v = m(1, 0) * px + m(1, 1) * py + m(1, 2);
    double w = m(2, 0) * px + m(2, 1) * py + m(2, 2);
    const double du = m(0, 0);
    const double dv = m(1, 0);
    const double dw = m(2, 0);
    if (s.kind == SourceKind::Image && s.affine && dv == 0.0 && !s.tile) {
        fetchImageRow(s, u, v, du, count, out, lane);
        return;
    }
    // A linear gradient, padded: the table index steps evenly along the row.
    // (Repeat and reflect, rare, take the general loop.)
    if (s.affine && s.kind == SourceKind::Linear && s.spread == GradientSpread::Pad) {
        const double t0 = ((u - s.sx) * s.dx + (v - s.sy) * s.dy) * s.invLength2;
        const double dt = (du * s.dx + dv * s.dy) * s.invLength2;
        const double x0 = t0 * 1023.0 + 0.5;
        const double step = dt * 1023.0;
        const double last = x0 + step * count;
        if (std::isfinite(x0) && std::isfinite(step) && std::abs(x0) < 1e9 && std::abs(last) < 1e9) {
            const std::uint8_t *table = m_gradient.data();
            int i = 0;
#ifdef CFW_GFX_SSE2
            // Two at a time: the same products and sums; max/min then
            // truncation is the clamp below.
            const __m128d x0v = _mm_set1_pd(x0), stepv = _mm_set1_pd(step), lowest = _mm_setzero_pd(),
                          highest = _mm_set1_pd(1023.0);
            for (; i + 2 <= count; i += 2) {
                const __m128d at = _mm_add_pd(x0v, _mm_mul_pd(_mm_set_pd(i + 1, i), stepv));
                const __m128i k = _mm_cvttpd_epi32(_mm_min_pd(_mm_max_pd(at, lowest), highest));
                const int k0 = _mm_cvtsi128_si32(k), k1 = _mm_cvtsi128_si32(_mm_srli_si128(k, 4));
                std::memcpy(out + static_cast<std::size_t>(i) * 4u, table + static_cast<std::size_t>(k0) * 4u, 4);
                std::memcpy(out + static_cast<std::size_t>(i + 1) * 4u, table + static_cast<std::size_t>(k1) * 4u, 4);
            }
#endif
            for (; i < count; ++i) {
                const double at = x0 + step * i;
                const int k = at <= 0.0 ? 0 : at >= 1023.0 ? 1023 : static_cast<int>(at); // as gradientIndex's Pad
                std::memcpy(out + static_cast<std::size_t>(i) * 4u, table + static_cast<std::size_t>(k) * 4u, 4);
            }
            return;
        }
    }
#ifdef CFW_GFX_SSE2
    // A radial gradient, padded: the same double arithmetic, two pixels at a
    // time (the square root is the cost).
    if (s.affine && s.kind == SourceKind::Radial && s.spread == GradientSpread::Pad && !s.degenerate && s.a != 0.0) {
        const double pdx0 = u - s.fx, pdy0 = v - s.fy;
        const double lastX = pdx0 + du * count, lastY = pdy0 + dv * count;
        if (std::isfinite(pdx0) && std::isfinite(pdy0) && std::isfinite(lastX) && std::isfinite(lastY) &&
            std::abs(pdx0) < 1e7 && std::abs(pdy0) < 1e7 && std::abs(lastX) < 1e7 && std::abs(lastY) < 1e7) {
            const std::uint8_t *table = m_gradient.data();
            const __m128d cdx = _mm_set1_pd(s.cdx), cdy = _mm_set1_pd(s.cdy), a = _mm_set1_pd(s.a);
            const __m128d zero = _mm_setzero_pd(), top = _mm_set1_pd(1023.0), scale = _mm_set1_pd(1023.0),
                          half = _mm_set1_pd(0.5);
            const auto index = [&](__m128d i) {
                const __m128d qx = _mm_add_pd(_mm_set1_pd(pdx0), _mm_mul_pd(i, _mm_set1_pd(du)));
                const __m128d qy = _mm_add_pd(_mm_set1_pd(pdy0), _mm_mul_pd(i, _mm_set1_pd(dv)));
                const __m128d b = _mm_add_pd(_mm_mul_pd(qx, cdx), _mm_mul_pd(qy, cdy));
                const __m128d c = _mm_add_pd(_mm_mul_pd(qx, qx), _mm_mul_pd(qy, qy));
                const __m128d disc = _mm_max_pd(_mm_sub_pd(_mm_mul_pd(b, b), _mm_mul_pd(a, c)), zero);
                const __m128d t = _mm_div_pd(_mm_sub_pd(b, _mm_sqrt_pd(disc)), a);
                const __m128d at = _mm_min_pd(_mm_max_pd(_mm_add_pd(_mm_mul_pd(t, scale), half), zero), top);
                return _mm_cvttpd_epi32(at); // truncation, as the cast in gradientIndex
            };
            int i = 0;
#ifdef CFW_GFX_AVX2
            if (hasAvx2()) {
                i = radialFoursAvx2(table, pdx0, pdy0, du, dv, s.cdx, s.cdy, s.a, count, out);
            }
#endif
            for (; i + 2 <= count; i += 2) {
                const __m128i k = index(_mm_set_pd(i + 1, i));
                const int k0 = _mm_cvtsi128_si32(k), k1 = _mm_cvtsi128_si32(_mm_srli_si128(k, 4));
                std::memcpy(out + static_cast<std::size_t>(i) * 4u, table + static_cast<std::size_t>(k0) * 4u, 4);
                std::memcpy(out + static_cast<std::size_t>(i + 1) * 4u, table + static_cast<std::size_t>(k1) * 4u, 4);
            }
            if (i < count) {
                const int k0 = _mm_cvtsi128_si32(index(_mm_set1_pd(i)));
                std::memcpy(out + static_cast<std::size_t>(i) * 4u, table + static_cast<std::size_t>(k0) * 4u, 4);
            }
            return;
        }
    }
    // A transformed image (rotated, say), smooth: the general loop's
    // arithmetic per pixel, the sampling two pixels at a time.
    if (s.kind == SourceKind::Image && s.affine && s.smooth && !s.tinted) {
        const Image &img = *s.image;
        const std::size_t stride = img.stride();
        const std::uint8_t *base = img.pixels().data();
        const int periodX = s.x1 - s.x0;
        const int periodY = s.y1 - s.y0;
        const auto cx = [&](int i0) { return s.tile ? wrap(i0, s.x0, periodX) : std::clamp(i0, s.x0, s.x1 - 1); };
        const auto cy = [&](int i0) { return s.tile ? wrap(i0, s.y0, periodY) : std::clamp(i0, s.y0, s.y1 - 1); };
        const auto load = [&](int tx, int ty) {
            std::uint32_t t;
            std::memcpy(&t, base + static_cast<std::size_t>(ty) * stride + static_cast<std::size_t>(tx) * 4u, 4);
            return t;
        };
        std::uint32_t texels[2][4];
        std::uint32_t fxs[2], fys[2];
        std::uint8_t *dest[2];
        int n = 0;
        const auto flush = [&] {
            std::uint8_t two[8];
            bilinearTwo(texels[0], fxs[0], fys[0], texels[n - 1], fxs[n - 1], fys[n - 1], s.straight, two);
            std::memcpy(dest[0], two, 4);
            if (n == 2) {
                std::memcpy(dest[1], two + 4, 4);
            }
            n = 0;
        };
        // The row's ends finite and in range: every pixel between is too
        // (u and v step evenly), so no pixel needs the check.
        const double uEnd = u + du * count, vEnd = v + dv * count;
        const bool rowSafe = std::isfinite(u) && std::isfinite(v) && std::isfinite(uEnd) && std::isfinite(vEnd) &&
                             std::abs(u) < 1e8 && std::abs(v) < 1e8 && std::abs(uEnd) < 1e8 && std::abs(vEnd) < 1e8;
#ifdef CFW_GFX_AVX2
        // Runs of eight wholly inside, eight at a time (every texel's byte
        // offset below y1 rows: in 32 bits).
        const bool eights = rowSafe && hasAvx2() && static_cast<std::size_t>(s.y1) * stride < 0x7fffffffu;
        int stop = 0; // where the scalar loop next hands over to the eights
#endif
        for (int i = 0; i < count; ++i, u += du, v += dv) {
#ifdef CFW_GFX_AVX2
            if (eights && i >= stop) {
                if (n > 0) {
                    flush();
                }
                i += imageEightsAvx2(base, stride, s.x0, s.y0, s.x1, s.y1, s.straight, u, v, du, dv, count - i,
                                     out + static_cast<std::size_t>(i) * 4u);
                if (i >= count) {
                    break;
                }
                stop = i + 8; // a run reaching outside: these one by one
            }
#endif
            std::uint8_t *o = out + static_cast<std::size_t>(i) * 4u;
            if (!rowSafe && (!std::isfinite(u) || !std::isfinite(v) || std::abs(u) > 1e9 || std::abs(v) > 1e9)) {
                std::memset(o, 0, 4);
                continue;
            }
            const double fxd = u - 0.5;
            const double fyd = v - 0.5;
            // std::floor without the library call (exact below 1e9).
            int ix = static_cast<int>(fxd);
            ix -= fxd < static_cast<double>(ix) ? 1 : 0;
            int iy = static_cast<int>(fyd);
            iy -= fyd < static_cast<double>(iy) ? 1 : 0;
            fxs[n] = static_cast<std::uint32_t>((fxd - static_cast<double>(ix)) * 256.0);
            fys[n] = static_cast<std::uint32_t>((fyd - static_cast<double>(iy)) * 256.0);
            if (ix >= s.x0 && ix + 1 < s.x1 && iy >= s.y0 && iy + 1 < s.y1) {
                // All four inside: no clamping or wrapping (they would
                // change nothing), one address.
                const std::uint8_t *p = base + static_cast<std::size_t>(iy) * stride + static_cast<std::size_t>(ix) * 4u;
                std::memcpy(&texels[n][0], p, 4);
                std::memcpy(&texels[n][1], p + 4, 4);
                std::memcpy(&texels[n][2], p + stride, 4);
                std::memcpy(&texels[n][3], p + stride + 4, 4);
            } else {
                const int ax = cx(ix), bx = cx(ix + 1), ay = cy(iy), by = cy(iy + 1);
                texels[n][0] = load(ax, ay);
                texels[n][1] = load(bx, ay);
                texels[n][2] = load(ax, by);
                texels[n][3] = load(bx, by);
            }
            dest[n++] = o;
            if (n == 2) {
                flush();
            }
        }
        if (n > 0) {
            flush();
        }
        return;
    }
#endif

    for (int i = 0; i < count; ++i, u += du, v += dv, w += dw, out += 4) {
        double gx = u;
        double gy = v;
        if (!s.affine) {
            if (!(std::abs(w) > 1e-12)) {
                std::memset(out, 0, 4);
                continue;
            }
            gx = u / w;
            gy = v / w;
        }
        if (s.kind == SourceKind::Linear || s.kind == SourceKind::Radial) {
            double t = 0.0;
            if (s.kind == SourceKind::Linear) {
                t = ((gx - s.sx) * s.dx + (gy - s.sy) * s.dy) * s.invLength2;
            } else if (s.degenerate) {
                t = 1.0;
            } else {
                // Smallest circle (focal + t cd, radius t r) through the point.
                const double pdx = gx - s.fx;
                const double pdy = gy - s.fy;
                const double b = pdx * s.cdx + pdy * s.cdy;
                const double c = pdx * pdx + pdy * pdy;
                const double disc = std::max(b * b - s.a * c, 0.0);
                t = (b - std::sqrt(disc)) / s.a;
            }
            std::memcpy(out, m_gradient.data() + gradientIndex(t, s.spread) * 4, 4);
            continue;
        }
        // Image sampling.
        const Image &img = *s.image;
        const std::size_t stride = img.stride();
        const std::uint8_t *base = img.pixels().data();
        const int periodX = s.x1 - s.x0;
        const int periodY = s.y1 - s.y0;
        const auto clampOrWrapX = [&](int i0) {
            return s.tile ? wrap(i0, s.x0, periodX) : std::clamp(i0, s.x0, s.x1 - 1);
        };
        const auto clampOrWrapY = [&](int i0) {
            return s.tile ? wrap(i0, s.y0, periodY) : std::clamp(i0, s.y0, s.y1 - 1);
        };
        const auto texel = [&](int tx, int ty, std::uint32_t *p) {
            const std::uint8_t *q =
                base + static_cast<std::size_t>(ty) * stride + static_cast<std::size_t>(tx) * 4u;
            if (s.straight) {
                p[0] = mul255(q[0], q[3]);
                p[1] = mul255(q[1], q[3]);
                p[2] = mul255(q[2], q[3]);
            } else {
                p[0] = q[0];
                p[1] = q[1];
                p[2] = q[2];
            }
            p[3] = q[3];
        };
        if (!std::isfinite(gx) || !std::isfinite(gy) || std::abs(gx) > 1e9 || std::abs(gy) > 1e9) {
            std::memset(out, 0, 4);
            continue;
        }
        std::uint32_t r[4];
        if (!s.smooth) {
            texel(clampOrWrapX(static_cast<int>(std::floor(gx))), clampOrWrapY(static_cast<int>(std::floor(gy))), r);
        } else {
            const double fxd = gx - 0.5;
            const double fyd = gy - 0.5;
            const double flx = std::floor(fxd);
            const double fly = std::floor(fyd);
            const auto fx = static_cast<std::uint32_t>((fxd - flx) * 256.0);
            const auto fy = static_cast<std::uint32_t>((fyd - fly) * 256.0);
            const int ix = static_cast<int>(flx);
            const int iy = static_cast<int>(fly);
            const int ax = clampOrWrapX(ix);
            const int bx = clampOrWrapX(ix + 1);
            const int ay = clampOrWrapY(iy);
            const int by = clampOrWrapY(iy + 1);
            std::uint32_t p00[4], p10[4], p01[4], p11[4];
            texel(ax, ay, p00);
            texel(bx, ay, p10);
            texel(ax, by, p01);
            texel(bx, by, p11);
            for (int k = 0; k < 4; ++k) {
                const std::uint32_t top = p00[k] * (256u - fx) + p10[k] * fx;
                const std::uint32_t bottom = p01[k] * (256u - fx) + p11[k] * fx;
                r[k] = (top * (256u - fy) + bottom * fy + 32768u) >> 16;
            }
        }
        if (s.tinted) {
            for (int k = 0; k < 4; ++k) {
                r[k] = mul255(r[k], s.tint[static_cast<std::size_t>(k)]);
            }
        }
        for (int k = 0; k < 4; ++k) {
            out[k] = toByte(r[k]);
        }
    }
}

void RasterPaintBackend::fetchImageRow(const Source &s, double u, double v, double du, int count,
                                       std::uint8_t *out, Lane &lane) const {
    // The arithmetic of fetch()'s image case, with the row work hoisted.
    const Image &img = *s.image;
    const std::size_t stride = img.stride();
    const std::uint8_t *base = img.pixels().data();
    if (!std::isfinite(v) || std::abs(v) > 1e9) {
        std::memset(out, 0, static_cast<std::size_t>(count) * 4u);
        return;
    }
    std::uint32_t fy = 0;
    const std::uint8_t *rowA = nullptr;
    const std::uint8_t *rowB = nullptr;
    if (s.smooth) {
        const double fyd = v - 0.5;
        const double fly = std::floor(fyd);
        fy = static_cast<std::uint32_t>((fyd - fly) * 256.0);
        const int iy = static_cast<int>(fly);
        rowA = base + static_cast<std::size_t>(std::clamp(iy, s.y0, s.y1 - 1)) * stride;
        rowB = base + static_cast<std::size_t>(std::clamp(iy + 1, s.y0, s.y1 - 1)) * stride;
    } else {
        rowA = base + static_cast<std::size_t>(std::clamp(static_cast<int>(std::floor(v)), s.y0, s.y1 - 1)) * stride;
    }
    const auto texel = [&](const std::uint8_t *row, int tx, std::uint32_t *p) {
        const std::uint8_t *q = row + static_cast<std::size_t>(tx) * 4u;
        if (s.straight) {
            p[0] = mul255(q[0], q[3]);
            p[1] = mul255(q[1], q[3]);
            p[2] = mul255(q[2], q[3]);
        } else {
            p[0] = q[0];
            p[1] = q[1];
            p[2] = q[2];
        }
        p[3] = q[3];
    };
    // The columns, worked out once for every row that starts at the same u.
    const std::array<int, 3> key{s.x0, s.x1, s.smooth ? 1 : 0};
    if (lane.columnCount != count || lane.columnU != u || lane.columnStep != du || lane.columnKey != key) {
        lane.columnA.resize(static_cast<std::size_t>(count));
        lane.columnB.resize(static_cast<std::size_t>(count));
        lane.columnWeight.resize(static_cast<std::size_t>(count));
        double gx = u;
        for (int i = 0; i < count; ++i, gx += du) {
            const std::size_t k = static_cast<std::size_t>(i);
            if (!std::isfinite(gx) || std::abs(gx) > 1e9) {
                lane.columnA[k] = -1;
                continue;
            }
            if (!s.smooth) {
                lane.columnA[k] = std::clamp(static_cast<int>(std::floor(gx)), s.x0, s.x1 - 1);
                continue;
            }
            const double fxd = gx - 0.5;
            const double flx = std::floor(fxd);
            lane.columnWeight[k] = static_cast<std::uint32_t>((fxd - flx) * 256.0);
            const int ix = static_cast<int>(flx);
            lane.columnA[k] = std::clamp(ix, s.x0, s.x1 - 1);
            lane.columnB[k] = std::clamp(ix + 1, s.x0, s.x1 - 1);
        }
        lane.columnCount = count;
        lane.columnU = u;
        lane.columnStep = du;
        lane.columnKey = key;
    }
    int first = 0;
#ifdef CFW_GFX_AVX2
    if (s.smooth && !s.tinted && hasAvx2()) {
        first = imageRowEightsAvx2(rowA, rowB, lane.columnA.data(), lane.columnB.data(), lane.columnWeight.data(), fy,
                                   s.straight, count, out);
    }
#endif
#ifdef CFW_GFX_SSE2
    if (s.smooth && !s.tinted) {
        for (; first + 2 <= count; first += 2) {
            const std::size_t k = static_cast<std::size_t>(first);
            const int a0 = lane.columnA[k], a1 = lane.columnA[k + 1];
            if (a0 < 0 || a1 < 0) {
                break; // the scalar loop takes it from here
            }
            const int b0 = lane.columnB[k], b1 = lane.columnB[k + 1];
            std::uint32_t ta[4], tb[4];
            std::memcpy(&ta[0], rowA + static_cast<std::size_t>(a0) * 4u, 4);
            std::memcpy(&ta[1], rowA + static_cast<std::size_t>(b0) * 4u, 4);
            std::memcpy(&ta[2], rowB + static_cast<std::size_t>(a0) * 4u, 4);
            std::memcpy(&ta[3], rowB + static_cast<std::size_t>(b0) * 4u, 4);
            std::memcpy(&tb[0], rowA + static_cast<std::size_t>(a1) * 4u, 4);
            std::memcpy(&tb[1], rowA + static_cast<std::size_t>(b1) * 4u, 4);
            std::memcpy(&tb[2], rowB + static_cast<std::size_t>(a1) * 4u, 4);
            std::memcpy(&tb[3], rowB + static_cast<std::size_t>(b1) * 4u, 4);
            bilinearTwo(ta, lane.columnWeight[k], fy, tb, lane.columnWeight[k + 1], fy, s.straight, out + k * 4u);
        }
    }
#endif
    out += static_cast<std::size_t>(first) * 4u;
    for (int i = first; i < count; ++i, out += 4) {
        const std::size_t k = static_cast<std::size_t>(i);
        const int ax = lane.columnA[k];
        if (ax < 0) {
            std::memset(out, 0, 4);
            continue;
        }
        std::uint32_t r[4];
        if (!s.smooth) {
            texel(rowA, ax, r);
        } else {
            const std::uint32_t fx = lane.columnWeight[k];
            const int bx = lane.columnB[k];
            std::uint32_t p00[4], p10[4], p01[4], p11[4];
            texel(rowA, ax, p00);
            texel(rowA, bx, p10);
            texel(rowB, ax, p01);
            texel(rowB, bx, p11);
            for (int j = 0; j < 4; ++j) {
                const std::uint32_t top = p00[j] * (256u - fx) + p10[j] * fx;
                const std::uint32_t bottom = p01[j] * (256u - fx) + p11[j] * fx;
                r[j] = (top * (256u - fy) + bottom * fy + 32768u) >> 16;
            }
        }
        if (s.tinted) {
            for (int j = 0; j < 4; ++j) {
                r[j] = mul255(r[j], s.tint[static_cast<std::size_t>(j)]);
            }
        }
        for (int j = 0; j < 4; ++j) {
            out[j] = toByte(r[j]);
        }
    }
}

void RasterPaintBackend::paint(const Source &source, FillRule rule, const CompositeState &state, bool large) {
    const int opacity = static_cast<int>(std::lround(std::clamp(state.opacity, 0.0f, 1.0f) * 256.0f));
    if (opacity == 0) {
        return;
    }
    const Recti box = clipBox();
    // A solid colour is blended faster than its spans would be copied.
    if (!large || source.kind == SourceKind::Solid || PaintThreads::instance().lanes() < 2) {
        m_rasterizer.sweep(rule, [&](int y, int x, Span<const std::uint8_t> coverage) {
            if (y < box.y || y >= box.bottom()) {
                return;
            }
            const int begin = std::max(x, box.x);
            const int end = std::min(x + static_cast<int>(coverage.size()), box.right());
            if (begin < end) {
                paintSpan(source, state, opacity, y, begin, end - begin, coverage.data() + (begin - x), m_lanes[0]);
            }
        });
        return;
    }
    // A large shape: its spans kept, then painted in bands of rows on
    // several threads (spans come row by row, top down).
    m_spans.clear();
    m_spanCoverage.clear();
    m_rasterizer.sweep(rule, [&](int y, int x, Span<const std::uint8_t> coverage) {
        if (y < box.y || y >= box.bottom()) {
            return;
        }
        const int begin = std::max(x, box.x);
        const int end = std::min(x + static_cast<int>(coverage.size()), box.right());
        if (begin < end) {
            m_spans.push_back({y, begin, end - begin, m_spanCoverage.size()});
            m_spanCoverage.insert(m_spanCoverage.end(), coverage.data() + (begin - x), coverage.data() + (end - x));
        }
    });
    if (m_spans.empty()) {
        return;
    }
    const auto paintSpans = [&](std::size_t from, std::size_t to, Lane &lane) {
        for (std::size_t i = from; i < to; ++i) {
            const SpanRecord &r = m_spans[i];
            paintSpan(source, state, opacity, r.y, r.x, r.count, m_spanCoverage.data() + r.offset, lane);
        }
    };
    const bool ordered = std::is_sorted(m_spans.begin(), m_spans.end(),
                                        [](const SpanRecord &a, const SpanRecord &b) { return a.y < b.y; });
    if (!ordered) {
        paintSpans(0, m_spans.size(), m_lanes[0]);
        return;
    }
    // Bands of rows, each its spans (a row's spans never split, so no two
    // threads write one pixel).
    const int top = m_spans.front().y;
    const int bottom = m_spans.back().y + 1;
    forRows(top, bottom, m_spanCoverage.size(), [&](int first, int end, Lane &lane) {
        const auto at = [&](int y) {
            return static_cast<std::size_t>(
                std::lower_bound(m_spans.begin(), m_spans.end(), y,
                                 [](const SpanRecord &r, int row) { return r.y < row; }) -
                m_spans.begin());
        };
        paintSpans(at(first), at(end), lane);
    });
}

// Composites `count` pixels of row y from x with the given coverage (inside
// the clip box): clip mask and opacity applied, then the source blended.
void RasterPaintBackend::paintSpan(const Source &source, const CompositeState &state, int opacity, int y, int begin, int count,
                                   const std::uint8_t *c, Lane &lane) {
    const std::uint8_t *mask = clipMask();
    const BlendFn blend = blendFor(state.blend);
    if (mask != nullptr || opacity != 256) {
        const std::uint8_t *m = mask != nullptr ? mask + static_cast<std::size_t>(y) * static_cast<std::size_t>(m_width) +
                                                      static_cast<std::size_t>(begin)
                                                : nullptr;
        for (int i = 0; i < count; ++i) {
            std::uint32_t v = c[i];
            if (m != nullptr) {
                v = mul255(v, m[i]);
            }
            lane.coverage[static_cast<std::size_t>(i)] =
                static_cast<std::uint8_t>((v * static_cast<std::uint32_t>(opacity)) >> 8);
        }
        c = lane.coverage.data();
    }
    std::uint8_t *d = m_target.pixels().data() + static_cast<std::size_t>(y) * m_target.stride() + static_cast<std::size_t>(begin) * 4u;
    if (source.kind == SourceKind::Solid) {
        blend(d, source.color.data(), 0, c, count);
    } else if (source.rowConstant) {
        // One colour for the whole span: blended as a solid colour.
        std::uint8_t colour[4];
        fetch(source, y, begin, 1, colour, lane);
        blend(d, colour, 0, c, count);
    } else {
        fetch(source, y, begin, count, lane.pixels.data(), lane);
        blend(d, lane.pixels.data(), 4, c, count);
    }
}

bool RasterPaintBackend::readBack(const Recti &area, Image &out) const {
    const Recti r = area.intersected({0, 0, m_width, m_height});
    if (r.isEmpty()) {
        return false;
    }
    auto created = Image::create(static_cast<std::uint32_t>(r.width), static_cast<std::uint32_t>(r.height),
                                 AlphaMode::Premultiplied);
    if (!created) {
        return false;
    }
    out = std::move(created).value();
    const std::size_t row = static_cast<std::size_t>(r.width) * 4u;
    for (int y = 0; y < r.height; ++y) {
        std::memcpy(out.pixels().data() + static_cast<std::size_t>(y) * out.stride(),
                    m_target.pixels().data() + static_cast<std::size_t>(r.y + y) * m_target.stride() +
                        static_cast<std::size_t>(r.x) * 4u,
                    row);
    }
    return true;
}

void RasterPaintBackend::pushClipRect(const RectF &rect, const Transform2D &transform) {
    if (transform.isAffine() && transform(0, 1) == 0.0 && transform(1, 0) == 0.0) {
        // Axis-aligned: whole pixels, each edge rounded to the nearest pixel
        // boundary (Qt does the same, anti-aliasing or not).
        const RectF r = transform.mapRect(rect);
        const auto edge = [](float v) {
            return static_cast<int>(std::clamp(std::floor(static_cast<double>(v) + 0.5), -1e9, 1e9));
        };
        Recti box{};
        if (std::isfinite(r.x) && std::isfinite(r.y) && std::isfinite(r.right()) && std::isfinite(r.bottom())) {
            const int left = edge(r.x);
            const int top = edge(r.y);
            box = Recti{left, top, edge(r.right()) - left, edge(r.bottom()) - top}.intersected(clipBox());
        } // a clip rectangle with non-finite edges clips everything
        const int mask = m_clips.empty() ? -1 : m_clips.back().mask;
        m_clips.push_back({box, mask});
        return;
    }
    m_scratch.clear();
    m_scratch.addRect(rect);
    pushClipPath(m_scratch, transform, FillRule::NonZero);
}

void RasterPaintBackend::pushClipPath(const PainterPath &path, const Transform2D &transform, FillRule rule) {
    const Recti outer = clipBox();
    const std::uint8_t *previous = clipMask();
    const int slot = m_clips.empty() || m_clips.back().mask < 0 ? 0 : m_clips.back().mask + 1;
    if (m_masks.size() <= static_cast<std::size_t>(slot)) {
        m_masks.resize(static_cast<std::size_t>(slot) + 1);
    }
    std::vector<std::uint8_t> &mask = m_masks[static_cast<std::size_t>(slot)];
    mask.resize(static_cast<std::size_t>(m_width) * static_cast<std::size_t>(m_height));
    for (int y = outer.y; y < outer.bottom(); ++y) {
        std::memset(mask.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(m_width) +
                        static_cast<std::size_t>(outer.x),
                    0, static_cast<std::size_t>(outer.width));
    }
    Recti covered{};
    if (!outer.isEmpty()) {
        m_rasterizer.reset(m_width, m_height);
        m_rasterizer.addPath(path, transform);
        int minX = outer.right();
        int maxX = outer.x;
        int minY = outer.bottom();
        int maxY = outer.y;
        m_rasterizer.sweep(rule, [&](int y, int x, Span<const std::uint8_t> coverage) {
            if (y < outer.y || y >= outer.bottom()) {
                return;
            }
            const int begin = std::max(x, outer.x);
            const int end = std::min(x + static_cast<int>(coverage.size()), outer.right());
            const std::size_t row = static_cast<std::size_t>(y) * static_cast<std::size_t>(m_width);
            for (int i = begin; i < end; ++i) {
                std::uint32_t v = coverage[static_cast<std::size_t>(i - x)];
                if (previous != nullptr) {
                    v = mul255(v, previous[row + static_cast<std::size_t>(i)]);
                }
                if (v != 0) {
                    mask[row + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v);
                    minX = std::min(minX, i);
                    maxX = std::max(maxX, i + 1);
                    minY = std::min(minY, y);
                    maxY = std::max(maxY, y + 1);
                }
            }
        });
        if (minX < maxX && minY < maxY) {
            covered = Recti{minX, minY, maxX - minX, maxY - minY};
        }
    }
    m_clips.push_back({covered, slot});
}

void RasterPaintBackend::popClip() {
    if (!m_clips.empty()) {
        m_clips.pop_back();
    }
}

} // namespace cfw
