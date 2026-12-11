# 0020 — GPU paint backend (OpenGL 3.3)

**Status:** accepted, 2026-12-10. The CPU backend (`RasterPaintBackend`) matches Qt's raster arithmetic, but a
full 1440×900 editor frame in Clannect Capture took 14–18 ms on the CPU. Most of that time went into scaling the
video preview, drawing waveforms and blending large areas, which a GPU does almost for free.

## What was built

| Piece | How |
|---|---|
| `GlPaintBackend` (cfw-app) | A `PaintBackend` that paints with OpenGL 3.3 core into a framebuffer texture it owns. `present()` copies it, flipped, into the window's back buffer. It lives in cfw-app because it needs both cfw-gfx and cfw-platform's GL. |
| Coverage | Each primitive is quads over the pixels it can touch. Axis-aligned rectangles (fills and images) get exact box coverage in the shader. Everything else (curves, rotated shapes, strokes) is covered by the existing CPU `Rasterizer` into an 8-bit atlas texture. Glyph masks go to the same atlas, packed in strips with one upload each. |
| Brushes | Solid colour per vertex. Gradients use the same 1024-entry colour table and index rounding as the CPU backend. Images are sampled with `texelFetch` and the CPU's own bilinear weights, clamping and tiling. |
| Clips | Rectangle clips use the scissor. Path clips keep the same CPU coverage mask as the raster backend, uploaded only over the path's bounds. |
| Blend modes | SourceOver and Screen use plain blending. Source, DestinationIn, DestinationOut and Multiply use dual-source factors. Plus and Difference read a copy of what is under them, because Plus saturates before coverage mixes it in, which no blend equation can express. |
| Batching | Solid fills wait in one vertex batch, flushed on a blend, clip or brush change. A Capture editor frame went from about 500 draw calls to about 85. |
| Programs | One small program per brush class, blend class and clip state, compiled when first used. Plain solid fills never run gradient or image code. |
| `UiWindow::Renderer` | `UiWindow::create(options, theme, Renderer::Gpu)` paints on the GPU and falls back to the CPU without OpenGL. `CFW_GPU=1` or `0` overrides it. The default stays `Cpu` for other applications. |

## Decisions

- **Coverage from the CPU rasterizer, not GPU tessellation.** Paths keep the exact antialiasing of the CPU
  backend: one rasterizer, one set of edge cases. The GPU does the per-pixel work: brush, blend and the large
  areas. Analytic rounded rectangles are the next step if path coverage shows up in profiles.
- **Byte-near, not byte-identical.** The GPU computes in floats. `GlPaintBackendTest` paints 17 scenes with
  both backends and requires every channel to be within 4 steps of 255 (currently at most 2).
- **The target is an offscreen texture.** Damage-limited repainting keeps working across buffer swaps, and
  `readBack` (used for inverted and tinted text) reads it directly.
- **No vsync on the UI context.** Frames still come only on damage, paced exactly like the CPU path.

## Measured

1440×900, Mesa on Intel Alder Lake graphics, full frames, GPU pipelined as in a real window:

| Screen | CPU | GPU |
|---|---|---|
| Clannect Capture start screen | 3.3 ms | 2.4 ms |
| Clannect Capture editor (video preview, timeline, waveforms) | 18.6 ms | 7.6 ms |

## Not yet

- ~~Video frames upload as RGBA textures every frame.~~ Done (2026-12-10): `YuvImage` (NV12) and
  `PaintBackend::drawYuvImage`. The GPU uploads the Y plane as R8 and the UV plane as RG8 and converts in
  the image shader (BT.601 limited range, the same integer constants as the CPU's `toImage()`). A 1440×810
  frame takes 1.06 ms to upload and draw, against 2.33 ms as RGBA.
- Windows uses the same code through `GlContextWgl` but has not been measured. macOS's OpenGL works, but
  Metal would be the long-term backend there.
