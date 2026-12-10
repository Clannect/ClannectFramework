#pragma once

// A native window showing a cfw-ui Surface: input from the window goes to
// the surface; the surface is painted on the CPU (cfw::Painter into an
// image) and presented whenever it has damage; the clipboard is the
// system's; the cursor becomes an I-beam over text fields.
//
//     auto window = UiWindow::create({"Clannect", {1280, 720}}, Theme::dark().withSystemFonts()).value();
//     window->surface().root().add<Button>("Play");
//     while (window->isOpen()) { window->frame(); processEvents(std::chrono::milliseconds(16)); }
//
// Idle when nothing changes: frame() paints only after input, a resize or
// an invalidation, so a static editor uses no CPU.
//
// Threads: the window's thread.

#include <functional>
#include <optional>
#include <memory>

#include "cfw/core/Result.h"
#include "cfw/image/Image.h"
#include "cfw/platform/Window.h"
#include "cfw/ui/Surface.h"

namespace cfw {

namespace detail {
class AccessibilityBridge;
}
class GlContext;
struct GlFunctions;
class GlPaintBackend;

class UiWindow {
public:
    // Who paints: the CPU (RasterPaintBackend, presented as an image) or
    // the GPU (GlPaintBackend, OpenGL 3.3). Gpu falls back to the CPU when
    // OpenGL is missing. CFW_GPU=1 or 0 in the environment overrides it.
    enum class Renderer : std::uint8_t { Cpu, Gpu };
    [[nodiscard]] static Result<std::unique_ptr<UiWindow>> create(const WindowOptions &options, Theme theme,
                                                                  Renderer renderer = Renderer::Cpu);
    ~UiWindow();
    UiWindow(const UiWindow &) = delete;
    UiWindow &operator=(const UiWindow &) = delete;

    [[nodiscard]] Surface &surface() noexcept { return m_surface; }
    [[nodiscard]] Window &window() noexcept { return *m_window; }
    [[nodiscard]] bool isOpen() const noexcept { return m_open; }
    void close() noexcept { m_open = false; }
    // What the window's close button does. Unset, it closes the window;
    // set, the handler decides (after asking about unsaved work, say) and
    // calls close() itself when the window should go.
    void setCloseHandler(std::function<void()> handler) { m_closeHandler = std::move(handler); }

    // Lays out, paints and presents if anything changed. Returns whether it
    // painted.
    bool frame();
    // Frames painted so far (idle behaviour is testable).
    [[nodiscard]] std::size_t framesPainted() const noexcept { return m_frames; }
    // Whether the GPU paints this window.
    [[nodiscard]] bool usesGpu() const noexcept { return m_gpu != nullptr; }

    // ---- Frameless windows (WindowOptions::frameless) ----
    // An application title bar calls beginMove() from a left press on its
    // empty part (and toggleMaximized() on a double click): the window
    // manager moves the window, and the press is cancelled in the surface.
    // A frameless window's edges resize it (kResizeBorder logical pixels,
    // over the content; on Windows the system's own hit test does this).
    void beginMove();
    void beginResize(WindowEdge edge);
    void toggleMaximized();
    static constexpr float kResizeBorder = 5.0f;
    [[nodiscard]] std::optional<WindowEdge> frameEdgeAt(Vec2 position) const;

private:
    bool handleFrameEdge(const PointerEvent &event);
    void endPress();
    bool m_onEdge = false; // the pointer is on a frameless window's resize edge
    UiWindow(std::unique_ptr<Window> window, Theme theme);
    void resize(Vec2i pixels);
    void updateCursor();
    void startGpu();

    std::unique_ptr<GlContext> m_context; // GPU painting, when used
    std::unique_ptr<GlFunctions> m_glFunctions;
    std::unique_ptr<GlPaintBackend> m_gpu;

    std::unique_ptr<Window> m_window;
    Surface m_surface;
    Image m_canvas;
    std::vector<ScopedConnection> m_connections;
    bool m_open = true;
    std::unique_ptr<detail::AccessibilityBridge> m_accessibility;
    std::optional<RectF> m_textInputArea; // last told to the window
    bool m_textInputKnown = false;
    std::function<void()> m_closeHandler;
    bool m_fullRepaint = true;
    std::size_t m_frames = 0;
    Cursor m_cursor = Cursor::Arrow;
};

// Runs until every given window is closed: events, then frames.
void runUntilClosed(UiWindow &window);

} // namespace cfw
