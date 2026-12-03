# PC baseline for the 3DS port

Measured 2026-11-12 on upstream `a73ac25` with `build/bench` (`src/tools/bench.cpp`), a
Release build, data from the GOG `GAME.GOG` image (English 1.01). The bench starts a new
game, skips the briefing, then plays the first map for 1800 frames (30 s at 60 Hz),
timing `Game::update` and `Game::render` separately.

```sh
./build/bench data --frames 1800 --walk
./build/bench data --frames 1800 --fire
./build/bench data --frames 1800 --walk --size 400x240
```

Host: AMD Ryzen 9 5900X (up to 4.9 GHz), one thread.

## Results

| Run | update mean / p95 | render mean / p95 | items drawn | peak RSS |
| --- | ----------------- | ----------------- | ----------- | -------- |
| walk, 640×480 | 31 µs / 42 µs | 1.65 ms / 1.69 ms | 217 | 68.4 MiB |
| fire, 640×480 | 33 µs / 44 µs | 1.71 ms / 1.77 ms | 216 | 68.4 MiB |
| walk, 400×240 asked | 33 µs / 45 µs | 1.70 ms / 1.80 ms | 217 | 69.3 MiB |

Loading a new game takes about 45 ms; peak RSS right after loading is 58 MiB.

## Findings

**Rendering is the whole frame budget.** Game logic and Usecode cost about 2% of a
frame; rendering about 98%. Under callgrind (300 frames), `ShapeFrame::draw`
(`src/core/shape.cpp`) is 87% of all instructions executed, `build_display_list` 4%,
draw-order comparison under 1%. That is roughly 24 million instructions per frame in the
sprite blitter alone.

**On a classic 3DS that is too slow, by an estimated 3–6×.** The ARM11 at 268 MHz
retires very roughly 130–220 million instructions a second on code like this, so the
blitter alone would take about 110–180 ms a frame: 5–9 fps. This is an estimate from
x86 instruction counts, not a measurement; the bench on the console will replace it.
The blitter has obvious headroom: it decodes and bounds-checks every pixel, decodes rows
that are off screen, and does not copy runs in bulk. Speeding it up helps every platform,
so it is an upstream candidate.

**Memory is over budget, mostly from one file.** Peak RSS is about 69 MiB against the
classic 3DS's roughly 64 MiB for an application, and the RSS includes the C++ runtime and
the binary. The archives read whole into memory account for about 48 MiB of it:
`SHAPES.FLX` 40.3 MiB, `SOUND.FLX` 4.3 MiB, `FIXED.DAT` 3.6 MiB. Loading shapes on demand
with a fixed-size cache is the first memory task.

**The view cannot be smaller than 640×480.** Asking for 400×240 still renders a 640×480
picture: `Game::render` treats 640×480 as the minimum. The 3DS top screen is 400×240, so
the port needs a decision: scale the 640×480 picture down (0.5× gives 320×240 with black
bars; anything else is not a whole fraction), or show a 400×240 window of the world,
which changes what the player sees, and the combat area (640×480 around the camera) would
then reach off screen.

## Classic 3DS probe

Measured 2026-11-18 with `platform/3ds/probe`, installed as a CIA (64 MB system mode) with
the game data, movies left out, in its RomFS. Luma3DS, classic 3DS.

| Measure | Result |
| ------- | ------ |
| Application memory | 64 MiB, all handed to the heaps at start-up |
| Linear heap free | 30.5 MiB |
| Largest single `malloc` | 31.25 MiB |
| `std::filesystem` on newlib | works (lists `STATIC`) |
| RomFS sequential read, 256 KiB blocks | 8.65 MiB/s |
| RomFS random read, 4 KiB | 8.23 ms |
| RomFS random read, 64 KiB | 16.96 ms |
| RomFS random read, 256 KiB | 35.63 ms |

**Memory is split in two halves.** libctru gives the 64 MiB to a linear heap (memory the
GPU can read, for framebuffers and textures) and the ordinary `malloc` heap, about 31 MiB
each. The engine's 69 MiB on PC does not fit in either half. The split is a choice:
a program can set `__ctru_linear_heap_size`, and a 400×240 game picture needs only a few
MiB of linear memory, so the `malloc` heap can grow to about 55 MiB in the 64 MB mode.
The CIA's 80 MB and 96 MB system modes add more, at the cost of system features.

