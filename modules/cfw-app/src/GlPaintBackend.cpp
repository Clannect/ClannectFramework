#include "cfw/app/GlPaintBackend.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace cfw {

namespace {

// Dual-source blend factors (core since OpenGL 3.3), named here so a
// system header's macros cannot collide.
constexpr GLenum kSrc1Color = 0x88F9;

constexpr const char *kVertexShader = R"(#version 330 core
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aMask;
layout(location = 2) in vec4 aColor;
layout(location = 3) in vec4 aBox;
layout(location = 4) in vec2 aCoverage;
uniform vec2 uSize;
flat out vec2 vMask;
flat out vec4 vColor;
flat out vec4 vBox;
flat out vec2 vCoverage;
void main() {
    vMask = aMask;
    vColor = aColor;
    vBox = aBox;
    vCoverage = aCoverage;
    gl_Position = vec4(aPos / uSize * 2.0 - 1.0, 0.0, 1.0);
}
)";

// Target row y is framebuffer row y (the window copy flips), so
// gl_FragCoord is the pixel centre in target pixels.
// Compiled with PAINT (0 solid, 1 gradient, 2 image), MODES (0 plain, 1
// dual-source factors, 2 reads a copy of the target) and CLIP defined.
constexpr const char *kFragmentShader = R"(
flat in vec2 vMask;
flat in vec4 vColor;        // a solid brush
flat in vec4 vBox;          // left, top, right, bottom
flat in vec2 vCoverage;     // 0 box or 1 mask atlas; opacity
#if MODES == 1
layout(location = 0, index = 0) out vec4 outColor;
layout(location = 0, index = 1) out vec4 outFactor;
#else
layout(location = 0) out vec4 outColor;
#endif
uniform sampler2D uMaskTex;
uniform sampler2D uClipTex;
uniform int uPaint;         // 0 solid, 1 linear, 2 radial, 3 image
uniform mat3 uInverse;
uniform int uAffine;
uniform sampler2D uGradient;
uniform int uSpread;        // 0 pad, 1 repeat, 2 reflect
uniform vec4 uGrad;
uniform vec2 uGrad2;
uniform sampler2D uImage;
uniform vec4 uImageRect;    // x0, y0, x1, y1 (whole texels)
uniform int uSmooth;
uniform int uTile;
uniform int uStraight;
uniform vec4 uTint;
uniform int uMode;
uniform sampler2D uDst;
uniform int uYuv;           // the image is NV12: Y in uImage (R8), UV in uChroma (RG8)
uniform sampler2D uChroma;

int wrapIndex(int i, int begin, int period) {
    int m = (i - begin) % period;
    if (m < 0) m += period;
    return begin + m;
}
int texX(int i) {
    ivec4 r = ivec4(uImageRect);
    return uTile == 1 ? wrapIndex(i, r.x, r.z - r.x) : clamp(i, r.x, r.z - 1);
}
int texY(int i) {
    ivec4 r = ivec4(uImageRect);
    return uTile == 1 ? wrapIndex(i, r.y, r.w - r.y) : clamp(i, r.y, r.w - 1);
}
vec4 texel(int x, int y) {
    ivec2 at = ivec2(texX(x), texY(y));
    if (uYuv == 1) {
        // BT.601 limited range, as YuvImage.cpp (1/1024ths).
        float c = (texelFetch(uImage, at, 0).r * 255.0 - 16.0) * 1192.0 + 512.0;
        vec2 uv = texelFetch(uChroma, at / 2, 0).rg * 255.0 - 128.0;
        vec3 rgb = floor(vec3(c + 1634.0 * uv.y, c - 401.0 * uv.x - 833.0 * uv.y, c + 2066.0 * uv.x) / 1024.0);
        return vec4(clamp(rgb, 0.0, 255.0) / 255.0, 1.0);
    }
    vec4 q = texelFetch(uImage, at, 0);
    if (uStraight == 1) q.rgb *= q.a;
    return q;
}

vec4 brush() {
#if PAINT == 0
    return vColor;
#else
    vec3 g = uInverse * vec3(gl_FragCoord.xy, 1.0);
    if (uAffine == 0) {
        if (abs(g.z) < 1e-12) return vec4(0.0);
        g.xy /= g.z;
    }
#if PAINT == 1
    {
        float t;
        if (uPaint == 1) {
            t = ((g.x - uGrad.x) * uGrad.z + (g.y - uGrad.y) * uGrad.w) * uGrad2.x;
        } else if (uGrad2.y > 0.5) {
            t = 1.0;
        } else {
            vec2 p = g.xy - uGrad.xy;
            float b = dot(p, uGrad.zw);
            float c = dot(p, p);
            t = (b - sqrt(max(b * b - uGrad2.x * c, 0.0))) / uGrad2.x;
        }
        float x = t * 1023.0 + 0.5;
        if (isnan(x) || isinf(x)) x = 0.0;
        if (abs(x) > 1e9) x = mod(x, 2048.0);
        int i = int(x);
        if (uSpread == 0) {
            i = clamp(i, 0, 1023);
        } else if (uSpread == 1) {
            i = i % 1024; if (i < 0) i += 1024;
        } else {
            i = i % 2048; if (i < 0) i += 2048;
            if (i >= 1024) i = 2047 - i;
        }
        return texelFetch(uGradient, ivec2(i, 0), 0);
    }
#else
    if (abs(g.x) > 1e9 || abs(g.y) > 1e9) return vec4(0.0);
    vec4 r;
    if (uSmooth == 0) {
        r = texel(int(floor(g.x)), int(floor(g.y)));
    } else {
        vec2 f = g.xy - 0.5;
        vec2 fl = floor(f);
        vec2 w = floor((f - fl) * 256.0) / 256.0;
        int ix = int(fl.x);
        int iy = int(fl.y);
        vec4 top = mix(texel(ix, iy), texel(ix + 1, iy), w.x);
        vec4 bottom = mix(texel(ix, iy + 1), texel(ix + 1, iy + 1), w.x);
        r = mix(top, bottom, w.y);
    }
    return r * uTint;
#endif
#endif
}

