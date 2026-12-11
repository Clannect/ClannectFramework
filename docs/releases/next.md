**Not released yet.** Everything on `main` since 0.2.1, for the next version's notes. All of it was made for
Clannect Capture, and all of it is general-purpose. Before 1.0, the API may change between versions.

## What's new since 0.2.1

### cfw-ui

- **Layout:**
  - `Box` covers flexbox's everyday subset: direction, gap, padding on each side, align, justify, wrap,
    shrink-to-fit and maximum content width.
  - A `Box` can have its own background, hover and pressed fills, borders on chosen sides, and a radius. It
    can also be clickable, with `clicked`, `doubleClicked` and `contextMenuRequested`.
  - `Grid` has equal, weighted (`2fr 1fr`) or auto-fill columns.
- **Controls:**
  - `ToggleSwitch` and `SegmentedControl` are animated, follow `Theme::reducedMotion`, and work with the
    keyboard and screen readers.
  - `ToastHost` shows stacked notices that dismiss themselves.
  - `Label` can have its own font, size, colour, alignment, line spacing and eliding.
- **Timeline**, a multi-track editing timeline:
  - It has a ruler with markers and a playhead, and track headers with mute, hide and lock.
  - Clips can be moved and trimmed by dragging, with frame-exact snapping. A drag shows a ghost, a drop
    preview and an extend indicator.
  - It supports a razor tool, badges, multi-select by box or Ctrl/Shift + click, renaming tracks in place, a
    colour per clip, scrollbars, and zoom around the pointer.
  - `Timeline::setLinking(Linking::WithAlt)` makes linked clips follow a drag or a trim only while Alt is
    held. `Linking::Always` is the default.
  - `Timeline::setWheelScrollsTime(true)` makes the plain wheel go back and forth in time, and Shift + wheel
    scroll the tracks. The default is the other way round.
- **Elements and surfaces:**
  - Elements gain hover-within, input-transparent elements, `setInputOnlyInChildren` for overlay layers,
    and `invalidatePaint(area)`.
  - `Surface::focusVisible()` reports whether focus came from Tab rather than from a click.
  - `Surface::addShortcut(chord, action, beforeControls)` runs a shortcut before the focused control. An
    example is Space to play while a button has focus. A text field or an open popup still gets the key
    first.
  - Space activates a focused `Box` only when it was focused from the keyboard.
- **Damage-limited repainting:** only the changed areas are repainted and copied to the screen.
  `PartialPaintTest` checks that this matches a full repaint pixel for pixel.

### cfw-platform and cfw-app

- **Frameless windows:** minimize, maximize, system move and resize on X11 and Win32.
  `UiWindow::beginMove`, `beginResize` and `toggleMaximized` are new.
- **`ScreenCast`:** the freedesktop ScreenCast portal, with the desktop's picker, restore tokens and several
  sources at once, plus the Screenshot portal.
- **`GlobalShortcuts`:** system-wide shortcuts through the freedesktop portal on Linux and `RegisterHotKey`
  on Windows.
- **`focusedScreen()`:** reports which monitor holds the focused window.
- **Window identity:** `WindowOptions::applicationId` sets the X11 window class, and `Window::setIcon` sets
  the window icon.

### cfw-io

- **`ChildProcess`:** runs long-running programs with input, collected or streamed output, and extra
  descriptors. Child processes end with the application.
- **D-Bus:** file descriptors can be passed.

### cfw-gfx

- **`BlendMode::Difference`:** each colour channel becomes |source − destination|, using Qt's formula. White
  text in this mode shows the opposite colours of whatever is under it.

- **`PaintBackend::readBack(area, out)`:** copies what is painted so far in an area. It's for effects that use
  what is under them, such as Clannect Capture's tinted inverted text. `RasterPaintBackend` implements it;
  other backends return false.

## Changed

- `Timeline::setGroupsMoveTogether(bool)` is replaced by `Timeline::setLinking(Linking)`.
- A `Dropdown` keeps an accessible name that the application gave it. Choosing an item no longer renames it.

## Faster