**Every read costs about 8 ms before any data moves.** The random reads fit
*time ≈ 7.7 ms + size ÷ 9 MiB/s*. Small reads waste almost all their time: 4 KiB reads
deliver 0.5 MiB/s, 256 KiB reads 7 MiB/s. Loading single shapes from the file while
playing would stall (100 shapes ≈ 0.8 s). Shapes must be read in few, large, sorted
requests: the shapes a map uses at map load, the rest in bulk or on a loading screen.
Loading all of `SHAPES.FLX` (40.3 MiB) would take about 5 s, but does not fit in memory.

The probe also reads from `sdmc:/3ds/crusader/data` when that folder exists; it was
absent, so SD card files outside the CIA are not measured yet.

## Classic 3DS bench

Measured 2026-11-18 with `platform/3ds/bench`: the same loop as `build/bench`
(`src/tools/bench_run.cpp`), 600 frames at 640×480 with the player walking, Release build
(devkitARM GCC 16.1, `-O2`). Installed as a CIA (64 MB system mode) with the game data,
movies left out, in its RomFS. `__ctru_linear_heap_size` set to 4 MiB, which gave a
`malloc` heap of 58.5 MiB.

| Measure | Classic 3DS | PC (walk, 640×480) | Ratio |
| ------- | ----------- | ------------------ | ----- |
| update mean / p95 | 7.13 ms / 7.49 ms | 31 µs / 42 µs | ~230× |
| update max | 93.3 ms | | |
| render mean / p95 | 169.5 ms / 170.0 ms | 1.65 ms / 1.69 ms | ~100× |
| items drawn | 216 | 217 | |
| load (new game) | 6.8 s | 45 ms | |
| heap after load / peak | 52.5 MiB / 55.3 MiB | 58 / 68.4 MiB RSS | |
| Usecode faults | 0 | 0 | |

**The engine runs correctly on the console, at about 5.6 fps.** A frame takes about
177 ms, 96% of it rendering. The earlier estimate of 110–180 ms for the blitter held.
No Usecode faults, and the same number of items is drawn as on PC.

**Rendering must get about 6.5× faster for 30 fps.** At 30 fps a frame has 33 ms; update
takes 7 ms of it, which leaves 26 ms for rendering, against 170 ms now. 60 fps would
need rendering under 10 ms (17×) and is not a goal yet. Drawing a 400×240 view instead
of 640×480 would cut the pixels to under a third.

**Game logic is no longer negligible.** At 7 ms, update is 43% of a 60 fps frame and 21%
of a 30 fps one. Its ratio to the PC (230×) is worse than rendering's (100×), so it is
worth profiling once rendering is fixed.

**The memory fits, with 3 MiB to spare.** The peak of 55.3 MiB is below the 58.5 MiB heap,
because the 4 MiB linear heap freed most of the 64 MiB. The margin is too thin for audio,
movies and a real display, so loading shapes per map is still needed.

**Saving must go elsewhere.** The game autosaves into `<data>/SAVEGAME`, which is
read-only in RomFS. The write failed at about frame 60; that frame is the 93 ms update.
The port needs a save folder on the SD card.

**Loading takes 6.8 s**, mostly reading `SHAPES.FLX` (40.3 MiB) whole, at the 8.65 MiB/s
measured by the probe.

## Classic 3DS bench, faster blitter

Measured 2026-11-18, same build and run as above plus the `ShapeFrame::draw` rewrite
(clipping once per call, whole runs copied or filled). Its output is pixel-identical to
the old blitter (`e2e/shape_draw_tests.cpp`, 2.8 million draws).

| Measure | Old blitter | New blitter | |
| ------- | ----------- | ----------- | - |
| render mean / p95 | 169.5 ms / 170.0 ms | 52.6 ms / 53.0 ms | 3.2× faster |
| update mean / p95 | 7.13 ms / 7.49 ms | 7.13 ms / 7.47 ms | |
| frame (update + render) | 176.7 ms, 5.7 fps | 59.7 ms, 16.8 fps | |
| peak heap | 55.3 MiB | 55.3 MiB | |

On PC the same change made rendering 4.1× faster; the console gained 3.2×, short of the
estimated 40 ms. For 30 fps rendering must still get about 2× faster (26 ms). The
blitter is now about 40% of the work on PC, so the rest of the render path
(`build_display_list`, the screen clear, the shape cache) matters as much as the blitter,
and drawing a 400×240 view instead of 640×480 is the largest remaining lever.

## Classic 3DS bench, shapes read per map

Measured 2026-11-18, same run as above with `Game`'s `stream_shapes` on: `SHAPES.FLX` is
no longer read whole; when a map loads, the shapes of its items, its globs and the items
already in the world are read in merged requests and the others freed. Saves now go to
`sdmc:/3ds/crusader/SAVEGAME`. On PC the same option keeps every frame identical through
two map changes (`e2e/shape_stream_tests.cpp`) and lowers peak RSS from 68.4 to 41.3 MiB.