void main() {
    float c;
    if (vCoverage.x < 0.5) {
        vec2 p = gl_FragCoord.xy - 0.5;
        vec2 lo = max(p, vBox.xy);
        vec2 hi = min(p + 1.0, vBox.zw);
        vec2 span = clamp(hi - lo, 0.0, 1.0);
        c = span.x * span.y;
    } else {
        c = texelFetch(uMaskTex, ivec2(floor(gl_FragCoord.xy)) + ivec2(vMask), 0).r;
    }
#if CLIP
    c *= texelFetch(uClipTex, ivec2(gl_FragCoord.xy), 0).r;
#endif
    c *= vCoverage.y;
    // Untouched pixels stay as they are (and, for the modes that read a
    // copy of the target, are not overwritten with that copy).
    if (c <= 0.0) discard;
    vec4 s = brush();
    outColor = c * s;
#if MODES == 1
    if (uMode == 1) {
        outFactor = vec4(1.0 - c);
    } else if (uMode == 2) {
        outFactor = vec4(1.0 - c + c * s.a);
    } else if (uMode == 3) {
        outFactor = vec4(1.0 - c * s.a);
    } else if (uMode == 4) {
        outFactor = c * s + vec4(1.0 - c * s.a);
    }
#elif MODES == 2
    {
        vec4 d = texelFetch(uDst, ivec2(gl_FragCoord.xy), 0);
        vec4 r;
        if (uMode == 6) {
            r = min(s + d, vec4(1.0));
        } else {
            r.rgb = s.rgb + d.rgb - 2.0 * min(s.rgb * d.a, d.rgb * s.a);
            r.a = s.a + d.a - s.a * d.a;
        }
        outColor = mix(d, r, c);
    }
#endif
}
)";

enum Uniform {
    uSize, uMaskTex, uClipTex, uPaint, uInverse, uAffine, uGradient,
    uSpread, uGrad, uGrad2, uImage, uImageRect, uSmooth, uTile, uStraight, uTint, uMode, uDst, uYuv, uChroma, kUniformCount
};
constexpr const char *kUniformNames[] = {
    "uSize", "uMaskTex", "uClipTex", "uPaint", "uInverse",
    "uAffine", "uGradient", "uSpread", "uGrad", "uGrad2", "uImage", "uImageRect", "uSmooth", "uTile", "uStraight",
    "uTint", "uMode", "uDst", "uYuv", "uChroma"};
static_assert(sizeof kUniformNames / sizeof *kUniformNames == kUniformCount);

// Texture units.
constexpr int kUnitImage = 0, kUnitMask = 1, kUnitClip = 2, kUnitGradient = 3, kUnitDst = 4, kUnitChroma = 5;

inline std::uint32_t mul255(std::uint32_t x, std::uint32_t y) noexcept {
    const std::uint32_t t = x * y + 128u;
    return (t + (t >> 8)) >> 8;
}

inline std::uint8_t unitToByte(float v) noexcept {
    if (!(v > 0.0f)) {
        return 0;
    }
    return static_cast<std::uint8_t>(std::lround(std::min(v, 1.0f) * 255.0f));
}

// Premultiplied colour, rounded through 8 bits as the CPU backend does.
std::array<float, 4> premultiplied(const Color &c) noexcept {
    const std::array<std::uint8_t, 4> s = c.toRgba8();
    return {float(mul255(s[0], s[3])) / 255.0f, float(mul255(s[1], s[3])) / 255.0f,
            float(mul255(s[2], s[3])) / 255.0f, float(s[3]) / 255.0f};
}

GLuint compile(const GlFunctions &gl, GLenum stage, const char *source) {
    const GLuint shader = gl.CreateShader(stage);
    gl.ShaderSource(shader, 1, &source, nullptr);
    gl.CompileShader(shader);
    GLint ok = 0;
    gl.GetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        gl.DeleteShader(shader);
        return 0;
    }
    return shader;
}

GLuint makeTexture(const GlFunctions &gl, GLenum internal, GLenum format, int width, int height) {
    GLuint t = 0;
    gl.GenTextures(1, &t);
    gl.BindTexture(GL_TEXTURE_2D, t);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GLint(GL_NEAREST));
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GLint(GL_NEAREST));
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GLint(GL_CLAMP_TO_EDGE));
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GLint(GL_CLAMP_TO_EDGE));
    gl.TexImage2D(GL_TEXTURE_2D, 0, GLint(internal), width, height, 0, format, GL_UNSIGNED_BYTE, nullptr);
    return t;
}

bool axisAligned(const Transform2D &t) { return t.isAffine() && t(0, 1) == 0.0 && t(1, 0) == 0.0; }

bool finite(const RectF &r) {
    return std::isfinite(r.x) && std::isfinite(r.y) && std::isfinite(r.right()) && std::isfinite(r.bottom());
}

// Whole pixels a rectangle touches.
Recti roundOut(const RectF &r) {
    const auto lo = [](float v) { return int(std::clamp(std::floor(double(v)), -1e9, 1e9)); };
    const auto hi = [](float v) { return int(std::clamp(std::ceil(double(v)), -1e9, 1e9)); };
    const int x = lo(r.x), y = lo(r.y);
    return {x, y, hi(r.right()) - x, hi(r.bottom()) - y};
}

} // namespace

struct GlPaintBackend::Paint {
    int kind = 0; // 0 solid, 1 linear, 2 radial, 3 image
    std::array<float, 4> color{};
    std::array<float, 9> inverse{1, 0, 0, 0, 1, 0, 0, 0, 1}; // rows
    bool affine = true;
    int spread = 0;
    std::array<float, 4> grad{};
    std::array<float, 2> grad2{};
    std::array<int, 4> rect{};
    bool smooth = false, tile = false, straight = false, yuv = false;
    std::array<float, 4> tint{1, 1, 1, 1};
};

GlPaintBackend::GlPaintBackend(const GlFunctions &gl) : m_gl(gl) {
    if (!build()) {
        m_program = 0;
    }
}

