# Spike: the world drawn by the 3DS GPU

**Question (2026-12-04):** can the PICA200 (through citro3d) draw the world itself, each
item's sprite frame as a textured quad in display-list order, instead of the CPU blitter
drawing palette indices that the GPU then only expands (`top_screen_gpu.hpp`)?

**Answer: go.** On a classic 3DS the GPU draws a whole frame of the 800×480 view in
14.6–16.0 ms, filtered down to 400×240, or in 8.0–8.3 ms at 400×240 straight. Either runs
beside the CPU. The CPU's part (vertices, commands, palette tables) is about 1.5 ms,
where the blitter takes 16.6 ms today. The palette lookup that the PICA lacks works
through the fragment lighting's tables: every colour comes out exact except those with a
component of 255, which come out at 254. The 400×240 picture is the software picture
(`Surface8::half`) to within that level; the 800×480 one is the full software picture
filtered 2×2. **Estimated CPU frame on a classic 3DS: about 12 ms**, from about 27 ms
(see [Verdict](#verdict)). 60 fps becomes a matter of the GPU at 800×480: on the limit as
measured, and about 10 ms with tighter polygons (estimated). Real stereo doubles the GPU
time. It also needs the box faces cut on the CPU: 9–12 ms as written.

![Acid lake, a detail at 2x: the game's picture today (every other pixel, Surface8::half) | the GPU's at 800x480 filtered 2x2 (exact on the emulator)](../images/gpu-sprites-filtered.png)

## How

The display list and the software renderer stay as they are; the software renderer is
the reference. `gpusprites` (PC, `src/tools/gpusprites.cpp`) dumps a frame: the display
list (frame, place, mirrored, translucent, box heights), the frames it uses packed into
atlases, the palette, and two reference pictures. `crusader-gpusprites`
(`platform/3ds/gpusprites`) draws it on the console in nine configurations, times each
over 60 frames after 20, and scores its pictures against the references.

- **Atlases:** the frames packed on shelves into 1024-wide pages (the PICA's largest
  side), each texel the palette index (L8, 1 byte). Index 0 is transparent: the colour 0
  texels (1.2 million on the five maps) are stored as 255, which no frame of maps 1, 3,
  5, 7 or 9 uses, and table entry 255 holds colour 0.
- **Index pass:** one quad per item, vertices of 12 bytes (shorts), alpha test on the
  index (the combiner's alpha from the texture's red), writing the index into a 1024×512
  RGBA8 buffer in VRAM. In display-list order, one draw per run of items on the same
  page; or **grouped**: one draw per page, the order kept by the depth test (each quad's
  depth its place in the list, a 16-bit depth buffer).
- **Lookup pass** ("resolve"): a full-screen quad reads the index buffer as the fragment
  lighting's **bump map**: `n = 2·rgb − 1` with r = g = b = the index. With the view along
  x, the reflection tables' input N·V is `2t/255 − 1`, so index t lands on table entry
  `t − 128` (signed tables). The R, G and B tables hold the palette's red, green and
  blue; the second specular colour (white) comes out of the combiner as it is.
  A palette change rebuilds the three tables (3 × 256 words) and citro3d sends them.
- **Size:** at 800×480 the transfer engine scales the 800×480 output down 2×2 into the
  framebuffer (`GX_TRANSFER_SCALE_XY`, as citro3d's antialiasing). At 400×240 the quads are
  halved and moved half a full-size pixel, so each pixel samples the frame pixel that
  `Surface8::half` keeps.
- **The alternative, colours:** RGBA5551 atlases drawn straight onto the screen's target.
  A palette cycle rewrites the texels of indices 1–14 (the cycled colours).
- **Stereo:** both eyes, each item cut into its box's faces (`Surface8::set_depth`: a
  pixel `(u, v)` from the anchor is at height `z − v − |u|/2`, at most the top), four
  convex pieces, each vertex shifted by its height (`h / 12` full-size pixels, at most
  16). Two citro3d frames a frame, one per eye, the same output target relinked.

## 1. Palette lookup

Every index 0–255 through the tables, read back (16 frames first measure which table value
gives each output level). Classic 3DS, 2026-12-04:

| Tables | Exact | 1 level off | Worst |
| ------ | ----- | ----------- | ----- |
| value `v·4096/255` (exact on the emulator) | 97 | 159 | 1 |
| values calibrated on the console | **218** | **38** | **1** |
| entries from N·V rounded instead of floored | 53–105 | 23–75 | 255 |
| view tilted (`s = 255/256`) | 30–106 | 15–76 | 255 |
| two lights (output doubled) | no better than one | | |

- **The entries are as predicted:** index t lands on entry `t − 128` (`floor(128·N·V)`)
  on the console and on the emulator; no index lands on a neighbour's entry.
- **The values are not:** the console truncates where the emulator rounds. The
  calibrated values (table value 23 gives level 1, 2063 level 128, 4087 level 254) give every level but
  255: **no table value gives 255** (4095 gives 254). The 38 indices left are exactly the
  palette's colours with a component of 255 (yellows, oranges, white: 1–16 among them),
  each shown with that component at 254. A second light, which should double the output,
  did not reach it either.
- On the emulator (Lime3DS) both value encodings are exact for all 256.

**Per-frame cost:** rebuilding the three tables and sending them is **0.67–0.91 ms** of
CPU a frame on the console (the calibrated values are a table lookup). The colour cycling
runs at 30 Hz, so that is every frame at 30 fps, every other frame at 60. A palette swap
or fade is the same cost.

**The alternative:** RGBA5551 textures cost 0.08–0.10 ms a frame for the cycled texels on
these scenes (3 and 54 texels). They lose 3 bits a channel, so the picture is 2 levels
off on average and 4 at most. They also double the texture memory (below). So the
lookup wins: exact to one level, half the memory, any palette change for 0.7–0.9 ms.

## 2. Texture memory

All frames of all shapes a map's items use (fixed and globbed; 436 shapes on map 1, where
the game holds 441), packed on shelves into 1024×1024 pages, the last page cut to the
power of two it needs:

| Map | Shapes | Frames | Mtexels | Packed | Pages | 1 B (L8) | 2 B (RGBA5551) | 4 B (RGBA8) | Cycled texels |
| --- | ------ | ------ | ------- | ------ | ----- | -------- | -------------- | ----------- | ------------- |
| 1 | 436 | 2921 | 8.94 | 95% | 9 | **9.0 MiB** | 18.0 MiB | 36.0 MiB | 132,349 (2.6%) |
| 3 | 330 | 2274 | 6.92 | 94% | 7 | **7.0 MiB** | 14.0 MiB | 28.0 MiB | 131,211 (3.5%) |
| 5 | 397 | 1730 | 7.74 | 92% | 8 | **8.0 MiB** | 16.0 MiB | 32.0 MiB | 168,803 (3.8%) |
| 7 | 466 | 1894 | 8.80 | 93% | 9 | **9.0 MiB** | 18.0 MiB | 36.0 MiB | 179,190 (3.6%) |
| 9 | 378 | 3593 | 9.93 | 95% | 10 | **10.0 MiB** | 20.0 MiB | 40.0 MiB | 151,290 (2.9%) |

**Frames in view only** (views on a 512-unit grid over the map):

| Map | Views | Mtexels in view: mean / p95 / max | New per 512-unit step: p50 / p95 / max |
| --- | ----- | --------------------------------- | -------------------------------------- |
| 1 | 3994 | 0.40 / 0.82 / 1.12 | 0.042 / 0.152 / 0.285 |
| 3 | 3208 | 0.22 / 0.52 / 0.67 | 0.008 / 0.104 / 0.196 |
| 5 | 3767 | 0.37 / 0.86 / 1.11 | 0.033 / 0.163 / 0.315 |
| 7 | 4138 | 0.27 / 0.60 / 0.84 | 0.021 / 0.106 / 0.225 |
| 9 | 2797 | 0.31 / 0.81 / 1.06 | 0.024 / 0.153 / 0.336 |

Against the memory (`baseline.md`): the game now has about 31 MiB of its 58.5 MiB heap
free, with a 4 MiB linear heap (`__ctru_linear_heap_size`). Textures must be in linear
memory or VRAM:

- **Whole-map atlases, L8: 7–10 MiB.** They fit: the linear heap grows to about 14 MiB,
  leaving about 21 MiB free. The shapes' RLE data (about 10 MiB a map) is still needed
  for clicks (`pick`) and the lighting, unless they read the atlases instead.
  RGBA5551 (14–20 MiB) would leave almost nothing; RGBA8 does not fit.
- **A cache of visible frames:** at most 1.12 Mtexels in view, so a 2 MiB cache (two
  pages) holds any view. Filling it costs: the console's straightforward swizzle into
  the PICA's tiled order took 148–157 ms a page, **0.14 µs a texel**. A step of 512
  units brings up to 0.34 Mtexels of new frames (about 47 ms, a visible hitch), against
  a 9 Mtexel whole map built once at map load (about 1.3 s, on the 2.5 s the shapes'
  reads take). Both costs would drop by decoding the RLE straight into the tiled
  order (not measured).

**Whole-map atlases at map load** is the simpler choice. The cache is the fallback for
memory.

## 3. Frame cost on the console

Classic 3DS, 2026-12-04, two frames from `gpusprites --dump`: the acid lake (map 7,
camera 35206 27078: 220 items, 96 frames, one page) and map 1 (its densest cell: 289
items, 109 frames, two pages). Milliseconds a frame, averages over 60 frames. GPU from
`C3D_GetDrawingTime`. CPU: "commands" is the citro3d calls; "vertices" is building and
flushing the vertices and indices from the item list; "palette" is the tables, or the
cycled texels.

| Configuration | Lake: GPU | CPU (commands + vertices + palette) | Map 1: GPU | CPU |
| ------------- | --------- | ----------------------------------- | ---------- | --- |
| lookup, 800×480 → 400×240, in order | **14.56** | 0.18 + 0.41 + 0.67–0.90 | **15.92–15.97** | 1.21–1.33 + 0.52 + 0.67 |
| lookup, 800×480, grouped by page | 14.55 | 0.18 + 0.42 + 0.90 | 15.84–15.85 | **0.20** + 0.57 + 0.67 |
| lookup, 400×240 | **7.96** | 0.18 + 0.54 + 0.91 | **8.32** | 1.17–1.21 + 0.66 + 0.67 |
| RGBA5551, 800×480 | 13.08 | 0.06 + 0.37 + 0.08 | 14.76–14.77 | 1.02 + 0.54 + 0.09 |
| RGBA5551, 400×240 | 9.64 | 0.06 + 0.59 + 0.08 | 10.63–10.64 | 1.03–1.24 + 0.74 + 0.09 |
| lookup pass alone (clear + lookup) | 4.19 | 0.14 | 4.19–4.20 | 0.14 |
| draws: in order / grouped | 1 / 1 | | 67 / 2 | |

The picture against the software's (|difference| per channel, 0–255; 400×240):

| Configuration | Reference | Emulator | Console |
| ------------- | --------- | -------- | ------- |
| lookup, 400×240 | `Surface8::half` | 0 (exact) | 0.00, max 1 (99.9% exact, map 1) |
| lookup, 800×480 | the full picture filtered 2×2 | 0 (exact) | lake 0.00, max 1; map 1 0.03, max 162 (99.9% exact) |
| RGBA5551, 400×240 | `Surface8::half` | 2.0, max 4 | 2.0, max 4 |
| RGBA5551, 800×480 | filtered 2×2 | 1.1–1.3, max 4 | 1.3, max 4 |

The 800×480 pictures were read back unscaled and filtered on the CPU (the reference's
own filter). Read back through the transfer engine's 2×2 scaling instead, they were 12–41
levels off on the console (and garbled on the emulator), though the screen showed them
right; see [Open](#open).

What the numbers say:

- **The GPU is bound by the pixels it fills, not the items.** The quads cover 2.34 Mpx on
  the lake and 2.55 Mpx on map 1 at 800×480: **6.1–6.6 times the screen**, transparent
  corners included. Without the lookup pass (4.2 ms) the index pass takes about 10.4 ms
  for 2.34 Mpx: about 225 million fragments a second, close to one a clock. At 400×240
  the fragments are a quarter but the time is not: texture reads at every other texel
  (RGBA5551 at 400×240 is slower than at 800×480 per fragment).
- **Grouping by page cuts the commands from 1.2–1.3 ms to 0.2 ms** on map 1 (67 draws to
  2), at no GPU cost, with the same picture.
- **The lookup pass costs 4.2 ms** at 800×480 (the clear and 384,000 lit fragments), about
  1 ms at 400×240. So the lookup costs the GPU about 1.5 ms over RGBA5551 at 800×480.
  At 400×240 it is cheaper than RGBA5551 (1-byte texels).
- **Tighter polygons** would cut the fill. The frames' convex hulls cover 1.26 Mpx (lake)
  and 1.53 Mpx (map 1) instead of 2.34 and 2.55 (the opaque pixels: 1.18 and 1.43): **about
  45% less**. Estimated lookup at 800×480: about 4.2 + 5.7 = 10 ms on the lake (not
  measured).

## 4. Real stereo

Both eyes, the box faces cut on the CPU each frame (four pieces an item, about 16
vertices an item), the left eye as today's picture and the right one shifted per vertex:

| Configuration | Lake: GPU | CPU (commands + vertices) | Map 1: GPU | CPU |
| ------------- | --------- | ------------------------- | ---------- | --- |
| lookup, 800×480 | 30.34–30.41 | 0.29 + 9.07 | 34.32–34.40 | 2.26–2.35 + 11.83 |
| lookup, 400×240 | 16.06–16.19 | 0.29 + 9.15 | 17.70–17.72 | 2.21–2.25 + 11.85 |
| RGBA5551, 800×480 | 26.46–26.59 | 0.12 + 9.17 | 30.81–30.84 | 2.06–2.19 + 11.88 |

- **The GPU time doubles**, as it should: 30 fps in stereo at 800×480 (with the tighter
  polygons, about 20 ms, estimated), 60 fps at 400×240 just out of reach.
- **Cutting the faces costs 9–12 ms of CPU**: floating-point clipping in four passes per
  item, written for clarity. The pieces only depend on the item's box and frame, so they
  could be cut once per frame, in fixed point, or for the faces alone (the parts of a
  sprite above its top or beside its faces are few). Not measured.
- The right eye looks right on the emulator: walls stand out from the floor, no cracks
  between the pieces.

## Verdict

**Go on a GPU world renderer.** The method holds: the lookup is exact to one level (254
for 255), the order is the display list's (or the depth test's), the picture is the
software one. The costs are where they can be paid:

**Estimated CPU frame on a classic 3DS** (game thread, from `baseline.md`'s 27 ms):

| Part | Today | GPU world |
| ---- | ----- | --------- |
| update (kernel, scenery, audio) | 2.9 | 2.9 |
| display list | 6.6 | 6.6 |
| clear + draw | 16.9 | — |
| overlays (status bar, cursor, messages) | 0.6 | 0.6 (as a small picture or quads; not measured) |
| vertices + commands (grouped) | — | 0.6–0.8 |
| palette tables (every frame at 30 fps) | — | 0.7–0.9 |
| **total** | **about 27** | **about 12** |

The second core's palette expansion of the whole picture (`display.md`) goes as well.
The GPU runs beside the CPU: 14.6–16.0 ms at 800×480 filtered, 8.0–8.3 ms at 400×240.

- **30 fps:** certain, at 800×480 filtered, with room for the lighting's GPU passes.
- **60 fps on a classic 3DS:** the CPU's 12 ms fits a 16.7 ms frame if the game's update
  can run per frame. The GPU fits at 400×240 (8 ms). At 800×480 it fits only with the
  tighter polygons (about 10 ms, estimated); as measured (14.6–16.0) it is on the limit.
- **Stereo:** at 30 fps, once the face cutting is cheaper.

**The even view goes with the filtered picture.** `cfc5e2e` keeps the view's corner at
even pixels on a half-resolution screen (`World::set_view_size`'s `even_view`), so that
the rope floors stop flickering as the half picture swaps which pixels it keeps. The
800×480 filtered picture draws every pixel, so it has nothing to swap: drawn that way the
view can move a pixel at a time (half a screen pixel, smoother scrolling) and
`even_view` stays off. At 400×240 straight the GPU samples as `Surface8::half` does,
so the even view stays.

Suggested order: GPU world at 800×480 filtered at 30 fps (grouped draws, whole-map L8
atlases, the lookup with calibrated tables); then the tighter polygons; then 60 fps;
then stereo.

## Open

- **Level 255.** The console's tables top out at 254 (38 colours, one channel each, 1
  level off). A combiner stage after the lookup could add the missing level for the
  colours that need it. A second light did not help. Probably invisible: the palette is
  6-bit, 255 and 254 are the same VGA level.
- **A few pixels wrong at 800×480 on the console** (map 1: 0.1% of pixels, up to 162
  levels): not at 400×240, not with RGBA5551, not on the emulator. Likely the lookup
  pass's texture coordinates, far into the 1024-wide index buffer, landing on a neighbour
  pixel. Try a half-texel bias, or two quads (left and right halves).
- **The transfer engine's 2×2 scaling read back into memory** disagreed with the CPU's
  filter on the console (12–41 levels) and hung the console when waited on into RGB8
  (`C3D_SyncDisplayTransfer` with `GX_TRANSFER_SCALE_XY`), yet the screen, fed by
  citro3d's own (unwaited) transfer, looked right. Compare a photo of the screen, or read
  back the framebuffer after the swap.
- **Translucency:** neither scene has a translucent item (windows, force fields). The
  xform tables are not alpha blends: the best fit is 18 levels off (rms). With an index
  buffer, translucent pixels (colours 8–14 of translucent shapes) could be drawn after
  the lookup, blended in RGB, kept to their place in the order by the depth test;
  or looked up through a second table indexed by (colour, destination). Untested.
- **Tighter polygons** (convex hulls, or per-row spans as `pica-lighting.md`'s
  rectangles): 45% less fill by count, not measured on the GPU. More vertices.
- **Mirrored items:** none in either scene. Mirroring is the texture coordinates
  swapped (`build_quads`); checked only by reasoning.
- **The 3D lighting** (`pica-lighting.md`) needs the fragment lighting too. The lookup
  pass would become two passes (lookup, then lighting over the result), or the lighting's
  gamma pass would multiply in the lookup's output. Not tried.
- **Overlays** (status bar, cursor, messages, weapon overlays drawn with items): as quads
  of their own frames, or the software drawing a small picture over the GPU's.
- **A New 3DS run**, for the stereo and the 800×480 at 60 fps.

## Gotchas found on the way

- **The console truncates the lighting tables' output, the emulator rounds.** Values that
  are exact on Lime3DS are 1 level low for 159 of 256 indices on the console. Measure the
  table value for each level on the console (16 frames show all 4096) and use those.
- **`C3D_SyncDisplayTransfer` with `GX_TRANSFER_SCALE_XY` into RGB8 hung the console**
  twice: into the framebuffer (in the call), and into linear memory (it returned, and the
  next configuration hung). Into RGBA8 it returned, with a wrong picture. Lime3DS
  garbles the scaled readback into memory.
- **VRAM is 6 MiB:** the index buffer (2 MiB), its 16-bit depth (1 MiB), an 800×480
  output (1.5 MiB) and a 400×240 one left no room for a second 800×480 output (citro3d
  returned no target). Stereo
  draws the eyes in turn into one target, relinked to the left or right framebuffer after
  `C3D_FrameBegin` (the last frame's transfer is done by then).
- **Depth for draw order:** a 16-bit buffer needs the places spread: `n / 32768` left
  ties (0.25% of pixels wrong); `n / 1024` is exact. The sign that works with
  `Mtx_Ortho(…, 1, −1, true)` is `GPU_GREATER` with depth growing along the list.
- **Index 0 is transparent:** the frames' colour 0 texels are stored as an index no frame
  uses (255), whose table entry holds colour 0. Index 255 is unused on all five maps.
- Turning on a second light needs the lights' registers marked dirty
  (`C3DF_Light_Dirty`), as `pica-lighting.md` found for the item pass.

## Reproduce

```sh
cmake --build build --target gpusprites
./build/gpusprites data --atlas 1 3 5 7 9                                # texture memory
./build/gpusprites data 7 35206 27078 --dump /tmp/lake.bin --ref /tmp/lake   # frame + references
./build/gpusprites data 1 --dump /tmp/map1.bin --ref /tmp/map1
cmake -S platform/3ds/gpusprites -B build-3ds-gpusprites -DCMAKE_TOOLCHAIN_FILE=$DEVKITPRO/cmake/3DS.cmake \
      "-DGPUSPRITES_SCENES=/tmp/lake.bin;/tmp/map1.bin"
cmake --build build-3ds-gpusprites                  # .3dsx, and a 3.6 MB CIA with the scenes
platform/3ds/gpusprites/run-emu.sh /tmp/lake.bin /tmp/map1.bin   # Lime3DS, hidden
./build/gpusprites --score /tmp/map1-half.ppm out-1-1.ppm        # a picture against a reference
```

The spike writes `stats.txt`, `lut.txt` and `out-S-C.ppm` to `sdmc:/3ds/gpusprites/` and
shows the same on the bottom screen; START quits. `mode.txt` there selects variants of the
lookup and of the depth (see `main.cpp`).