| Measure | Whole file | Per map | |
| ------- | ---------- | ------- | - |
| heap after load / peak | 52.5 / 55.3 MiB | 11.8 / 26.9 MiB | 28 MiB freed |
| shapes held | (all, 40.2 MiB) | 441, 9.7 MiB | |
| shape file reads / one by one | | 75 / 2 | |
| load (`Game` construction) | 6.8 s | 3.0 s | |
| render mean / p95 | 52.6 / 53.0 ms | 53.1 / 54.1 ms | |
| update mean / max | 7.13 / 94 ms | 7.51 / 187 ms | |

**The engine now uses under half the heap.** About 31 MiB of the 58.5 MiB heap is free
for audio, movies and the display.

**The map's shapes are read outside `load_ms`.** The first map loads in the first game
update, before the timed frames, so the 75 reads (about 9.7 MiB) are in neither number.
From the probe's read model they take about 1.7 s; a loading screen will need to cover
them at every map change.

**The autosave now succeeds and costs a frame of about 190 ms.** There is no "cannot
write" message any more, and the slowest update (187 ms) is most likely the autosave
writing its 255 KiB to the SD card. It will need hiding (a later frame, or a thread).

## Classic 3DS bench, the 800×480 view

Measured 2026-11-19: the view chosen in `display.md`, 800×480 shown at half size, with
shapes per map and three changes that cut the display list's work on PC (shape cache as
an array, one flat dependency array, the item table walked directly). On PC those
changes lowered render at 800×480 from 497 to 424 µs, all frame hashes unchanged.

| Measure | 640×480 (before) | 800×480 |
| ------- | ---------------- | ------- |
| render mean / p95 | 53.1 / 54.1 ms | 65.2 / 65.5 ms |
| update mean / p95 / max | 7.5 / 7.6 / 187 ms | 7.6 / 8.0 / 151 ms |
| items drawn | 216 | 260 (of 8371 in the world) |
| heap peak | 26.9 MiB | 27.0 MiB |
| Usecode faults | 0 | 0 |

**The larger view costs what its size predicts; the PC savings did not show.** 800×480
draws 1.2× the items and renders 1.23× slower, so the 15% the display-list changes saved
on PC is not visible here: on the console the blitter, which is bound by memory, must
outweigh the display list more than on PC. A breakdown by render phase on the console
is needed before more optimising.

**The autosave fails when its slot exists.** Saves are written to `SAVEGAME.n.tmp` and
renamed over `SAVEGAME.n`; the 3DS file system refuses to rename onto an existing file,
so the second run's autosave failed (the first one, with no file there, succeeded).

The top screen showed the last frame at half size, as the port will look.

## Classic 3DS bench, time by phase

Measured 2026-11-19, the same 800×480 run with `Game`'s profiling clock set (milliseconds
per frame, averaged over 600 frames; read from a photo of the screen). The autosave now
succeeds with a slot already on the SD card: no rename error, and the slowest update
(179 ms) is the save being written.

| Phase | Classic 3DS | PC | Ratio |
| ----- | ----------- | -- | ----- |
| update: kernel (processes, usecode) | 0.72 | 0.005 | ~140× |
| update: scenery animation (`animate_items`) | **5.92** | 0.020 | ~300× |
| update: audio mixing | ~0.37 | 0.007 | ~50× |
| render: clear | 0.99 | 0.005 | ~200× |
| render: display list | **14.76** | 0.134 | ~110× |
| render: draw | **34.76** | 0.240 | ~145× |
| render: overlay (sprites, status bar, pickups) | **~7.99** | 0.027 | ~300× |
| render: outside `render_view` | ~6.8 | ~0.015 | |
| update / render mean | 7.46 / 65.3 | 0.034 / 0.42 | |

**Walking every item is what the classic 3DS does worst.** Both `animate_items` (scenery,
every tick) and the display list (every frame) visit all 8371 items of the world through
a hash map, to act on a few hundred. On PC that is cheap; on the console, with no L2
cache and slow memory, it costs about 20 ms a frame between them, almost a third of the
frame.

**The status bar and the cursor cost about 15 ms.** With a screen larger than 640×480,
`Game::draw_window` copies a 640×480 block out of the screen, draws into it and copies it
back, and does so twice a frame (status bar, then cursor and messages): about 1.2 MB of
copying for a few small pictures.

**The blitter is half the frame** (35 ms), the part the half-resolution drawing targets.