GlPaintBackend::~GlPaintBackend() {
    const GLuint textures[] = {m_color, m_dstColor, m_atlas, m_clipTexture, m_gradient, m_image, m_lumaTex, m_chromaTex};
    for (GLuint t : textures) {
        if (t) {
            m_gl.DeleteTextures(1, &t);
        }
    }
    const GLuint framebuffers[] = {m_framebuffer, m_dstFramebuffer};
    for (GLuint f : framebuffers) {
        if (f) {
            m_gl.DeleteFramebuffers(1, &f);
        }
    }
    if (m_vbo) {
        m_gl.DeleteBuffers(1, &m_vbo);
    }
    if (m_vao) {
        m_gl.DeleteVertexArrays(1, &m_vao);
    }
    for (const Program &p : m_programs) {
        if (p.id) {
            m_gl.DeleteProgram(p.id);
        }
    }
    if (m_vertexShader) {
        m_gl.DeleteShader(m_vertexShader);
    }
}

GlPaintBackend::Program *GlPaintBackend::program(int paintClass, int blendClass, bool clipped) {
    Program &p = m_programs[std::size_t((paintClass * 3 + blendClass) * 2 + (clipped ? 1 : 0))];
    if (p.tried) {
        return p.id ? &p : nullptr;
    }
    p.tried = true;
    char defines[96];
    std::snprintf(defines, sizeof defines, "#version 330 core\n#define PAINT %d\n#define MODES %d\n#define CLIP %d\n",
                  paintClass, blendClass, clipped ? 1 : 0);
    const std::string source = std::string(defines) + kFragmentShader;
    const GLuint fragment = compile(m_gl, GL_FRAGMENT_SHADER, source.c_str());
    if (!fragment) {
        m_error = "paint shader did not compile";
        return nullptr;
    }
    const GLuint id = m_gl.CreateProgram();
    m_gl.AttachShader(id, m_vertexShader);
    m_gl.AttachShader(id, fragment);
    m_gl.LinkProgram(id);
    m_gl.DeleteShader(fragment);
    GLint linked = 0;
    m_gl.GetProgramiv(id, GL_LINK_STATUS, &linked);
    if (!linked) {
        m_gl.DeleteProgram(id);
        m_error = "paint shader did not link";
        return nullptr;
    }
    p.id = id;
    for (int i = 0; i < kUniformCount; ++i) {
        p.uniforms[std::size_t(i)] = m_gl.GetUniformLocation(id, kUniformNames[i]);
    }
    m_gl.UseProgram(id);
    m_gl.Uniform1i(p.uniforms[uImage], kUnitImage);
    m_gl.Uniform1i(p.uniforms[uMaskTex], kUnitMask);
    m_gl.Uniform1i(p.uniforms[uClipTex], kUnitClip);
    m_gl.Uniform1i(p.uniforms[uGradient], kUnitGradient);
    m_gl.Uniform1i(p.uniforms[uDst], kUnitDst);
    m_gl.Uniform1i(p.uniforms[uChroma], kUnitChroma);
    return &p;
}

bool GlPaintBackend::build() {
    m_vertexShader = compile(m_gl, GL_VERTEX_SHADER, kVertexShader);
    if (!m_vertexShader) {
        m_error = "paint shader did not compile";
        return false;
    }
    const Program *plain = program(0, 0, false);
    if (!plain) {
        return false;
    }
    m_program = plain->id;
    m_gl.GenVertexArrays(1, &m_vao);
    m_gl.GenBuffers(1, &m_vbo);
    m_gl.BindVertexArray(m_vao);
    m_gl.BindBuffer(GL_ARRAY_BUFFER, m_vbo);
    const GLint sizes[] = {2, 2, 4, 4, 2};
    std::size_t offset = 0;
    for (GLuint i = 0; i < 5; ++i) {
        m_gl.EnableVertexAttribArray(i);
        m_gl.VertexAttribPointer(i, sizes[i], GL_FLOAT, GL_FALSE, sizeof(Vertex),
                                 reinterpret_cast<const void *>(offset * sizeof(float)));
        offset += std::size_t(sizes[i]);
    }
    m_gl.BindVertexArray(0);
    m_gradient = makeTexture(m_gl, GL_RGBA8, GL_RGBA, 1024, 1);
    m_gl.GenFramebuffers(1, &m_framebuffer);
    m_gl.GenFramebuffers(1, &m_dstFramebuffer);
    return true;
}

void GlPaintBackend::resize(Vec2i pixels) {
    flush();
    m_clips.clear();
    m_draws = 0;
    if (!valid()) {
        return;
    }
    const int w = std::max(1, pixels.x), h = std::max(1, pixels.y);
    if (w != m_width || h != m_height) {
        m_width = w;
        m_height = h;
        const GLuint old[] = {m_color, m_dstColor, m_clipTexture};
        for (GLuint t : old) {
            if (t) {
                m_gl.DeleteTextures(1, &t);
            }
        }
        m_color = makeTexture(m_gl, GL_RGBA8, GL_RGBA, w, h);
        m_dstColor = makeTexture(m_gl, GL_RGBA8, GL_RGBA, w, h);
        m_clipTexture = makeTexture(m_gl, GL_R8, GL_RED, w, h);
        m_gl.BindFramebuffer(GL_FRAMEBUFFER, m_dstFramebuffer);
        m_gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_dstColor, 0);
        m_gl.BindFramebuffer(GL_FRAMEBUFFER, m_framebuffer);
        m_gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_color, 0);
        if (m_gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            m_error = "paint framebuffer incomplete";
        }
        const int atlas = std::max({2048, w, h});
        if (atlas > m_atlasSize) {
            if (m_atlas) {
                m_gl.DeleteTextures(1, &m_atlas);
            }
            m_atlasSize = atlas;
            m_atlas = makeTexture(m_gl, GL_R8, GL_RED, atlas, atlas);
            m_atlasX = m_atlasY = m_atlasRow = 0;
        }
        m_masks.clear();
    }
    bindTarget();
}

void GlPaintBackend::bindTarget() {
    m_gl.BindFramebuffer(GL_FRAMEBUFFER, m_framebuffer);
    m_gl.Viewport(0, 0, m_width, m_height);
}

