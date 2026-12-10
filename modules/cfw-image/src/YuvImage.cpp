#include "cfw/image/YuvImage.h"

#include <algorithm>

namespace cfw {

namespace {

// BT.601 limited range, in 1/1024ths:
//   R = 1.164 (Y - 16) + 1.596 (V - 128)
//   G = 1.164 (Y - 16) - 0.392 (U - 128) - 0.813 (V - 128)
//   B = 1.164 (Y - 16) + 2.017 (U - 128)
constexpr int kY = 1192, kRv = 1634, kGu = 401, kGv = 833, kBu = 2066;

inline std::uint8_t clamp8(int v) noexcept { return static_cast<std::uint8_t>(std::clamp(v, 0, 255)); }

} // namespace

void yuvToRgb(int y, int u, int v, std::uint8_t &r, std::uint8_t &g, std::uint8_t &b) noexcept {
    const int c = (y - 16) * kY + 512;
    const int d = u - 128, e = v - 128;
    r = clamp8((c + kRv * e) >> 10);
    g = clamp8((c - kGu * d - kGv * e) >> 10);
    b = clamp8((c + kBu * d) >> 10);
}

bool toImage(const YuvImage &yuv, Image &out) {
    if (yuv.empty()) {
        return false;
    }
    if (out.width() != yuv.width || out.height() != yuv.height || out.alphaMode() != AlphaMode::Premultiplied) {
        auto made = Image::create(yuv.width, yuv.height, AlphaMode::Premultiplied);
        if (!made) {
            return false;
        }
        out = std::move(made).value();
    }
    const std::uint32_t w = yuv.width;
    for (std::uint32_t row = 0; row < yuv.height; ++row) {
        const std::uint8_t *ys = yuv.y() + std::size_t(row) * w;
        const std::uint8_t *uvs = yuv.uv() + std::size_t(row / 2) * w;
        std::uint8_t *o = out.pixels().data() + std::size_t(row) * out.stride();
        for (std::uint32_t x = 0; x < w; x += 2) {
            const int d = uvs[x] - 128, e = uvs[x + 1] - 128;
            const int rv = kRv * e, gu = kGu * d + kGv * e, bu = kBu * d;
            for (std::uint32_t k = 0; k < 2; ++k) {
                const int c = (ys[x + k] - 16) * kY + 512;
                o[0] = clamp8((c + rv) >> 10);
                o[1] = clamp8((c - gu) >> 10);
                o[2] = clamp8((c + bu) >> 10);
                o[3] = 255;
                o += 4;
            }
        }
    }
    return true;
}

} // namespace cfw