- **UI windows can paint on the GPU.** `GlPaintBackend` paints with OpenGL 3.3, and
  `UiWindow::create(options, theme, UiWindow::Renderer::Gpu)` uses it, falling back to the CPU without
  OpenGL. `CFW_GPU=1` or `0` overrides the choice.
  - Every primitive, brush, clip and blend mode works on the GPU, within 2 steps of 255 per channel of the
    CPU backend in the new `GlPaintBackendTest`.
  - Clannect Capture's editor paints a full 1440×900 frame in 7.6 ms instead of 18.6 ms, and the start screen
    in 2.4 ms instead of 3.3 ms.
  - See decision 0020 for how it works and what is left.
  - Video frames can be drawn as YUV (`YuvImage`, NV12): `Painter::drawImage` takes one, and
    `PaintBackend::prefersYuv()` says whether the backend converts it itself. The GPU backend converts in its
    shader; uploading a 1440×810 frame takes 1.06 ms instead of 2.33 ms as RGBA, and a decoder pipes a third
    of the bytes. Other backends convert with `toImage()` (BT.601 limited range, within one step).

- **X11 presents through MIT-SHM.** The X server reads the frame from a shared memory segment instead of
  receiving it over the socket.
  - `libXext` is loaded at run time, like `libXi`.
  - Without the extension, on a remote display, or with `CFW_NO_SHM=1`, windows fall back to `XPutImage`.
  - Presenting a 1600×900 frame took about 10% less time on the development machine.
- **A fixed-size `Label` only repaints when its text changes.** A label with a fixed width and height no
  longer lays the whole window out again. A running clock in Clannect Capture's editor went from a full
  layout every frame (about 14 ms) to none.

- **Faster CPU painting of images and rectangles, with byte-identical pixels.**
  - Unrotated images work out their sampling columns once per draw instead of once per pixel. Scaling a
    1920×1200 frame to a 596×373 preview went from 3.5 ms to 1.6 ms, and to the full window from 18.8 ms to
    8.4 ms.
  - Rectangles on whole pixels skip the rasterizer, and opaque ones are written row by row: a full-window fill
    went from 0.57 ms to 0.21 ms, and a timeline waveform of small bars from 1.55 ms to 0.18 ms.
  - `PainterPath::isRect` is new.

- **Gradients constant along a row are 40× faster.** A top-to-bottom gradient, for example, is now filled
  with one colour per row instead of being worked out pixel by pixel. Opaque rows are written straight in,
  and the gradient's colour table is kept while its stops stay the same. The pixels are byte-identical to
  before. A full 1440×900 gradient went from 4.4 ms to 0.11 ms; Qt 6.11's raster engine takes 0.13–0.15 ms.

- **Large solid fills are streamed.** An opaque fill of more than 1 MB is written with streaming stores
  (SSE2 on x86), which do not read each cache line first. A full 1440×900 fill takes 0.11 ms, against
  0.21 ms before.

- **Text and solid shapes blend four pixels at a time** (SSE2 on x86; the scalar code elsewhere), with
  byte-identical pixels. Glyph masks also skip the per-row blend call. Drawing 2,000 prepared labels went
  from 13.8 ms to 8.8 ms (Qt: 12.0 ms), and 10,000 rounded rectangles from 133 ms to 102 ms (Qt: 138 ms).

- **Shaping is 3.4× faster.** Each planned lookup now carries a small digest of the glyphs it can start at,
  as HarfBuzz does, so lookups that cannot apply to a run are skipped whole, and glyphs they cannot apply
  to are passed over without reading the subtables. Shaping 2,000 Latin labels went from 22.2 ms to
  6.6 ms (Qt: 13.1 ms). The output is unchanged: every glyph, cluster and position still matches
  HarfBuzz in `ShaperTest`.

## Fixed

- **A crash when an animating control was removed.** A `ToggleSwitch` (or `SegmentedControl`, busy bar or
  toast) removed while it animated, for example when its panel is rebuilt from its own `toggled` signal, left
  its timer running, and the timer then called into the destroyed control. Timers can now have an owner
  (`Surface::startTimer(..., owner)`), and the surface stops them when the owner leaves the tree. The
  controls use this. `Surface::timerActive` is new.

- GCC 13 at `-O3` reported a false array-bounds error in `Timeline::setSelectedClip`, which broke the Linux
  CI build.