void GlPaintBackend::clear(const Recti &area) {
    const Recti r = area.intersected({0, 0, m_width, m_height});
    if (!valid() || r.isEmpty()) {
        return;
    }
    flush();
    bindTarget();
    m_gl.Enable(GL_SCISSOR_TEST);
    m_gl.Scissor(r.x, r.y, r.width, r.height);
    m_gl.ClearColor(0, 0, 0, 0);
    m_gl.Clear(GL_COLOR_BUFFER_BIT);
    m_gl.Disable(GL_SCISSOR_TEST);
}

void GlPaintBackend::present() {
    if (!valid()) {
        return;
    }
    flush();
    m_gl.Disable(GL_SCISSOR_TEST);
    m_gl.BindFramebuffer(GL_READ_FRAMEBUFFER, m_framebuffer);
    m_gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    // Target row 0 is the top of the window: flipped into GL's bottom-up rows.
    m_gl.BlitFramebuffer(0, 0, m_width, m_height, 0, m_height, m_width, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    m_gl.BindFramebuffer(GL_FRAMEBUFFER, m_framebuffer);
}

Recti GlPaintBackend::clipBox() const noexcept {
    return m_clips.empty() ? Recti{0, 0, m_width, m_height} : m_clips.back().box;
}

const std::uint8_t *GlPaintBackend::clipMask() const noexcept {
    if (m_clips.empty() || m_clips.back().mask < 0) {
        return nullptr;
    }
    return m_masks[std::size_t(m_clips.back().mask)].data();
}

void GlPaintBackend::uploadClip(const Recti &area) {
    const std::uint8_t *mask = clipMask();
    const Recti r = area.intersected({0, 0, m_width, m_height});
    if (mask == nullptr || r.isEmpty()) {
        return;
    }
    m_gl.ActiveTexture(GL_TEXTURE0 + kUnitClip);
    m_gl.BindTexture(GL_TEXTURE_2D, m_clipTexture);
    m_gl.PixelStorei(GL_UNPACK_ALIGNMENT, 1);
    m_gl.PixelStorei(GL_UNPACK_ROW_LENGTH, m_width);
    m_gl.TexSubImage2D(GL_TEXTURE_2D, 0, r.x, r.y, r.width, r.height, GL_RED, GL_UNSIGNED_BYTE,
                       mask + std::size_t(r.y) * std::size_t(m_width) + std::size_t(r.x));
    m_gl.PixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}

bool GlPaintBackend::makePaint(const Brush &brush, const Transform2D &brushTransform, Paint &paint) {
    switch (brush.kind()) {
    case Brush::Kind::None: return false;
    case Brush::Kind::Solid:
        paint.kind = 0;
        paint.color = premultiplied(brush.color());
        return true;
    case Brush::Kind::LinearGradient:
    case Brush::Kind::RadialGradient: break;
    }
    const std::optional<Transform2D> inverse = brushTransform.inverse();
    if (!inverse) {
        return false;
    }
    for (int i = 0; i < 9; ++i) {
        paint.inverse[std::size_t(i)] = float((*inverse)(i / 3, i % 3));
    }
    paint.affine = inverse->isAffine();
    paint.spread = brush.spread() == GradientSpread::Pad ? 0 : brush.spread() == GradientSpread::Repeat ? 1 : 2;
    // The colour table, built exactly as the CPU backend builds it.
    const Span<const GradientStop> stops = brush.stops();
    const auto premul = [](const Color &c) {
        const float a = std::clamp(c.a, 0.0f, 1.0f);
        return std::array<float, 4>{std::clamp(c.r, 0.0f, 1.0f) * a, std::clamp(c.g, 0.0f, 1.0f) * a,
                                    std::clamp(c.b, 0.0f, 1.0f) * a, a};
    };
    std::size_t k = 0;
    for (std::size_t i = 0; i < 1024; ++i) {
        const float t = float(i) / 1023.0f;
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
            const std::array<float, 4> p = premul(lo.color), q = premul(hi.color);
            for (std::size_t j = 0; j < 4; ++j) {
                c[j] = p[j] + (q[j] - p[j]) * f;
            }
        }
        for (std::size_t j = 0; j < 4; ++j) {
            m_table[i * 4 + j] = unitToByte(c[j]);
        }
    }
    m_gl.ActiveTexture(GL_TEXTURE0 + kUnitGradient);
    m_gl.BindTexture(GL_TEXTURE_2D, m_gradient);
    m_gl.PixelStorei(GL_UNPACK_ALIGNMENT, 1);
    m_gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1024, 1, GL_RGBA, GL_UNSIGNED_BYTE, m_table.data());
    if (brush.kind() == Brush::Kind::LinearGradient) {
        paint.kind = 1;
        const double dx = double(brush.end().x) - brush.start().x;
        const double dy = double(brush.end().y) - brush.start().y;
        const double l2 = dx * dx + dy * dy;
        paint.grad = {brush.start().x, brush.start().y, float(dx), float(dy)};
        paint.grad2 = {l2 > 0.0 ? float(1.0 / l2) : 0.0f, 0.0f};
    } else {
        paint.kind = 2;
        const double cdx = double(brush.center().x) - brush.focal().x;
        const double cdy = double(brush.center().y) - brush.focal().y;
        const double r = brush.radius();
        paint.grad = {brush.focal().x, brush.focal().y, float(cdx), float(cdy)};
        paint.grad2 = {float(cdx * cdx + cdy * cdy - r * r), r > 0.0 ? 0.0f : 1.0f};
    }
    return true;
}

bool GlPaintBackend::allocate(int width, int height, int &x, int &y) {
    if (width > m_atlasSize || height > m_atlasSize) {
        return false;
    }
    if (m_atlasX + width > m_atlasSize) {
        m_atlasX = 0;
        m_atlasY += m_atlasRow;
        m_atlasRow = 0;
    }
    if (m_atlasY + height > m_atlasSize) {
        // Full: start over. Draws already issued keep what they read (GL
        // orders the upload after them); callers draw pending quads first.
        if (!m_quads.empty()) {
            return false;
        }
        flush();
        m_atlasX = m_atlasY = m_atlasRow = 0;
    }
    x = m_atlasX;
    y = m_atlasY;
    m_atlasX += width + 1;
    m_atlasRow = std::max(m_atlasRow, height + 1);
    return true;
}