## Classic 3DS bench, overlays in place and items indexed by id

Measured 2026-11-19, the same run after two changes, both with every frame hash
unchanged on PC: the status bar, cursor and messages draw straight into the screen
(`Surface8::window`) instead of a 640×480 copy out and back, and the world indexes its
items by id in an array beside its hash map.

| Phase (ms per frame) | Before | After |
| -------------------- | ------ | ----- |
| update: kernel / scenery / audio | 0.72 / 5.92 / ~0.37 | 0.64 / 4.00 / 0.37 |
| render: clear / list / draw | 0.99 / 14.76 / 34.76 | 0.99 / 15.45 / 35.02 |
| render: overlay | ~7.99 | 1.30 |
| render: outside `render_view` | ~6.8 | ~0.1 |
| **update / render mean** | **7.46 / 65.3** | **5.44 / 52.9** |

**A frame now takes about 58 ms, 17 fps at 800×480** (from 73 ms, 14 fps). The copies
around the overlays are gone (14 ms), and the scenery is 2 ms cheaper.

**The display list did not get faster, and the scenery still costs 4 ms.** Both still
touch every one of the 8371 items, and the items sit in hash-map nodes scattered through
memory: each visit is a cache miss, whether it is found through the hash map or the new
index. The fix is to visit fewer items: the scenery only animates items in the fast area,
and the display list only draws items near the view.

## Classic 3DS bench, drawing at half resolution

Measured 2026-11-19: the same 800×480 run drawn straight into a half-resolution screen
(`Surface8::half`): the blitter decodes only the lines on even rows and writes every
other pixel, marks, casings and the status bar write only stored pixels. The picture is
exactly the full one with every other pixel kept (`e2e/shape_draw_tests.cpp`: every
frame at every placement; `e2e/half_render_tests.cpp`: 1360 frames of two games in
lockstep). Two builds of it were run: `-O2`, and `-O3` with link-time optimisation.

| Phase (ms per frame) | Full size | Half, `-O2` | Half, `-O3` + LTO |
| -------------------- | --------- | ----------- | ----------------- |
| render: clear | 0.99 | 0.25 | 0.25 |
| render: display list | 15.45 | 15.46 | ~15.6 |
| render: draw | 35.02 | **17.11** | ~17.05 |
| render: overlay | 1.30 | 0.58 | ~0.58 |
| update: kernel / scenery / audio | 0.64 / 4.00 / 0.37 | 0.64 / 4.00 / 0.37 | 0.60 / ~4.0 / ~0.37 |
| **render / update mean** | **52.9 / 5.4** | **33.5 / 5.4** | **33.6 / 5.5** |

**A frame now takes about 39 ms, 26 fps at 800×480** (from 58 ms, 17 fps). Drawing the
sprites costs half what it did: writing a quarter of the pixels halves it, the RLE
decoding of each visible line remains.

**`-O3` and link-time optimisation gain nothing:** both builds are within noise of each
other. The build stays at `-O2`.

**The display list is now as costly as drawing** (15.5 ms against 17.1), nearly all of it
visiting the world's 8371 items to draw 260. It is the next target, then the scenery's
4 ms.

## Classic 3DS bench, display list from the cells near the view

Measured 2026-11-19: the half-resolution run with the display list visiting only the map
cells whose items can reach the view, using the reach bound computed when the CIA is
built (`shape_reach`, `STATIC/SHAPES.REACH`). The lists are the same as from every item
(`e2e/display_list_tests.cpp`: 2200 lists during play, 4848 views swept over two maps).

| Measure | Every item | Near cells |
| ------- | ---------- | ---------- |
| items visited per frame | 8371 | 799 |
| render: display list | 15.46 ms | **6.64 ms** |
| render: draw | 17.11 ms | 16.62 ms |
| **render / update mean** | **33.5 / 5.4 ms** | **24.2 / 5.4 ms** |

**A frame now takes about 29.6 ms: 33 fps at 800×480**, inside the 33.3 ms of 30 fps,
with little to spare (render p95 24.4 ms). From the first console run (176.7 ms a frame
at 640×480, 5.7 fps) that is six times faster, showing more of the world.

What is left, by size: drawing (16.6 ms), the display list's sorting and overlap tests
(about 6 ms), the scenery animation (4.0 ms, still visiting every item).

## Classic 3DS bench, scenery from the cells near the view

Measured 2026-11-19: the scenery animation finds the items partly on screen through the
same cells as the display list, plus the NPC slots, then animates them in id order as
before (`e2e/display_list_tests.cpp`: 1216 frames of two games in lockstep, random draws
included; `tests/world_tests.cpp`: a hand-built world where many random animations run
in the same pass and an NPC off the map lies on screen).

