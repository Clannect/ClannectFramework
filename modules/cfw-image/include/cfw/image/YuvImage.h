#pragma once

// A video frame as decoders give it: NV12 (a full-size row of brightness, Y,
// per pixel row, then half-size rows of interleaved colour, U and V, one
// pair per 2x2 pixels), BT.601 limited range as video players assume when
// a stream does not say. A third the size of RGBA, so cheaper to pipe from
// a decoder and to upload; a GPU backend converts it in its shader
// (PaintBackend::drawYuvImage), others through toImage().

#include <cstdint>
#include <vector>

#include "cfw/core/Result.h"
#include "cfw/image/Image.h"

namespace cfw {

struct YuvImage {
    std::uint32_t width = 0; // even
    std::uint32_t height = 0; // even
    std::vector<std::uint8_t> data; // width * height of Y, then width * height / 2 of UV

    // Sized for `width` x `height` (both made even, rounding down); the
    // pixels are left as they were.
    void resize(std::uint32_t w, std::uint32_t h) {
        width = w & ~1u;
        height = h & ~1u;
        data.resize(std::size_t(width) * height * 3 / 2);
    }
    [[nodiscard]] bool empty() const noexcept { return width == 0 || height == 0 || data.size() < bytes(); }
    [[nodiscard]] std::size_t bytes() const noexcept { return std::size_t(width) * height * 3 / 2; }
    [[nodiscard]] const std::uint8_t *y() const noexcept { return data.data(); }
    [[nodiscard]] const std::uint8_t *uv() const noexcept { return data.data() + std::size_t(width) * height; }
};

// The frame as opaque RGBA (premultiplied, alpha 255), into `out` (made or
// resized as needed). False when `yuv` is empty or the size is too big.
bool toImage(const YuvImage &yuv, Image &out);

// One pixel's colour (for tests and backends): BT.601 limited range.
void yuvToRgb(int y, int u, int v, std::uint8_t &r, std::uint8_t &g, std::uint8_t &b) noexcept;

} // namespace cfw