void GlPaintBackend::addQuad(std::vector<Vertex> &quads, const Recti &r, int atlasX, int atlasY) {
    const float x0 = float(r.x), y0 = float(r.y), x1 = float(r.right()), y1 = float(r.bottom());
    const float mx = float(atlasX - r.x), my = float(atlasY - r.y);
    const Vertex v[6] = {{x0, y0, mx, my, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, {x1, y0, mx, my, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
                         {x0, y1, mx, my, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, {x1, y0, mx, my, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
                         {x1, y1, mx, my, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, {x0, y1, mx, my, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}};
    quads.insert(quads.end(), v, v + 6);
}

bool GlPaintBackend::rasterizeToAtlas(FillRule rule, const Recti &bounds, std::vector<Vertex> &quads) {
    const std::size_t w = std::size_t(bounds.width), h = std::size_t(bounds.height);
    m_staging.assign(w * h, 0);
    bool any = false;
    m_rasterizer.sweep(rule, [&](int y, int x, Span<const std::uint8_t> coverage) {
        if (y < bounds.y || y >= bounds.bottom()) {
            return;
        }
        const int begin = std::max(x, bounds.x);
        const int end = std::min(x + int(coverage.size()), bounds.right());
        if (begin < end) {
            std::memcpy(m_staging.data() + std::size_t(y - bounds.y) * w + std::size_t(begin - bounds.x),
                        coverage.data() + (begin - x), std::size_t(end - begin));
            any = true;
        }
    });
    if (!any) {
        return false;
    }
    int ax = 0, ay = 0;
    if (!allocate(bounds.width, bounds.height, ax, ay)) {
        return false;
    }
    m_gl.ActiveTexture(GL_TEXTURE0 + kUnitMask);
    m_gl.BindTexture(GL_TEXTURE_2D, m_atlas);
    m_gl.PixelStorei(GL_UNPACK_ALIGNMENT, 1);
    m_gl.TexSubImage2D(GL_TEXTURE_2D, 0, ax, ay, bounds.width, bounds.height, GL_RED, GL_UNSIGNED_BYTE,
                       m_staging.data());
    addQuad(quads, bounds, ax, ay);
    return true;
}

void GlPaintBackend::submit(const Paint &paint, const CompositeState &state, std::vector<Vertex> &quads,
                            bool boxCoverage, const RectF &box, const Recti &bounds) {
    // The CPU backend scales coverage by round(opacity * 256) / 256.
    const float opacity = float(std::lround(std::clamp(state.opacity, 0.0f, 1.0f) * 256.0f)) / 256.0f;
    const Recti clip = clipBox().intersected(bounds);
    if (quads.empty() || clip.isEmpty() || !(opacity > 0.0f)) {
        return;
    }
    for (Vertex &v : quads) {
        v.r = paint.color[0];
        v.g = paint.color[1];
        v.b = paint.color[2];
        v.a = paint.color[3];
        v.bx0 = box.x;
        v.by0 = box.y;
        v.bx1 = box.right();
        v.by1 = box.bottom();
        v.coverage = boxCoverage ? 0.0f : 1.0f;
        v.opacity = opacity;
    }
    const bool batched = paint.kind == 0 && state.blend != BlendMode::Plus && state.blend != BlendMode::Difference;
    if (batched) {
        if (!m_batch.empty() && m_batchBlend != state.blend) {
            flush();
        }
        m_batchBlend = state.blend;
        m_batch.insert(m_batch.end(), quads.begin(), quads.end());
        return;
    }
    flush();
    drawVertices(paint, state.blend, quads, clip);
}

void GlPaintBackend::flush() {
    if (m_batch.empty()) {
        return;
    }
    drawVertices(Paint{}, m_batchBlend, m_batch, clipBox());
    m_batch.clear();
}

void GlPaintBackend::drawVertices(const Paint &paint, BlendMode blend, const std::vector<Vertex> &quads,
                                  const Recti &clip) {
    if (clip.isEmpty()) {
        return;
    }
    const int blendClass = blend == BlendMode::SourceOver || blend == BlendMode::Screen ? 0
                           : blend == BlendMode::Plus || blend == BlendMode::Difference ? 2
                                                                                         : 1;
    const Program *prog = program(paint.kind == 0 ? 0 : paint.kind == 3 ? 2 : 1, blendClass, clipMask() != nullptr);
    if (prog == nullptr) {
        return;
    }
    bindTarget();
    m_gl.UseProgram(prog->id);
    m_gl.BindVertexArray(m_vao);
    m_gl.BindBuffer(GL_ARRAY_BUFFER, m_vbo);
    m_gl.BufferData(GL_ARRAY_BUFFER, GLsizeiptr(quads.size() * sizeof(Vertex)), quads.data(), GL_DYNAMIC_DRAW);
    const auto &u = prog->uniforms;
    m_gl.Uniform2f(u[uSize], float(m_width), float(m_height));
    m_gl.Uniform1i(u[uPaint], paint.kind);
    if (paint.kind != 0) {
        m_gl.UniformMatrix3fv(u[uInverse], 1, GL_TRUE, paint.inverse.data());
        m_gl.Uniform1i(u[uAffine], paint.affine ? 1 : 0);
        m_gl.Uniform1i(u[uSpread], paint.spread);
        m_gl.Uniform4f(u[uGrad], paint.grad[0], paint.grad[1], paint.grad[2], paint.grad[3]);
        m_gl.Uniform2f(u[uGrad2], paint.grad2[0], paint.grad2[1]);
        m_gl.Uniform4f(u[uTint], paint.tint[0], paint.tint[1], paint.tint[2], paint.tint[3]);
        m_gl.Uniform1i(u[uSmooth], paint.smooth ? 1 : 0);
        m_gl.Uniform1i(u[uTile], paint.tile ? 1 : 0);
        m_gl.Uniform1i(u[uStraight], paint.straight ? 1 : 0);
        m_gl.Uniform1i(u[uYuv], paint.yuv ? 1 : 0);
        m_gl.Uniform4f(u[uImageRect], float(paint.rect[0]), float(paint.rect[1]), float(paint.rect[2]),
                       float(paint.rect[3]));
    }
    m_gl.ActiveTexture(GL_TEXTURE0 + kUnitMask);
    m_gl.BindTexture(GL_TEXTURE_2D, m_atlas);
    m_gl.ActiveTexture(GL_TEXTURE0 + kUnitClip);
    m_gl.BindTexture(GL_TEXTURE_2D, m_clipTexture);
    m_gl.ActiveTexture(GL_TEXTURE0 + kUnitGradient);
    m_gl.BindTexture(GL_TEXTURE_2D, m_gradient);
    m_gl.ActiveTexture(GL_TEXTURE0 + kUnitImage);
    m_gl.BindTexture(GL_TEXTURE_2D, paint.yuv ? m_lumaTex : m_image);
    m_gl.ActiveTexture(GL_TEXTURE0 + kUnitChroma);
    m_gl.BindTexture(GL_TEXTURE_2D, m_chromaTex);
    m_gl.ActiveTexture(GL_TEXTURE0 + kUnitDst);
    m_gl.BindTexture(GL_TEXTURE_2D, m_dstColor);

    int mode = 0;
    m_gl.Enable(GL_BLEND);
    switch (blend) {
    case BlendMode::SourceOver: m_gl.BlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA); break;
    case BlendMode::Source: mode = 1; m_gl.BlendFunc(GL_ONE, kSrc1Color); break;
    case BlendMode::DestinationIn: mode = 2; m_gl.BlendFunc(GL_ZERO, kSrc1Color); break;
    case BlendMode::DestinationOut: mode = 3; m_gl.BlendFunc(GL_ZERO, kSrc1Color); break;
    case BlendMode::Multiply: mode = 4; m_gl.BlendFunc(GL_ONE_MINUS_DST_ALPHA, kSrc1Color); break;
    case BlendMode::Screen: mode = 5; m_gl.BlendFunc(GL_ONE, GL_ONE_MINUS_SRC_COLOR); break;
    case BlendMode::Plus:
    case BlendMode::Difference:
        // Both read what is under them: Plus saturates before coverage
        // mixes it in, which no blend equation does.
        mode = blend == BlendMode::Plus ? 6 : 7;
        m_gl.Disable(GL_BLEND);
        // What is under the draw, copied where the shader can read it.
        m_gl.BindFramebuffer(GL_READ_FRAMEBUFFER, m_framebuffer);
        m_gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, m_dstFramebuffer);
        m_gl.BlitFramebuffer(clip.x, clip.y, clip.right(), clip.bottom(), clip.x, clip.y, clip.right(), clip.bottom(),
                             GL_COLOR_BUFFER_BIT, GL_NEAREST);
        bindTarget();
        break;
    }
    m_gl.Uniform1i(u[uMode], mode);
    m_gl.Enable(GL_SCISSOR_TEST);
    m_gl.Scissor(clip.x, clip.y, clip.width, clip.height);
    m_gl.DrawArrays(GL_TRIANGLES, 0, GLsizei(quads.size()));
    m_gl.Disable(GL_SCISSOR_TEST);
    m_gl.Disable(GL_BLEND);
    ++m_draws;
}

void GlPaintBackend::fillPath(const PainterPath &path, const Transform2D &transform, FillRule rule, const Brush &brush,
                              const Transform2D &brushTransform, const CompositeState &state) {
    Paint paint;
    const Recti box = clipBox();
    if (!valid() || brush.isNone() || box.isEmpty() || path.empty() || !makePaint(brush, brushTransform, paint)) {
        return;
    }
    m_quads.clear();
    RectF rect;
    if (axisAligned(transform) && path.isRect(rect)) {
        const RectF mapped = transform.mapRect(rect);
        if (!finite(mapped)) {
            return;
        }
        const Recti bounds = roundOut(mapped).intersected(box);
        if (bounds.isEmpty()) {
            return;
        }
        addQuad(m_quads, bounds, 0, 0);
        submit(paint, state, m_quads, true, mapped, bounds);
        return;
    }
    Recti bounds = box;
    if (transform.isAffine()) {
        const RectF mapped = transform.mapRect(path.controlBounds());
        if (!finite(mapped)) {
            return;
        }
        bounds = roundOut(mapped).intersected(box);
    }
    if (bounds.isEmpty()) {
        return;
    }
    m_rasterizer.reset(m_width, m_height);
    m_rasterizer.addPath(path, transform);
    if (rasterizeToAtlas(rule, bounds, m_quads)) {
        submit(paint, state, m_quads, false, {}, bounds);
    }
}

void GlPaintBackend::fillMasks(Span<const MaskBlit> masks, const Brush &brush, const Transform2D &brushTransform,
                               const CompositeState &state) {
    Paint paint;
    const Recti box = clipBox();
    if (!valid() || masks.empty() || brush.isNone() || box.isEmpty() || !makePaint(brush, brushTransform, paint)) {
        return;
    }
    m_quads.clear();
    // Masks travel in strips (one upload each), packed side by side.
    struct Piece {
        const MaskBlit *mask;
        Recti r;
    };
    std::vector<Piece> strip;
    int stripWidth = 0, stripHeight = 0;
    int minX = box.right(), minY = box.bottom(), maxX = box.x, maxY = box.y;
    const auto sendStrip = [&] {
        if (strip.empty()) {
            return;
        }
        int ax = 0, ay = 0;
        if (!allocate(stripWidth, stripHeight, ax, ay)) {
            // The atlas is full of this call's masks: draw them, start over.
            submit(paint, state, m_quads, false, {}, {minX, minY, maxX - minX, maxY - minY});
            m_quads.clear();
            this->flush();
            if (!allocate(stripWidth, stripHeight, ax, ay)) {
                strip.clear();
                return;
            }
        }
        m_staging.assign(std::size_t(stripWidth) * std::size_t(stripHeight), 0);
        int ox = 0;
        for (const Piece &p : strip) {
            for (int y = 0; y < p.r.height; ++y) {
                const std::uint8_t *src =
                    p.mask->pixels + std::ptrdiff_t(p.r.y + y - p.mask->target.y) * p.mask->stride + (p.r.x - p.mask->target.x);
                std::memcpy(m_staging.data() + std::size_t(y) * std::size_t(stripWidth) + std::size_t(ox), src,
                            std::size_t(p.r.width));
            }
            addQuad(m_quads, p.r, ax + ox, ay);
            ox += p.r.width + 1;
        }
        m_gl.ActiveTexture(GL_TEXTURE0 + kUnitMask);
        m_gl.BindTexture(GL_TEXTURE_2D, m_atlas);
        m_gl.PixelStorei(GL_UNPACK_ALIGNMENT, 1);
        m_gl.TexSubImage2D(GL_TEXTURE_2D, 0, ax, ay, stripWidth, stripHeight, GL_RED, GL_UNSIGNED_BYTE,
                           m_staging.data());
        strip.clear();
        stripWidth = stripHeight = 0;
    };
    for (const MaskBlit &m : masks) {
        const Recti r = m.target.intersected(box);
        if (r.isEmpty() || m.pixels == nullptr) {
            continue;
        }
        if (stripWidth + r.width + 1 > m_atlasSize) {
            sendStrip();
        }
        strip.push_back({&m, r});
        stripWidth += r.width + 1;
        stripHeight = std::max(stripHeight, r.height);
        minX = std::min(minX, r.x);
        minY = std::min(minY, r.y);
        maxX = std::max(maxX, r.right());
        maxY = std::max(maxY, r.bottom());
    }
    sendStrip();
    if (maxX > minX && maxY > minY) {
        submit(paint, state, m_quads, false, {}, {minX, minY, maxX - minX, maxY - minY});
    }
    m_quads.clear();
}

void GlPaintBackend::drawImage(const Image &image, const RectF &source, const RectF &target,
                               const Transform2D &transform, const ImageOptions &options,
                               const CompositeState &state) {
    if (image.empty()) {
        return;
    }
    const int w = int(image.width()), h = int(image.height());
    drawTextured(w, h, image.alphaMode() != AlphaMode::Premultiplied, false, source, target, transform, options, state, [&] {
        m_gl.ActiveTexture(GL_TEXTURE0 + kUnitImage);
        if (!m_image || m_imageSize.x != w || m_imageSize.y != h) {
            if (m_image) {
                m_gl.DeleteTextures(1, &m_image);
            }
            m_image = makeTexture(m_gl, GL_RGBA8, GL_RGBA, w, h);
            m_imageSize = {w, h};
        }
        m_gl.BindTexture(GL_TEXTURE_2D, m_image);
        m_gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
        m_gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, image.pixels().data());
    });
}

void GlPaintBackend::drawYuvImage(const YuvImage &image, const RectF &source, const RectF &target,
                                  const Transform2D &transform, const ImageOptions &options, const CompositeState &state) {
    if (image.empty()) {
        return;
    }
    const int w = int(image.width), h = int(image.height);
    drawTextured(w, h, false, true, source, target, transform, options, state, [&] {
        if (!m_lumaTex || m_yuvSize.x != w || m_yuvSize.y != h) {
            const GLuint old[] = {m_lumaTex, m_chromaTex};
            if (m_lumaTex) {
                m_gl.DeleteTextures(2, old);
            }
            m_gl.ActiveTexture(GL_TEXTURE0 + kUnitImage);
            m_lumaTex = makeTexture(m_gl, GL_R8, GL_RED, w, h);
            m_gl.ActiveTexture(GL_TEXTURE0 + kUnitChroma);
            m_chromaTex = makeTexture(m_gl, GL_RG8, GL_RG, w / 2, h / 2);
            m_yuvSize = {w, h};
        }
        m_gl.PixelStorei(GL_UNPACK_ALIGNMENT, 1);
        m_gl.ActiveTexture(GL_TEXTURE0 + kUnitChroma);
        m_gl.BindTexture(GL_TEXTURE_2D, m_chromaTex);
        m_gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w / 2, h / 2, GL_RG, GL_UNSIGNED_BYTE, image.uv());
        m_gl.ActiveTexture(GL_TEXTURE0 + kUnitImage);
        m_gl.BindTexture(GL_TEXTURE_2D, m_lumaTex);
        m_gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RED, GL_UNSIGNED_BYTE, image.y());
        m_gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
    });
}

