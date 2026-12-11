#include "cfw/image/Resize.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <new>
#include <numbers>
#include <vector>

namespace cfw {

namespace {

// For each output coordinate, the source indices and weights to combine.
struct Contributions {
    std::vector<std::uint32_t> start; // first source index per output
    std::vector<std::uint32_t> count;
    std::vector<std::uint32_t> offset; // into weights
    std::vector<float> weights;
};

double sinc(double x) noexcept {
    if (std::abs(x) < 1e-8) {
        return 1.0;
    }
    x *= std::numbers::pi;
    return std::sin(x) / x;
}

Contributions contributions(std::uint32_t srcSize, std::uint32_t dstSize, ResizeFilter filter) {
    Contributions c;
    c.start.resize(dstSize);
    c.count.resize(dstSize);
    c.offset.resize(dstSize);
    const double scale = static_cast<double>(srcSize) / dstSize;
    const double stretch = std::max(scale, 1.0); // widen the kernel when shrinking
    const double radius = filter == ResizeFilter::Lanczos3 ? 3.0 : 1.0;
    std::vector<double> w;
    for (std::uint32_t x = 0; x < dstSize; ++x) {
        w.clear();
        std::int64_t first = 0;
        if (filter == ResizeFilter::Box) {
            // Exact overlap of each source pixel [i, i+1) with [x, x+1) * scale.
            const double lo = x * scale;
            const double hi = (x + 1) * scale;
            first = static_cast<std::int64_t>(std::floor(lo));
            const auto last = std::min<std::int64_t>(static_cast<std::int64_t>(std::ceil(hi)) - 1, srcSize - 1);
            for (std::int64_t i = first; i <= last; ++i) {
                w.push_back(std::min(hi, static_cast<double>(i + 1)) - std::max(lo, static_cast<double>(i)));
            }
        } else {
            const double center = (x + 0.5) * scale - 0.5;
            const double support = radius * stretch;
            first = static_cast<std::int64_t>(std::ceil(center - support));
            const auto last = static_cast<std::int64_t>(std::floor(center + support));
            // Taps beyond an edge fold onto the edge pixel (clamp to edge).
            std::vector<double> folded(static_cast<std::size_t>(last - first + 1), 0.0);
            for (std::int64_t i = first; i <= last; ++i) {
                const double t = (static_cast<double>(i) - center) / stretch;
                double k = 0;
                if (filter == ResizeFilter::Bilinear) {
                    k = std::max(0.0, 1.0 - std::abs(t));
                } else if (std::abs(t) < 3.0) {
                    k = sinc(t) * sinc(t / 3.0);
                }
                folded[static_cast<std::size_t>(i - first)] = k;
            }
            const std::int64_t lo = std::max<std::int64_t>(first, 0);
            const std::int64_t hi = std::min<std::int64_t>(last, srcSize - 1);
            w.assign(static_cast<std::size_t>(hi - lo + 1), 0.0);
            for (std::int64_t i = first; i <= last; ++i) {
                const std::int64_t target = std::clamp<std::int64_t>(i, lo, hi);
                w[static_cast<std::size_t>(target - lo)] += folded[static_cast<std::size_t>(i - first)];
            }
            first = lo;
        }
        double sum = 0;
        for (const double v : w) {
            sum += v;
        }
        c.start[x] = static_cast<std::uint32_t>(first);
        c.count[x] = static_cast<std::uint32_t>(w.size());
        c.offset[x] = static_cast<std::uint32_t>(c.weights.size());
        for (const double v : w) {
            c.weights.push_back(static_cast<float>(sum != 0 ? v / sum : 0));
        }
    }
    return c;
}

// Filters `count` lines of `len` pixels. src/dst are premultiplied float
// RGBA; `srcStep`/`dstStep` are the distances between neighbouring pixels
// along the filtered axis, `srcLine`/`dstLine` between lines.
void filterAxis(const float *src, std::size_t srcStep, std::size_t srcLine, float *dst, std::size_t dstStep,
                std::size_t dstLine, std::size_t lines, const Contributions &c) {
    for (std::size_t line = 0; line < lines; ++line) {
        const float *in = src + line * srcLine;
        float *out = dst + line * dstLine;
        for (std::size_t x = 0; x < c.start.size(); ++x) {
            float acc[4] = {0, 0, 0, 0};
            const float *w = c.weights.data() + c.offset[x];
            const float *p = in + std::size_t{c.start[x]} * srcStep;
            for (std::uint32_t k = 0; k < c.count[x]; ++k, p += srcStep) {
                acc[0] += w[k] * p[0];
                acc[1] += w[k] * p[1];
                acc[2] += w[k] * p[2];
                acc[3] += w[k] * p[3];
            }
            float *o = out + x * dstStep;
            o[0] = acc[0];
            o[1] = acc[1];
            o[2] = acc[2];
            o[3] = acc[3];
        }
    }
}

// Filters whole rows at once: output row y is the weighted sum of source
// rows (the vertical pass), each of `rowFloats` floats. The same sums, in the
// same order, as filterAxis along a column, but reading memory in order.
void filterRows(const float *src, float *dst, std::size_t rowFloats, const Contributions &c) {
    for (std::size_t y = 0; y < c.start.size(); ++y) {
        float *out = dst + y * rowFloats;
        std::fill(out, out + rowFloats, 0.0f);
        const float *w = c.weights.data() + c.offset[y];
        for (std::uint32_t k = 0; k < c.count[y]; ++k) {
            const float *in = src + (std::size_t{c.start[y]} + k) * rowFloats;
            const float wk = w[k];
            for (std::size_t i = 0; i < rowFloats; ++i) {
                out[i] += wk * in[i];
            }
        }
    }
}

// lround then clamp to 0..255, without the library call or a branch (so
// loops of it vectorize): the whole part, plus one when the rest is at
// least a half (v - whole is exact in float), as lround rounds halves up.
std::uint8_t toByte(float v) noexcept {
    float c = v > 0.0f ? v : 0.0f; // NaN too
    c = c < 255.0f ? c : 255.0f;
    const auto whole = static_cast<std::int32_t>(c);
    return static_cast<std::uint8_t>(whole + (c - static_cast<float>(whole) >= 0.5f ? 1 : 0));
}

// Float results, premultiplied, into output bytes: `count` pixels.
void finishPixels(const float *result, bool straight, std::uint8_t *o, std::size_t count) {
    for (std::size_t i = 0; i < count; ++i, o += 4) {
        const float *r = result + i * 4;
        const std::uint8_t a = toByte(r[3]);
        o[3] = a;
        if (a == 0) {
            o[0] = o[1] = o[2] = 0;
            continue;
        }
        // Premultiplied colour cannot exceed its alpha.
        const float limit = straight ? 255.0f : static_cast<float>(a);
        const float f = straight ? 255.0f / std::max(r[3], 1e-6f) : 1.0f;
        for (std::size_t ch = 0; ch < 3; ++ch) {
            o[ch] = toByte(std::min(r[ch] * f, limit));
        }
    }
}

Image finish(const std::vector<float> &result, bool straight, Image &out) {
    finishPixels(result.data(), straight, out.pixels().data(), std::size_t{out.width()} * out.height());
    return std::move(out);
}

// Box, shrinking by whole factors in both axes: each output pixel is the
// exact mean of its block, in integers. Straight colour is sum(c * a) /
// sum(a); premultiplied colour sum(c) / n, kept at most the alpha. Halves
// round up, as the float path does; the float path's rounding error is
// gone, so a pixel can differ from it by one only where it rounded a tie.
// Sums fit 32 bits up to blocks of 32,000 pixels (the caller checks).
void boxWhole(const Image &source, bool straight, Image &out) {
    const std::size_t sw = source.width();
    const std::size_t width = out.width();
    const std::size_t height = out.height();
    const std::size_t kx = sw / width;
    const std::size_t ky = source.height() / height;
    const auto n = static_cast<std::uint32_t>(kx * ky);
    // Rounded division by n: a shift when n is a power of two.
    const bool pow2 = (n & (n - 1)) == 0;
    const int shift = std::countr_zero(n) + 1; // divides by 2n
    const auto byN = [&](std::uint32_t sum) -> std::uint32_t {
        return pow2 ? (2 * sum + n) >> shift : (2 * sum + n) / (2 * n);
    };
    const std::uint8_t *src = source.pixels().data();
    std::uint8_t *o = out.pixels().data();
    for (std::size_t oy = 0; oy < height; ++oy) {
        // A band of opaque rows (photos, mostly): every channel, alpha too,
        // is the plain mean of its block.
        const std::uint8_t *band = src + oy * ky * sw * 4;
        std::uint8_t opaque = kx == 2 && ky == 2 ? 0xFF : 0;
        for (std::size_t i = 3; opaque == 0xFF && i < ky * sw * 4; i += 4) {
            opaque &= band[i];
        }
        if (opaque == 0xFF) {
            // Half size, the common case: (a + b + c + d + 2) / 4 a byte,
            // which is byN() for n = 4, in a loop the compiler vectorizes.
            const std::uint8_t *a = band;
            const std::uint8_t *b = band + sw * 4;
            for (std::size_t x = 0; x < width; ++x) {
                for (std::size_t ch = 0; ch < 4; ++ch) {
                    o[x * 4 + ch] = static_cast<std::uint8_t>(
                        (a[x * 8 + ch] + a[x * 8 + 4 + ch] + b[x * 8 + ch] + b[x * 8 + 4 + ch] + 2) >> 2);
                }
            }
            o += width * 4;
            continue;
        }
        for (std::size_t ox = 0; ox < width; ++ox, o += 4) {
            std::uint32_t sumA = 0;
            std::uint32_t sum[3] = {0, 0, 0};   // sum(c)
            std::uint32_t sumCA[3] = {0, 0, 0}; // sum(c * a)
            for (std::size_t y = oy * ky; y < (oy + 1) * ky; ++y) {
                const std::uint8_t *p = src + (y * sw + ox * kx) * 4;
                for (std::size_t x = 0; x < kx; ++x, p += 4) {
                    const std::uint32_t al = p[3];
                    sumA += al;
                    for (int ch = 0; ch < 3; ++ch) {
                        sum[ch] += p[ch];
                        sumCA[ch] += p[ch] * al;
                    }
                }
            }
            const std::uint32_t alpha = byN(sumA);
            o[3] = static_cast<std::uint8_t>(alpha);
            for (int ch = 0; ch < 3; ++ch) {
                std::uint32_t v = 0;
                if (alpha == 0) {
                    v = 0; // transparent: black, as the float path
                } else if (!straight) {
                    v = std::min(byN(sum[ch]), alpha);
                } else if (sumA == 255u * n) {
                    v = byN(sum[ch]); // opaque: the plain mean
                } else {
                    v = (2 * sumCA[ch] + sumA) / (2 * sumA);
                }
                o[ch] = static_cast<std::uint8_t>(v);
            }
        }
    }
}

Result<Image> resize(const Image &source, std::uint32_t width, std::uint32_t height, ResizeFilter filter,
                     const ImageLimits &limits) {
    if (source.empty() || width == 0 || height == 0) {
        return Error(ErrorCode::InvalidArgument, "resize: empty source or zero target size");
    }
    Result<Image> created = Image::create(width, height, source.alphaMode(), limits);
    if (!created) {
        return created;
    }
    Image out = std::move(created).value();
    const std::size_t sw = source.width();
    const std::size_t sh = source.height();
    const bool straight = source.alphaMode() == AlphaMode::Straight;

    if (filter == ResizeFilter::Box && sw % width == 0 && sh % height == 0 && (sw / width) * (sh / height) <= 32000) {
        boxWhole(source, straight, out);
        return out;
    }

    // Premultiplied float source.
    const std::size_t floats = sw * sh * 4;
    if (floats > limits.maxDecodedBytes) {
        return Error(ErrorCode::LimitExceeded, "resize: working buffer would exceed the limit");
    }
    std::vector<float> in(floats);
    const std::uint8_t *px = source.pixels().data();
    for (std::size_t i = 0; i < sw * sh; ++i, px += 4) {
        const float a = px[3];
        const float f = straight ? a / 255.0f : 1.0f;
        in[i * 4 + 0] = px[0] * f;
        in[i * 4 + 1] = px[1] * f;
        in[i * 4 + 2] = px[2] * f;
        in[i * 4 + 3] = a;
    }
    const Contributions cx = contributions(static_cast<std::uint32_t>(sw), width, filter);
    const Contributions cy = contributions(static_cast<std::uint32_t>(sh), height, filter);
    std::vector<float> result(std::size_t{width} * height * 4);
    // Whichever order needs the smaller intermediate.
    if (std::size_t{width} * sh <= sw * height) {
        std::vector<float> tmp(std::size_t{width} * sh * 4);
        filterAxis(in.data(), 4, sw * 4, tmp.data(), 4, std::size_t{width} * 4, sh, cx);
        filterRows(tmp.data(), result.data(), std::size_t{width} * 4, cy);
    } else {
        std::vector<float> tmp(sw * height * 4);
        filterRows(in.data(), tmp.data(), sw * 4, cy);
        filterAxis(tmp.data(), 4, sw * 4, result.data(), 4, std::size_t{width} * 4, height, cx);
    }
    return finish(result, straight, out);
}

} // namespace

Result<Image> resizeImage(const Image &source, std::uint32_t width, std::uint32_t height, ResizeFilter filter,
                          const ImageLimits &limits) {
    try {
        return resize(source, width, height, filter, limits);
    } catch (const std::bad_alloc &) {
        return Error(ErrorCode::OutOfMemory, "resize: out of memory");
    }
}

} // namespace cfw