| Measure (ms per frame) | Every item | Near cells |
| ---------------------- | ---------- | ---------- |
| update: scenery | 4.00 | **1.49** |
| update: kernel / audio | 0.64 / 0.37 | 0.63 / 0.36 |
| **update mean / p95** | **5.44 / 5.42** | **2.91 / 2.93** |
| render mean / p95 | 24.2 / 24.4 | 24.2 / 24.4 |

**A frame now takes about 27 ms, 37 fps at 800×480**, with about 6 ms to spare at 30 fps.

The scenery's 1.5 ms left is mostly the scan of all 4096 cells and the 255 NPC slots on
every pass; computing the range of cells near the view directly would cut it further.

## Map changes

Measured 2026-12-03 on a classic 3DS, the game CIA with the movies (541 MB). At a map
change the game reads the new map's shapes from RomFS (`prepare_shapes`) inside one
update, behind the LOADING screen. Two things were tried to hide or shorten it.

**Reading ahead is not possible in general.** Of the maps, only a handful have a teleport
egg leading to another map (5, 14, 19, 25, 26, 60, 116, 141, 142, 160, 180, 239); the
others change maps from usecode (mission ends, briefings), whose destination is only
known when the change starts.

**Reading on threads while parsing.** `ShapeCache::load` can read on reader threads (each
on its own `FlexFile` handle, the shapes split by place in the file) while the game's
thread parses what arrived (`Game::set_threaded_shape_reads`). The shapes are the same:
`e2e/shape_stream_tests.cpp` plays the same frames with 0, 1 and 3 readers. The bench
(L held when the game starts) reads 8 maps' shapes with nothing held, each way:

| Map | KiB | Requests | 0 readers | 1 | 2 | bare reads (`fread`) |
| --- | --- | -------- | --------- | - | - | -------------------- |
| 1 | 5389 | 68 | 1516 | 1462 | 1394 | 1350 |
| 3 | 4089 | 72 | 1352 | 1304 | 1242 | 1224 |
| 5 | 4544 | 65 | 1358 | 1313 | 1263 | 1220 |
| 7 | 5116 | 70 | 1470 | 1439 | 1350 | 1326 |
| 9 | 6337 | 70 | 1601 | 1552 | 1487 | 1444 |
| 13 | 3631 | 67 | 1203 | 1266 | 1142 | 1116 |
| 15 | 3954 | 76 | 1353 | 1320 | 1286 | 1237 |
| 19 | 4244 | 74 | 1440 | 1408 | 1357 | 1325 |
| **total (ms)** | | | **11292** | **11064** | **10521** | **10241** |
| parse (ms) | | | 313 | 347 | 334 | |

(Times in ms. An earlier run with 4 readers gave 10623: no better than 2. "Bare reads"
issue the same requests through an unbuffered C file and do nothing with the bytes.)

- **Parsing is 3% of a map load**: overlapping it saves little (1 reader: 2%).
- **Two reads at once save 7%**; four do not do better. The game uses two readers, just
  above its own thread's priority (they ran on core 0).
- **The reads are the floor.** With two readers a map loads within 3% of the bare
  reads, so `ifstream` is not the cost. They run at about 3.6 MiB/s, 562 requests for
  37 MiB, slower than the probe's model (8.4 s for the same) predicts.

In the game, loading a save on map 1 (10.9 MiB, 77–78 requests): the update of that frame
took 2.66 s with one reader and **2.55 s with two** (shapes read in 2.21 and 2.09 s,
parsed in 0.12 s); the rest of the frame (about 0.45 s) is the save and the map itself.
The bottom screen shows these after each map change (`map<n> <frame s> r p w <KiB> n`).

What is left to shorten a map change is reading fewer bytes: keeping more shapes held
between maps when memory allows, so that a map seen before, or shapes shared between
maps, need no reading.

## The second core

Measured 2026-12-03: moving the top picture's palette expansion to the second core
(`display.md`, "On the second core") takes 6.3 ms a frame off the game's thread
(update + render + pictures: 25.3 → 18.9 ms standing on map 1), one frame of delay on
the picture. Saves (`BackgroundWriter`) and the sound's mixing were already off the
game's thread; the reads of a map change are on two reader threads (above, "Map
changes"), which run on the first core: they mostly wait for the card.

## Next measurements

- Reads from plain SD card files, for comparison with RomFS.
- Audio mixing and movie decoding cost; the bench skips both.