void GlPaintBackend::drawTextured(int w, int h, bool straight, bool yuv, const RectF &source, const RectF &target,
                                  const Transform2D &transform, const ImageOptions &options, const CompositeState &state,
                                  const std::function<void()> &upload) {
    const Recti box = clipBox();
    if (!valid() || w <= 0 || h <= 0 || box.isEmpty() || !(target.width > 0.0f) || !(target.height > 0.0f) ||
        !(source.width > 0.0f) || !(source.height > 0.0f) || !finite(source) || !finite(target) ||
        !std::isfinite(options.tileSize.x) || !std::isfinite(options.tileSize.y)) {
        return;
    }
    Paint paint;
    paint.kind = 3;
    paint.smooth = options.smooth;
    paint.straight = straight;
    paint.yuv = yuv;
    const auto texel = [](double v, int limit) { return int(std::clamp(v, 0.0, double(limit))); };
    const int x0 = texel(std::floor(source.x), w), y0 = texel(std::floor(source.y), h);
    const int x1 = texel(std::ceil(source.right()), w), y1 = texel(std::ceil(source.bottom()), h);
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    paint.rect = {x0, y0, x1, y1};
    paint.tile = options.tileSize.x > 0.0f && options.tileSize.y > 0.0f;
    const double scaleX = paint.tile ? options.tileSize.x / double(x1 - x0) : target.width / source.width;
    const double scaleY = paint.tile ? options.tileSize.y / double(y1 - y0) : target.height / source.height;
    const double originX = paint.tile ? double(x0) : double(source.x);
    const double originY = paint.tile ? double(y0) : double(source.y);
    const Transform2D toTarget = Transform2D::translation(target.x, target.y) * Transform2D::scaling(scaleX, scaleY) *
                                 Transform2D::translation(-originX, -originY);
    const std::optional<Transform2D> inverse = (transform * toTarget).inverse();
    if (!inverse) {
        return;
    }
    for (int i = 0; i < 9; ++i) {
        paint.inverse[std::size_t(i)] = float((*inverse)(i / 3, i % 3));
    }
    paint.affine = inverse->isAffine();
    const Color &t = options.tint;
    if (!(t.r >= 1.0f && t.g >= 1.0f && t.b >= 1.0f && t.a >= 1.0f)) {
        paint.tint = premultiplied(t);
    }
    // The image's pixels, as they are now.
    upload();

    m_quads.clear();
    if (axisAligned(transform)) {
        const RectF mapped = transform.mapRect(target);
        const Recti bounds = finite(mapped) ? roundOut(mapped).intersected(box) : Recti{};
        if (bounds.isEmpty()) {
            return;
        }
        addQuad(m_quads, bounds, 0, 0);
        submit(paint, state, m_quads, true, mapped, bounds);
        return;
    }
    Recti bounds = box;
    if (transform.isAffine()) {
        const RectF mapped = transform.mapRect(target);
        bounds = finite(mapped) ? roundOut(mapped).intersected(box) : Recti{};
    }
    if (bounds.isEmpty()) {
        return;
    }
    m_scratch.clear();
    m_scratch.addRect(target);
    m_rasterizer.reset(m_width, m_height);
    m_rasterizer.addPath(m_scratch, transform);
    if (rasterizeToAtlas(FillRule::NonZero, bounds, m_quads)) {
        submit(paint, state, m_quads, false, {}, bounds);
    }
}

