# Spike: the 3D lighting on the GPU world renderer

**Question (2026-12-04):** now that the GPU can draw the world (`gpu-sprites.md`), can it
also light it as `pica-lighting.md` did, without that spike's CPU cost? That spike
lit the software picture: the CPU found each item's own pixels by scanning the picture
and built rectangles over them, about 28 ms a frame on a classic 3DS.

**Answer: affordable at 30 fps at 400×240, not at 60; the console's picture is not right
yet.** The GPU draws a lit frame in 23.5–25.8 ms at 400×240 (unlit: 13.6–14.6) and 30.7 ms
at 800×480 filtered (map 1). The CPU's part for the world and its lighting is about 7 ms
(acid lake) to 14 ms (map 1), with each item's polygons built once and kept: no scan of
the picture. On the emulator the lit picture is within 0.5 levels of the model (0.8–1.2 of
upstream's lighting without shadows, bumps, smoke and halos). **On the console it is 5–10
levels off**, and on the lake the error appears in the last pass while the light and its
gamma are right; see [Open](#open).

## How

The software renderer and the display list stay as they are. `gpulight` (PC,
`src/tools/gpulight.cpp`, from `picalight` and `gpusprites`) dumps a frame: the display
list with each item's box, frame, ambient and liquid flag, the lights, the frames packed
into atlases, the liquids' glow, and references: the model (the PICA's precision) at
400×240 and at 800×480 filtered, upstream's lighting the same two ways, and the model's
light buffer and its gamma. `crusader-gpulight` (`platform/3ds/gpulight`) draws it on
the console in four passes:

1. **Index** (`gpu-sprites.md`): each item's frame a quad, L8 atlases, alpha test on the
   index, into a 1024×512 buffer of palette indices, at 800×480 or 400×240.
2. **Light**, into a 512×256 light buffer (400×240 used) cleared to the ambient: each
   item's polygons, `picalight`'s: a billboard through the box's centre over its sprite,
   the box's top, +x and +y faces over it, each with its lighting-space point (affine
   over the polygon: exact) and normal. Lit by the fragment lighting: the item's 8
   strongest lights (chosen each frame on the CPU, the same as the PC's for every item),
   the distance table, spotlights, the ambient per draw, the liquids' glow added by the
   first combiner. An **alpha test on the item's frame** keeps each item to its own
   pixels, and the **depth test** (each item's place in the list) keeps the last drawn on
   top, so the draws can be grouped: one per set of lights, ambient, liquid flag and atlas
   page. Each light-buffer pixel samples the view where `Surface8::half` does.
3. **Gamma**, 400×240: the light buffer read as a bump map, three directional lights
   along x, y and z, each its channel's specular colour, the D0 table on L·N holding
   `(4t)^(1/2.2) / 2`. (The lighting spike's R, G, B tables give the same; they are the
   lookup's, so they would be sent twice a frame.)
4. **Lookup**, onto the screen's target: the index buffer read as a bump map gives each
   pixel's colour at light 1 (`gpu-sprites.md`), times the gamma'd light ×2 (combiner).
   At 800×480 each 2×2 block shares one light-buffer pixel.

The CPU each frame: the palette tables, the lights of each item, the groups, the light
pass's index lists, the index pass's quads, the commands.

## Results

Classic 3DS, 2026-12-04, three runs. The acid lake (map 7, camera 35206 27078: 220
items, 18 lights, one atlas page) and map 1 (its densest cell: 289 items, 30 lights, two
pages). Milliseconds a frame, averages over 60 frames.

### The GPU

| Configuration | Lake | Map 1 |
| ------------- | ---- | ----- |
| unlit, 800×480 (index, empty light buffer, gamma, lookup) | 18.09 | 19.47 |
| unlit, 400×240 | 13.55–13.59 | 14.60–14.62 |
| lit, 800×480, polygons over each other | 33.25 | 36.25 |
| lit, 400×240, polygons over each other | 28.73 | 31.21 |
| lit, 400×240, **no polygon over another** (partition) | **23.45–23.48** | **25.80** |
| lit, 800×480, partition | (scrolled off) | **30.65** |
| lit, 400×240, partition, light buffer at 200×120 | 18.69 | 20.57 |

- **The light pass costs 10–11 ms** with the partition (16.6 ms with polygons over each
  other: the billboard under the faces is lit twice). The fragment lighting runs on
  every fragment the polygons cover, the alpha test throws away those of other items
  afterwards: the item's whole sprite is lit, not only what shows.
- **A 200×120 light buffer saves only 5 ms** (a quarter of the fragments): about 9 ms of
  the light pass is fixed (218 draws on map 1, 113 light-slot updates, 12,000 vertices).
  It costs accuracy (below).
- **The rest is the price of lighting at all:** the unlit configurations are 5.5–6.3 ms
  over `gpu-sprites.md`'s (8.0–8.3 at 400×240, 14.6–16.0 at 800×480): the gamma pass, the
  light buffer's clears, the lookup's second texture, larger vertices.

### The CPU

| Part | Lake | Map 1 |
| ---- | ---- | ----- |
| choosing each item's lights, grouping | 3.05–3.12 | 5.21–5.32 |
| polygons, built every frame (overlapping / partition) | 19.67–20.02 / — | 25.86–26.11 / 56.13 |
| polygons kept: the light pass's index lists | 0.93 + 0.85 | 1.20 + 1.09 |
| the index pass's quads | 0.56–0.71 | 0.57–0.69 |
| commands | 1.57–1.61 | 5.14–5.37 |
| **total with the polygons kept** | **about 7** | **about 13.5** |

Plus the palette tables (0.7–0.9 ms, `gpu-sprites.md`).

- **Building the polygons every frame is out of the question** (20–56 ms: `picalight`'s
  float clipping, nine clips an item for its box). Kept, they cost nothing: an item's
  polygons only change when it moves or changes frame. In the game they would be built
  when an item enters the view or moves, and kept with it.
- **The commands grow with the light sets:** map 1 has 218 draws (sets of lights ×
  atlas pages) and 113 light-slot updates. Fewer, larger sets (lights merged per room)
  or a hand-built command list would cut them.
- `std::fmin`/`std::fmax` are library calls with devkitARM: choosing the lights with them
  cost 7–16 ms in the emulator, 1.7–3.1 with plain comparisons.

### The picture

|                                        | Emulator: vs model | vs upstream | Console: vs model | vs upstream |
| -------------------------------------- | ------------------ | ----------- | ----------------- | ----------- |
| lake, lit 400×240                      | 0.51 | 0.80 | 10.05–10.29 | 10.26–10.52 |
| lake, lit 800×480                      | 0.45 | 1.50 | 9.84–10.14 | 10.50–10.80 |
| map 1, lit 400×240                     | 0.51 | 1.21 | 5.16–5.18 | 5.67–5.73 |
| map 1, lit 800×480                     | 0.43 | 1.90 | 4.78–4.85 | 5.84–5.94 |
| lit 400×240, light buffer at 200×120   | 2.0–2.9 | 2.7–3.1 | 6.3–11.5 | 6.8–11.7 |

Mean |difference| per channel (0–255), 400×240 (800×480 filtered 2×2). Upstream: its
lighting without shadows, bumps, smoke and halos, as `pica-lighting.md`.

The passes read back on the console, against the model:

| | Light buffer | Gamma'd light |
| - | ------------ | ------------- |
| lake | 0.28 (p95 2) | 0.59–0.87 (p95 2–3) |
| map 1 | 1.03 (p95 6) | 2.06–2.35 (p95 11–12) |

- **The emulator is right everywhere:** each pass within 0.05 of the model.
- **On the console the error is not in the lighting of the lake:** its light buffer and
  gamma are within a level of the model, and the final picture is 10 levels off. So the
  last pass (the lookup times the gamma'd light) behaves differently on hardware. The
  lookup alone is right on the console (`gpu-sprites.md`); what is new here is the second
  texture (unit 1, the gamma'd light, its coordinates from the place) and the combiner
  multiplying it. Not found yet.
- **Map 1's light buffer is a level off** (p95 6), where the lake's is not. Half a level
  added to the ambient (the console truncates where the model rounds) changed nothing;
  half a level added to the gamma table brought the gamma from 2.35 to 2.06 and 0.87 to
  0.59.
- **The gamma through D0 is as good as through the R, G, B tables** (the same numbers on
  the console), which frees those for the lookup.
- **Each 2×2 block sharing a light** (800×480) costs about half a level against upstream
  on the emulator (1.5–1.9 instead of 0.8–1.2): the light of an item's edge pixel spills
  onto its neighbours.

## Verdict

**The GPU world makes the lighting affordable on a classic 3DS at 30 fps, at 400×240.**

| ms a frame (classic 3DS) | Unlit (`gpu-sprites.md`) | Lit, 400×240 | Lit, 800×480 |
| ------------------------ | ------------------------ | ------------ | ------------ |
| GPU | 8.0–8.3 | 23.5–25.8 | 30.7 (map 1) |
| CPU: world and light (polygons kept) | about 1.5 | 7–13.5 | 7–13.5 |
| CPU: the game's own (update, display list, overlays) | about 10 | about 10 | about 10 |

- **30 fps at 400×240 lit:** the GPU (24–26 ms) and the CPU (17–24 ms) both fit a 33 ms
  frame, side by side.
- **800×480 filtered and lit:** the GPU (31 ms) is on the limit of 30 fps.
- **60 fps lit:** no. The light pass alone is 10–11 ms of GPU; with the rest the GPU
  needs 24+ ms. A New 3DS has the same GPU.
- **Not yet shippable:** the console's picture must match the model first (Open). On the
  console it is 5–10 levels off; the emulator is 0.5.

Suggested order: the GPU world unlit first (`gpu-sprites.md`); the lighting as an option
at 30 fps once the console's picture is right.

## Open

- **The console's last pass:** read back the index buffer and the lookup alone (no light)
  in the same run; draw the lookup pass with the gamma'd light on unit 1 replaced by a
  constant, then by the light buffer itself; compare the output pictures (`out-S-C.ppm`,
  `light-S-C.ppm`, `gamma-S-C.ppm` on the SD card) with the model's pixel by pixel. The
  lake's large liquids (glow) are where the difference is largest.
- **Map 1's light buffer**, a level off on the console only: the distance or spot tables'
  precision (truncated), the lights' 8-bit colours.
- **The fixed 9 ms of the light pass:** fewer draws (lights grouped per room), fewer
  vertices (the partition doubled them), a hand-built command list.
- **The polygons in the game:** built when an item enters the view or moves (`picalight`'s
  clipping costs about 90 µs an item on the console as written), kept with the item.
- **Shadows, bumps, smoke and halos** (upstream's lighting beyond the "core"), as in
  `pica-lighting.md`.
- **The colour-cycled pixels** are lit here; upstream shows them at light 1 (a handful of
  pixels in these scenes: up to 255 levels off on 2–13 pixels).

## Gotchas found on the way

- `std::fmin` / `std::fmax` are calls with devkitARM's newlib: 4–5x slower than
  comparisons in a hot loop. `-fno-math-errno` makes `sqrt` an instruction.
- The console was about twice the emulator's time for the polygons (20 ms against 10).
- **Three lighting environments in one frame** (light, gamma, lookup) work as two did in
  `pica-lighting.md`: bind each with its registers marked dirty, give each its own tables
  (D0 for the gamma, R, G, B for the lookup, distance and spot per light for the
  light pass). A table two environments share must be set again (`C3D_LightEnvLut`)
  before each.
- One vertex format (20 bytes) and one shader for all four passes; a vertex buffer per
  pass (`BufInfo` set before each), so that indices stay 16-bit.
- Light buffer readback: rows from the bottom (`row = 255 − y`), as the index buffer.

## Reproduce

```sh
cmake --build build --target gpulight
./build/gpulight data 7 35206 27078 --out /tmp/lake --dump /tmp/lake.bin
./build/gpulight data 1 --out /tmp/map1 --dump /tmp/map1.bin
cmake -S platform/3ds/gpulight -B build-3ds-gpulight -DCMAKE_TOOLCHAIN_FILE=$DEVKITPRO/cmake/3DS.cmake \
      "-DGPULIGHT_SCENES=/tmp/lake.bin;/tmp/map1.bin"
cmake --build build-3ds-gpulight                 # .3dsx, and a 6 MB CIA with the scenes
platform/3ds/gpulight/run-emu.sh /tmp/lake.bin /tmp/map1.bin   # Lime3DS, hidden
```

The spike writes `stats.txt` and the pictures (`out-S-C.ppm`, `light-S-C.ppm`,
`gamma-S-C.ppm`) to `sdmc:/3ds/gpulight/`; START quits.
