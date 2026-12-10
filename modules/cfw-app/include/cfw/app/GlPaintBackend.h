#pragma once

// The GPU PaintBackend: paints with OpenGL 3.3 core into a framebuffer it
// owns (a texture the size of the target), which present() copies to the
// window. It draws what RasterPaintBackend draws, to within a step or two of
// each 8-bit channel: the same primitives, brushes, clips and blend modes.
//
//     GlPaintBackend gpu(gl);                 // gl: loaded GlFunctions, context current
//     gpu.resize({w, h});
//     gpu.clear({0, 0, w, h});
//     Painter painter(gpu);
//     ... paint ...
//     gpu.present();  context.swapBuffers();
//
// How each primitive is drawn: one quad over the pixels it can touch,
// coloured in the fragment shader by the brush (solid, gradient or image),
// times a coverage: exact box coverage for axis-aligned rectangles, or a
// coverage mask the CPU rasterizer computes (curves, rotated shapes, glyph
// masks) uploaded to an 8-bit atlas. Rectangle clips scissor; path clips
// add a clip-coverage texture. Blend modes use dual-source blending, and
// Difference reads a copy of what is under it.
//
// Threads: the thread whose GL context is current.

#include <array>
#include <cstdint>
#include <functional>
#include <vector>

#include "cfw/gfx/PaintBackend.h"
#include "cfw/image/Image.h"
#include "cfw/image/Rasterizer.h"
#include "cfw/platform/Gl.h"

namespace cfw {

class GlPaintBackend final : public PaintBackend {
public:
    // `gl` must stay loaded, and its context current whenever this is used.
    explicit GlPaintBackend(const GlFunctions &gl);
    ~GlPaintBackend() override;
    GlPaintBackend(const GlPaintBackend &) = delete;
    GlPaintBackend &operator=(const GlPaintBackend &) = delete;

    // Whether the shaders and framebuffer were made (false: use the CPU).
    [[nodiscard]] bool valid() const noexcept { return m_program != 0; }
    [[nodiscard]] const char *error() const noexcept { return m_error; }

    // Sizes the target (its pixels are undefined after a size change) and
    // binds it; also call before painting each frame (clips are reset).
    void resize(Vec2i pixels);
    // Sets `area` of the target to transparent.
    void clear(const Recti &area);
    // Copies the target to the window's back buffer (the caller swaps).
    void present();

    [[nodiscard]] Vec2i size() const noexcept override { return {m_width, m_height}; }
    void fillPath(const PainterPath &path, const Transform2D &transform, FillRule rule, const Brush &brush,
                  const Transform2D &brushTransform, const CompositeState &state) override;
    void drawImage(const Image &image, const RectF &source, const RectF &target, const Transform2D &transform,
                   const ImageOptions &options, const CompositeState &state) override;
    // Video frames go up as two small textures and are converted in the shader.
    void drawYuvImage(const YuvImage &image, const RectF &source, const RectF &target, const Transform2D &transform,
                      const ImageOptions &options, const CompositeState &state) override;
    [[nodiscard]] bool prefersYuv() const noexcept override { return true; }
    void fillMasks(Span<const MaskBlit> masks, const Brush &brush, const Transform2D &brushTransform,
                   const CompositeState &state) override;
    void pushClipRect(const RectF &rect, const Transform2D &transform) override;
    void pushClipPath(const PainterPath &path, const Transform2D &transform, FillRule rule) override;
    void popClip() override;
    bool readBack(const Recti &area, Image &out) const override;

    // Draw calls since resize() (for tests and the frame-time overlay).
    [[nodiscard]] std::size_t drawCalls() const noexcept { return m_draws; }

private:
    struct ClipLevel {
        Recti box;
        int mask; // index into m_masks, or -1
    };
    struct Paint; // the brush's shader parameters
    struct Vertex {
        float x, y;                 // target pixels
        float mx, my;               // atlas texel minus target pixel
        float r, g, b, a;           // a solid brush's premultiplied colour
        float bx0, by0, bx1, by1;   // the box, for box coverage
        float coverage, opacity;    // 0 box, 1 atlas; the opacity
    };

    // One program per brush class (solid, gradient, image), blend class
    // (plain, dual-source, reads the target) and clip (mask or not), made
    // when first used: each is small, so plain fills run at full speed.
    struct Program {
        GLuint id = 0;
        bool tried = false;
        std::array<GLint, 24> uniforms{};
    };
    bool build();
    // An image (RGBA, or NV12 when `yuv`) of w x h texels, put on the GPU by
    // `upload` once it is known to be drawn.
    void drawTextured(int w, int h, bool straight, bool yuv, const RectF &source, const RectF &target,
                      const Transform2D &transform, const ImageOptions &options, const CompositeState &state,
                      const std::function<void()> &upload);
    Program *program(int paintClass, int blendClass, bool clipped);
    void bindTarget();
    [[nodiscard]] Recti clipBox() const noexcept;
    [[nodiscard]] const std::uint8_t *clipMask() const noexcept;
    void uploadClip(const Recti &area);
    bool makePaint(const Brush &brush, const Transform2D &brushTransform, Paint &paint);
    // Fills `quads` (6 vertices each), covered by the mask atlas, or by
    // the box `box` when `boxCoverage`. Solid fills wait in a batch, drawn
    // in one call when the state changes (flush()).
    void submit(const Paint &paint, const CompositeState &state, std::vector<Vertex> &quads, bool boxCoverage,
                const RectF &box, const Recti &bounds);
    void flush();
    void drawVertices(const Paint &paint, BlendMode blend, const std::vector<Vertex> &vertices, const Recti &scissor);
    // Rasterizes what m_rasterizer holds over `bounds` into the atlas and
    // adds its quad.
    bool rasterizeToAtlas(FillRule rule, const Recti &bounds, std::vector<Vertex> &quads);
    bool allocate(int width, int height, int &x, int &y);
    static void addQuad(std::vector<Vertex> &quads, const Recti &r, int atlasX, int atlasY);

    const GlFunctions &m_gl;
    const char *m_error = nullptr;
    int m_width = 0;
    int m_height = 0;
    GLuint m_program = 0; // the plain solid program: valid() when made
    GLuint m_vertexShader = 0;
    std::array<Program, 18> m_programs{};
    GLuint m_vao = 0;
    GLuint m_vbo = 0;
    GLuint m_framebuffer = 0;
    GLuint m_color = 0;
    GLuint m_dstFramebuffer = 0; // a copy of the target, for Difference
    GLuint m_dstColor = 0;
    GLuint m_atlas = 0;
    int m_atlasSize = 0;
    int m_atlasX = 0, m_atlasY = 0, m_atlasRow = 0;
    GLuint m_clipTexture = 0;
    GLuint m_gradient = 0;
    GLuint m_image = 0;
    Vec2i m_imageSize{};
    GLuint m_lumaTex = 0, m_chromaTex = 0; // a video frame's planes (drawYuvImage)
    Vec2i m_yuvSize{};

    Rasterizer m_rasterizer;
    PainterPath m_scratch;
    std::vector<ClipLevel> m_clips;
    std::vector<std::vector<std::uint8_t>> m_masks;
    std::vector<std::uint8_t> m_staging;
    std::vector<Vertex> m_quads;
    std::vector<Vertex> m_batch;
    BlendMode m_batchBlend = BlendMode::SourceOver;
    std::array<std::uint8_t, 1024 * 4> m_table{};
    std::size_t m_draws = 0;
};

} // namespace cfw