bool GlPaintBackend::readBack(const Recti &area, Image &out) const {
    const Recti r = area.intersected({0, 0, m_width, m_height});
    if (!valid() || r.isEmpty()) {
        return false;
    }
    auto created = Image::create(std::uint32_t(r.width), std::uint32_t(r.height), AlphaMode::Premultiplied);
    if (!created) {
        return false;
    }
    out = std::move(created).value();
    const_cast<GlPaintBackend *>(this)->flush(); // what is painted so far
    m_gl.BindFramebuffer(GL_READ_FRAMEBUFFER, m_framebuffer);
    m_gl.PixelStorei(GL_PACK_ALIGNMENT, 4);
    m_gl.ReadPixels(r.x, r.y, r.width, r.height, GL_RGBA, GL_UNSIGNED_BYTE, out.pixels().data());
    return true;
}

void GlPaintBackend::pushClipRect(const RectF &rect, const Transform2D &transform) {
    flush();
    if (axisAligned(transform)) {
        const RectF r = transform.mapRect(rect);
        const auto edge = [](float v) { return int(std::clamp(std::floor(double(v) + 0.5), -1e9, 1e9)); };
        Recti box{};
        if (finite(r)) {
            const int left = edge(r.x), top = edge(r.y);
            box = Recti{left, top, edge(r.right()) - left, edge(r.bottom()) - top}.intersected(clipBox());
        }
        const int mask = m_clips.empty() ? -1 : m_clips.back().mask;
        m_clips.push_back({box, mask});
        return;
    }
    m_scratch.clear();
    m_scratch.addRect(rect);
    pushClipPath(m_scratch, transform, FillRule::NonZero);
}

