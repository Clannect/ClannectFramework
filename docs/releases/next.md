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

### cfw-audio

- **`AudioCapture`:** records what the computer is playing (WASAPI loopback) or the microphone, on Windows. The
  callback gets 48 kHz stereo float whatever the device delivers, with surround sound mixed down.
  - The stream has no holes: while nothing plays, or the device is unplugged, it delivers silence, so a
    recording keeps pace with the clock. Each block carries the time it was heard, for syncing with video.
  - It follows the default device, as `AudioDevice` does.
  - It was tested under Wine with virtual devices, not yet on a real Windows machine. On Linux and macOS
    `open()` fails with `Unsupported`.
- **`cfw-record-audio`** is a new example that records either one to a WAV file.

### cfw-gfx

- **`BlendMode::Difference`:** each colour channel becomes |source − destination|, using Qt's formula. White
  text in this mode shows the opposite colours of whatever is under it.

- **`PaintBackend::readBack(area, out)`:** copies what is painted so far in an area. It's for effects that use
  what is under them, such as Clannect Capture's tinted inverted text. `RasterPaintBackend` implements it;
  other backends return false.

## Changed

- `Timeline::setGroupsMoveTogether(bool)` is replaced by `Timeline::setLinking(Linking)`.
- A `Dropdown` keeps an accessible name that the application gave it. Choosing an item no longer renames it.
- `encodeJpeg` and `zlibCompress` (and so `encodePng`) produce different bytes from 0.2.1 for the same input.
  The output is as valid as before, at the same size and quality.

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

- **Scaled and rotated images, and diagonal and radial gradients, are 2–3.5× faster.** Smooth image
  sampling works on two pixels at a time (SSE2 on x86), skips premultiplying when every texel is opaque,
  and steps through rotated images without `std::floor`. Linear gradients step their table index along the
  row; radial ones work out two pixels at a time. The pixels are byte-identical to before. A 1080p image
  drawn at 720p went from 9.3 ms to 2.5 ms, a 1440×900 diagonal gradient from 4.1 ms to 1.3 ms, and a
  radial one from 7.3 ms to 2.8 ms.

- **Text layout is 1.8× faster.** Wrapping 20 paragraphs went from 3.7 ms to 1.7 ms (Qt: 1.9 ms), and
  laying out 2,000 labels from 18.3 ms to 9.8 ms (Qt: 20 ms). Most of it came from a few changes:
  - `unicode::Properties` is 16 bytes and aligned, so copying one no longer stalls. Line breaking went from
    17 to 7 ns a character, and grapheme breaks from 6.4 to 3.2.
  - Latin-1 character properties come from a table built at compile time.
  - A font looks up its Latin-1 glyphs once, at load.
  - GDEF glyph classes are kept per plan.
  - While a lookup runs, coverage and class answers are kept. This happens only during a run, so stale
    font data can never be read.
  - Single substitutions apply in place.
  - A paragraph with nothing right-to-left skips the bidi rules: all its levels are 0.
  - Common pairs of line-break classes are decided first.
  - The working buffers are kept per thread.
  - Lines find their glyphs by binary search.

  The output is unchanged: `ShaperTest` (against HarfBuzz) and the Unicode line-break and bidi conformance
  tests pass as before.

- **Halving an image (and other whole-factor Box shrinks) is 22× faster.** `resizeImage` with
  `ResizeFilter::Box` and whole factors in both axes works on the bytes directly, in exact integer
  means, instead of through float copies of the whole image. The half-size case of opaque rows has a
  loop of its own. A 1080p photo halves in 0.78 ms (was 17.2 ms). Opaque images, and power-of-two
  factors, give the same bytes as before. Elsewhere a pixel can differ by one, only where the float path
  rounded a tie wrongly.

- **Translucent rectangles on whole pixels blend without coverage:** 10,000 of them went from 51 to 40 ms
  (Qt: 36 ms).

- **Opaque gradients over whole-pixel rectangles are written straight in,** and a linear gradient finds
  its table index for two pixels at a time. A 1440×900 diagonal gradient went from 1.27 ms to 0.87 ms.
  The pixels are byte-identical.

- **Rotated images check the coordinate range once a row,** and skip clamping when all four texels are
  inside: 2.83 → 2.45 ms for a 512×512 image.

- **Base64 encoding is 2.5× faster** (a two-character table, the output sized once): 1 MB in 0.35 ms
  (was 0.86 ms; Qt 0.52 ms).

- **Inflate refills its bit buffer eight bytes at a time and copies matches 8 bytes at a time.** Adler-32
  adds sixteen bytes a step. 1 MB of zlib text inflates in 0.71 ms (was 0.80 ms).

- **SHA-256 uses the CPU's SHA instructions when it has them** (x86-64 with SHA-NI, checked once at run
  time; the portable rounds otherwise). 1 MB hashes in 0.52 ms instead of 3.3 ms; Qt takes 0.49 ms.

