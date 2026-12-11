#pragma once

// The CPU backend: paints into a cfw::Image with anti-aliased coverage from
// cfw::Rasterizer, in 8-bit premultiplied sRGB, the arithmetic of Qt's raster
// engine (so renderings diff closely against Qt). It is the reference the GPU
// backend is checked against, and renders headless screenshots and
// diagnostics.
//
// - Gradients: a 1024-entry colour table interpolated in premultiplied
//   colour, sampled at pixel centres.
// - Images: bilinear (or nearest) sampling of premultiplied texels, clamped
//   to the source rectangle's pixels or repeated across it; straight-alpha
//   images are premultiplied as they are read.
// - Clips: a box of whole pixels plus, once a path or a rotated rectangle is
//   involved, an 8-bit coverage mask per level (masks are reused, so steady
//   state painting allocates nothing).
//
// Threads: one thread uses a backend. Large jobs (a fill or image over
// 256k pixels or more) are split into bands of rows painted on up to four
// threads (workers started on the first such job, shared by every backend);
// each row is worked out the same way, so the pixels do not change.
// Allocates: target-sized scratch rows (one set per thread) and masks, kept
// between frames.

#include <array>
#include <cstdint>
#include <vector>

#include "cfw/gfx/PaintBackend.h"
#include "cfw/image/Rasterizer.h"

namespace cfw {

class RasterPaintBackend final : public PaintBackend {
public:
    // Paints into `target`, which must outlive the backend. A straight-alpha
    // target is premultiplied first (and stays premultiplied).
    explicit RasterPaintBackend(Image &target);

    [[nodiscard]] Vec2i size() const noexcept override;

    void fillPath(const PainterPath &path, const Transform2D &transform, FillRule rule, const Brush &brush,
                  const Transform2D &brushTransform, const CompositeState &state) override;
    void drawImage(const Image &image, const RectF &source, const RectF &target, const Transform2D &transform,
                   const ImageOptions &options, const CompositeState &state) override;
    void fillMasks(Span<const MaskBlit> masks, const Brush &brush, const Transform2D &brushTransform,
                   const CompositeState &state) override;
    void pushClipRect(const RectF &rect, const Transform2D &transform) override;
    void pushClipPath(const PainterPath &path, const Transform2D &transform, FillRule rule) override;
    void popClip() override;
    bool readBack(const Recti &area, Image &out) const override;

private:
    struct ClipLevel {
        Recti box;
        int mask; // index into m_masks, or -1: the box alone
    };
    enum class SourceKind : std::uint8_t { Solid, Linear, Radial, Image };
    struct Source;

    [[nodiscard]] Recti clipBox() const noexcept;
    [[nodiscard]] const std::uint8_t *clipMask() const noexcept;
    void buildGradientTable(const Brush &brush);
    bool makeSource(const Brush &brush, const Transform2D &brushTransform, Source &source);
    // One thread's working rows.
    struct Lane {
        std::vector<std::uint8_t> coverage; // one row
        std::vector<std::uint8_t> pixels;   // one row of source pixels
        // fetchImageRow's columns (each row of an unrotated image samples
        // the same ones): left and right texel (-1: none) and weight.
        std::vector<int> columnA;
        std::vector<int> columnB;
        std::vector<std::uint32_t> columnWeight;
        double columnU = 0.0;
        double columnStep = 0.0;
        int columnCount = -1;
        std::array<int, 3> columnKey{}; // the image's x0, x1 and smoothing
    };

    // paint(), with `large` true when the shape may cover 256k pixels or
    // more (its rows may then be shared out between threads).
    void paint(const Source &source, FillRule rule, const CompositeState &state, bool large = false);
    void paintSpan(const Source &source, const CompositeState &state, int opacity, int y, int begin, int count,
                   const std::uint8_t *coverage, Lane &lane);
    void fetch(const Source &source, int y, int x, int count, std::uint8_t *out, Lane &lane) const;
    // fetch() for an image whose rows map to image rows (no rotation or
    // shear): the row's two source rows are found once.
    void fetchImageRow(const Source &source, double u, double v, double du, int count, std::uint8_t *out,
                       Lane &lane) const;
    // body(first, end, lane) over rows [y0, y1): in bands on several threads
    // when `pixels` is large, else all on this one.
    template <class Body>
    void forRows(int y0, int y1, std::size_t pixels, Body &&body);
    void ensureLanes(std::size_t count);

    Image &m_target;
    int m_width = 0;
    int m_height = 0;
    Rasterizer m_rasterizer;
    PainterPath m_scratch; // rectangles for images and rotated clips
    std::vector<ClipLevel> m_clips;
    std::vector<std::vector<std::uint8_t>> m_masks;
    std::vector<std::uint8_t> m_full; // one row of full coverage
    std::vector<Lane> m_lanes;        // [0]: this thread's; more for bands on others
    // A large shape's spans, kept to share out: row, start, length, and
    // where its coverage starts in m_spanCoverage.
    struct SpanRecord {
        int y;
        int x;
        int count;
        std::size_t offset;
    };
    std::vector<SpanRecord> m_spans;
    std::vector<std::uint8_t> m_spanCoverage;
    std::array<std::uint8_t, 1024 * 4> m_gradient{};
    std::vector<GradientStop> m_gradientStops; // what m_gradient was built from
    bool m_gradientBuilt = false;
    bool m_gradientOpaque = false; // every entry of m_gradient has alpha 255
};

} // namespace cfw