void GlPaintBackend::pushClipPath(const PainterPath &path, const Transform2D &transform, FillRule rule) {
    // The same coverage mask the CPU backend keeps, mirrored in a texture.
    // Only the path's bounds are written: the new clip box lies inside
    // them, and nothing outside its box is read while it is pushed.
    flush();
    const Recti outer = clipBox();
    const int slot = m_clips.empty() || m_clips.back().mask < 0 ? 0 : m_clips.back().mask + 1;
    if (m_masks.size() <= std::size_t(slot)) {
        m_masks.resize(std::size_t(slot) + 1);
    }
    std::vector<std::uint8_t> &mask = m_masks[std::size_t(slot)];
    mask.resize(std::size_t(m_width) * std::size_t(m_height));
    const std::uint8_t *previous = slot > 0 && !m_clips.empty() && m_clips.back().mask >= 0
                                       ? m_masks[std::size_t(slot - 1)].data()
                                       : nullptr;
    Recti bounds = outer;
    if (transform.isAffine()) {
        const RectF mapped = transform.mapRect(path.controlBounds());
        bounds = finite(mapped) ? roundOut(mapped).intersected(outer) : Recti{};
    }
    Recti covered{};
    if (!bounds.isEmpty()) {
        for (int y = bounds.y; y < bounds.bottom(); ++y) {
            std::memset(mask.data() + std::size_t(y) * std::size_t(m_width) + std::size_t(bounds.x), 0,
                        std::size_t(bounds.width));
        }
        m_rasterizer.reset(m_width, m_height);
        m_rasterizer.addPath(path, transform);
        int minX = bounds.right(), maxX = bounds.x, minY = bounds.bottom(), maxY = bounds.y;
        m_rasterizer.sweep(rule, [&](int y, int x, Span<const std::uint8_t> coverage) {
            if (y < bounds.y || y >= bounds.bottom()) {
                return;
            }
            const int begin = std::max(x, bounds.x);
            const int end = std::min(x + int(coverage.size()), bounds.right());
            const std::size_t row = std::size_t(y) * std::size_t(m_width);
            for (int i = begin; i < end; ++i) {
                std::uint32_t v = coverage[std::size_t(i - x)];
                if (previous != nullptr) {
                    v = mul255(v, previous[row + std::size_t(i)]);
                }
                if (v != 0) {
                    mask[row + std::size_t(i)] = std::uint8_t(v);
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
    uploadClip(covered);
}

void GlPaintBackend::popClip() {
    if (m_clips.empty()) {
        return;
    }
    flush();
    const int popped = m_clips.back().mask;
    m_clips.pop_back();
    if (!m_clips.empty() && m_clips.back().mask >= 0 && m_clips.back().mask != popped) {
        uploadClip(m_clips.back().box);
    }
}

} // namespace cfw
