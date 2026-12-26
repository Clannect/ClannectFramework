// GlPaintBackend paints what RasterPaintBackend paints: each scene is
// painted by both and compared pixel by pixel (8-bit channels may differ
// by a few steps: the GPU computes in floats). Skips without a display or
// OpenGL.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>

#include "cfw/app/GlPaintBackend.h"
#include "cfw/gfx/Painter.h"
#include "cfw/gfx/Pen.h"
#include "cfw/gfx/RasterPaintBackend.h"
#include "cfw/platform/GlContext.h"
#include "cfw/platform/Window.h"
#include "cfw/test/Check.h"

using namespace cfw;
using cfw::test::check;

namespace {

constexpr int kW = 200, kH = 150;

Image checker(int w, int h, bool straight) {
    Image img = Image::create(std::uint32_t(w), std::uint32_t(h),
                              straight ? AlphaMode::Straight : AlphaMode::Premultiplied)
                    .value();
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            std::uint8_t *p = img.pixels().data() + std::size_t(y) * img.stride() + std::size_t(x) * 4;
            const bool on = ((x / 4) + (y / 4)) % 2 == 0;
            const std::uint8_t a = std::uint8_t(straight ? 128 + (x * 127) / std::max(1, w - 1) : 255);
            p[0] = std::uint8_t(on ? 230 : x * 255 / w);
            p[1] = std::uint8_t(on ? 40 : y * 255 / h);
            p[2] = on ? 90 : 200;
            p[3] = a;
        }
    }
    return img;
}

// Paints `scene` with both backends; checks they agree.
void compare(GlPaintBackend &gpu, const char *name, const std::function<void(Painter &)> &scene) {
    Image cpu = Image::create(kW, kH, AlphaMode::Premultiplied).value();
    std::fill(cpu.pixels().begin(), cpu.pixels().end(), std::uint8_t(0));
    {
        RasterPaintBackend raster(cpu);
        Painter painter(raster);
        scene(painter);
    }
    gpu.resize({kW, kH});
    gpu.clear({0, 0, kW, kH});
    {
        Painter painter(gpu);
        scene(painter);
    }
    Image out;
    if (!gpu.readBack({0, 0, kW, kH}, out)) {
        check(false, name);
        return;
    }
    int worst = 0;
    int off = 0;
    for (std::size_t i = 0; i < cpu.pixels().size(); ++i) {
        const int d = std::abs(int(cpu.pixels()[i]) - int(out.pixels()[i]));
        worst = std::max(worst, d);
        off += d > 4 ? 1 : 0;
    }
    // A few edge pixels may round differently; nothing may be far off.
    const bool ok = off <= kW * kH * 4 / 500 && worst <= 48;
    if (!ok || std::getenv("CFW_GPU_TEST_VERBOSE")) {
        std::printf("  %s: worst %d, %d channels off by more than 4\n", name, worst, off);
    }
    check(ok, name);
}

} // namespace