- **UTF-8 ↔ UTF-16 conversion is 5× faster.** ASCII runs go eight bytes (or four units) at a time, all
  2-, 3- and 4-byte characters are decoded inline, and the output is sized once. UTF-16 → UTF-8 converts
  through a scratch buffer kept per thread (at most 3 MiB, for text up to 1M units) and copies out the exact
  result. 1 MB of mixed text converts in 0.46 ms (was 2.6 ms; Qt 0.44 ms) and back in 0.35 ms (was 1.9 ms;
  Qt 0.32 ms). Errors are reported at the same offsets as before.

- **Large paint jobs use up to four threads.** A fill, gradient or image draw that covers 256k pixels or
  more is split into bands of rows: the calling thread and up to three workers, started once and kept. Smaller
  jobs, and a large one while another thread is already painting, stay on one thread. The pixels are
  byte-identical. `cfw-gfx` now links the platform's thread library.

- **Image sampling and radial gradients use AVX2 when the CPU has it** (checked once at run time; SSE2
  otherwise): eight pixels a step. With the threads, a 1080p image drawn at 720p went from 2.57 ms to
  0.38 ms (Qt 1.0 ms), a 512² rotated image from 2.45 to 0.35 ms (Qt 0.42 ms), and 1440×900 gradients
  from 0.87 to 0.32 ms (diagonal; Qt 0.35 ms) and 2.65 to 0.76 ms (radial; Qt 0.87 ms). The pixels are
  byte-identical to the SSE2 and scalar paths, compared over 600 random draws.

- **JPEG encoding is 4.6× faster.** The DCT is the float AAN one, with its scaling folded into the
  quantisation; colour conversion and 4:2:0 subsampling run over strips of rows; the entropy coder finds
  nonzero coefficients with a bit mask and writes 32 bits at a time. A 1080p photo encodes in 5.6 ms (was
  26 ms; Qt 4.2 ms). The files' bytes differ from before, at the same size and quality.

- **Deflate is 2× faster**, with zlib's per-level search limits and lazy matching, 4-byte hashing, and
  matches compared 8 bytes at a time. 1 MB of text at level 6 compresses in 3.7 ms (was 7.65 ms; zlib
  3.2 ms), and a 1080p PNG encodes in 149 ms (was 390 ms; Qt 108 ms). The streams differ from before; zlib
  reads them.

- **Inflate decodes most symbols from one table lookup** in a fast loop with one refill a symbol, and
  Adler-32 sums 16 columns per block: 1 MB of zlib text inflates in 0.49 ms (was 0.71 ms; Qt 0.33 ms).

- **PNG and JPEG decoding are faster, with identical output.** PNG unfilters with a branch-free Paeth
  predictor and loops per pixel size, and copies 8-bit RGBA rows straight through: 1080p in 15.7 ms (was
  25 ms; Qt 14.9 ms). JPEG converts colour in integers, refills its bit buffer 8 bytes at a time when it
  can, and upsamples in loops the compiler vectorises: 1080p in 8.6 ms (was 10.1 ms; Qt 5.4 ms).

- **The codecs, UTF conversion and Adler-32 use AVX2 when the CPU has it.** The check runs once; without
  AVX2 the plain C++ paths run, and both give the same bytes. The code is CFW's own, written with compiler
  intrinsics.
  - JPEG decoding runs the integer IDCT with 16-bit multiply-adds and converts colour 16 pixels at a time:
    1080p in 4.6 ms (was 8.6 ms; Qt 5.8 ms). Output is identical, checked over 3 million random blocks and
    every YCbCr value.
  - JPEG encoding runs the forward DCT and quantisation 8 lanes wide: 1080p in 3.9 ms (was 5.6 ms; Qt
    4.2 ms). The files are byte-identical to before.
  - PNG encoding chooses each row's filter with branch-free loops: 1080p in 112 ms (was 149 ms; Qt
    113 ms). The files are byte-identical to before.
  - Inflate expands its Huffman tables so a length or distance with its extra bits takes one lookup, and
    copies matches 32 bytes at a time; Adler-32 runs 32 bytes a step. 1 MB of zlib text inflates in
    0.41 ms (was 0.49 ms; Qt 0.33 ms). Damaged streams are rejected exactly as before.
  - UTF-8 ↔ UTF-16 converts leading ASCII 32 bytes at a time: 1 MB of ASCII in 0.12 / 0.07 ms.

## Fixed

- **A crash when an animating control was removed.** A `ToggleSwitch` (or `SegmentedControl`, busy bar or
  toast) removed while it animated, for example when its panel is rebuilt from its own `toggled` signal, left
  its timer running, and the timer then called into the destroyed control. Timers can now have an owner
  (`Surface::startTimer(..., owner)`), and the surface stops them when the owner leaves the tree. The
  controls use this. `Surface::timerActive` is new.

- GCC 13 at `-O3` reported a false array-bounds error in `Timeline::setSelectedClip`, which broke the Linux
  CI build.