int main() {
    WindowOptions options{"GlPaintBackend test", {kW, kH}, false, false};
    auto window = Window::create(options);
    if (!window) {
        std::printf("GlPaintBackendTest: skipped (%s)\n", window.error().message().c_str());
        return cfw::test::finish("GlPaintBackendTest");
    }
    auto context = GlContext::create(*window.value());
    if (!context) {
        std::printf("GlPaintBackendTest: skipped (%s)\n", context.error().message().c_str());
        return cfw::test::finish("GlPaintBackendTest");
    }
    context.value()->makeCurrent();
    GlFunctions gl;
    if (!gl.load(*context.value())) {
        std::printf("GlPaintBackendTest: skipped (no OpenGL 3.3 functions)\n");
        return cfw::test::finish("GlPaintBackendTest");
    }
    GlPaintBackend gpu(gl);
    check(gpu.valid(), "the backend builds its shaders");
    if (!gpu.valid()) {
        std::printf("  %s\n", gpu.error() ? gpu.error() : "?");
        return cfw::test::finish("GlPaintBackendTest");
    }

    compare(gpu, "solid rectangles, whole and fractional", [](Painter &p) {
        p.fillRect({10, 10, 80, 40}, Color{0.2f, 0.6f, 0.9f, 1.0f});
        p.fillRect({30.3f, 25.6f, 100.4f, 60.2f}, Color{1.0f, 0.3f, 0.1f, 0.6f});
    });
    compare(gpu, "curves and strokes", [](Painter &p) {
        PainterPath path;
        path.addRoundedRect({20, 20, 150, 100}, 18, 18);
        path.addEllipse({60, 40, 60, 60});
        p.fillPath(path, Color{0.1f, 0.8f, 0.4f, 0.9f}, FillRule::EvenOdd);
        p.drawLine({5, 140}, {195, 7}, Pen(Brush(Color{1, 1, 1, 1}), 1.5f));
    });
    compare(gpu, "rotated and translucent", [](Painter &p) {
        p.translate(100, 75);
        p.rotate(30);
        p.setOpacity(0.7f);
        p.fillRect({-50, -25, 100, 50}, Color{0.9f, 0.9f, 0.2f, 1.0f});
    });
    const GradientStop stops[] = {{0.0f, Color{1, 0, 0, 1}}, {0.5f, Color{0, 1, 0, 0.5f}}, {1.0f, Color{0, 0, 1, 1}}};
    compare(gpu, "linear gradient, reflected", [&](Painter &p) {
        p.fillRect({0, 0, kW, kH}, Brush::linearGradient({20, 10}, {90, 60}, stops, GradientSpread::Reflect));
    });
    compare(gpu, "radial gradient with a focal point", [&](Painter &p) {
        p.fillRect({0, 0, kW, kH}, Brush::radialGradient({100, 75}, 70, {80, 60}, stops, GradientSpread::Repeat));
    });
    const Image opaque = checker(40, 30, false);
    const Image straight = checker(40, 30, true);
    compare(gpu, "images: scaled smooth, nearest, straight alpha, tinted", [&](Painter &p) {
        p.drawImage({5, 5, 90, 70}, opaque);
        ImageOptions sharp;
        sharp.smooth = false;
        p.drawImage({100.5f, 5.25f, 80, 60}, opaque, sharp);
        ImageOptions tint;
        tint.tint = Color{1.0f, 0.5f, 0.5f, 0.8f};
        p.drawImage({5, 80, 90, 65}, straight, tint);
        ImageOptions tiles;
        tiles.tileSize = {13, 11};
        p.drawImage({100, 80, 95, 65}, opaque, tiles);
    });
    compare(gpu, "rotated image", [&](Painter &p) {
        p.translate(100, 75);
        p.rotate(-20);
        p.drawImage({-60, -45, 120, 90}, opaque);
    });
    // A video frame (NV12): the GPU converts in its shader, the CPU first.
    YuvImage frame;
    frame.resize(64, 48);
    for (std::uint32_t y = 0; y < 48; ++y) {
        for (std::uint32_t x = 0; x < 64; ++x) {
            frame.data[y * 64 + x] = std::uint8_t(16 + ((x / 3 + y / 5) % 2 ? 200 : (x * 3 + y) % 219));
        }
    }
    for (std::uint32_t y = 0; y < 24; ++y) {
        for (std::uint32_t x = 0; x < 32; ++x) {
            frame.data[64 * 48 + y * 64 + x * 2] = std::uint8_t(16 + x * 7);
            frame.data[64 * 48 + y * 64 + x * 2 + 1] = std::uint8_t(240 - y * 9);
        }
    }
    compare(gpu, "video frames (YUV): scaled smooth and nearest, cropped, rotated", [&](Painter &p) {
        p.drawImage({5, 5, 120, 90}, frame);
        ImageOptions sharp;
        sharp.smooth = false;
        p.drawImage({130, 5, 64, 48}, frame, sharp);
        p.drawImage({130, 60, 60, 40}, frame, RectF{10, 8, 30, 20});
        p.save();
        p.translate(70, 120);
        p.rotate(12);
        p.setOpacity(0.7f);
        p.drawImage({-40, -20, 80, 40}, frame);
        p.restore();
    });
    compare(gpu, "rectangle and path clips", [&](Painter &p) {
        p.clipRect({20.4f, 10.6f, 150, 120});
        PainterPath round;
        round.addEllipse({30, 10, 140, 130});
        p.clipPath(round);
        p.fillRect({0, 0, kW, kH}, Brush::linearGradient({0, 0}, {kW, 0}, stops));
        p.drawImage({40, 40, 120, 80}, opaque);
    });
    compare(gpu, "glyph masks", [&](Painter &p) {
        std::vector<std::uint8_t> mask(30 * 20);
        for (int y = 0; y < 20; ++y) {
            for (int x = 0; x < 30; ++x) {
                mask[std::size_t(y * 30 + x)] = std::uint8_t((x * 9 + y * 5) % 256);
            }
        }
        std::vector<PaintBackend::MaskBlit> blits;
        for (int i = 0; i < 12; ++i) {
            blits.push_back({mask.data(), 30, Recti{5 + (i % 6) * 32, 10 + (i / 6) * 60, 30, 20}});
        }
        p.backend().fillMasks(blits, Color{0.95f, 0.95f, 1.0f, 1.0f}, {}, CompositeState{});
    });
    const BlendMode modes[] = {BlendMode::Source, BlendMode::DestinationIn, BlendMode::DestinationOut,
                               BlendMode::Multiply, BlendMode::Screen, BlendMode::Plus, BlendMode::Difference};
    const char *names[] = {"blend: source", "blend: destination in", "blend: destination out", "blend: multiply",
                           "blend: screen", "blend: plus", "blend: difference"};
    for (std::size_t i = 0; i < std::size(modes); ++i) {
        compare(gpu, names[i], [&](Painter &p) {
            p.fillRect({0, 0, kW, kH}, Brush::linearGradient({0, 0}, {kW, kH}, stops));
            p.setBlendMode(modes[i]);
            PainterPath circle;
            circle.addEllipse({40, 20, 120, 110});
            p.fillPath(circle, Color{0.8f, 0.7f, 0.2f, 0.7f});
            p.setOpacity(0.6f);
            p.drawImage({10.5f, 10.5f, 60, 45}, straight);
        });
    }
    // A 1440 x 810 video frame each paint, RGBA against YUV (upload and draw).
    {
        Image big = Image::create(1440, 810, AlphaMode::Premultiplied).value();
        YuvImage bigYuv;
        bigYuv.resize(1440, 810);
        const auto time = [&](bool asYuv) {
            Image sync;
            gpu.resize({kW, kH});
            gpu.readBack({0, 0, 1, 1}, sync);
            const auto begin = std::chrono::steady_clock::now();
            for (int i = 0; i < 30; ++i) {
                gpu.resize({kW, kH});
                Painter p(gpu);
                if (asYuv) {
                    p.drawImage({0, 0, float(kW), float(kH)}, bigYuv);
                } else {
                    p.drawImage({0, 0, float(kW), float(kH)}, big);
                }
            }
            gpu.readBack({0, 0, 1, 1}, sync);
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count() / 30.0;
        };
        const double rgba = time(false), yuvMs = time(true);
        std::printf("  a 1440x810 video frame: %.2f ms as RGBA, %.2f ms as YUV\n", rgba, yuvMs);
    }
    // Read-back sees what was painted.
    gpu.resize({kW, kH});
    gpu.clear({0, 0, kW, kH});
    {
        Painter p(gpu);
        p.fillRect({10, 20, 5, 5}, Color{1, 0, 0, 1});
    }
    Image spot;
    check(gpu.readBack({10, 20, 2, 2}, spot) && spot.pixels()[0] == 255 && spot.pixels()[3] == 255,
          "readBack reads the target's top-down rows");
    return cfw::test::finish("GlPaintBackendTest");
}
