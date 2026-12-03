# The 3DS view

**Decision (2026-11-18): the game is drawn as an 800×480 view, shown at half size on
the 400×240 top screen.** The player sees the original's full height and 160 pixels more
width, which fills the top screen exactly.

## Why

The top screen is 400×240, wider than 640×480 in proportion (5:3 against 4:3). Upstream's
renderer already treats a screen larger than 640×480 as a larger view: the world shows
more to the left and right, the active area widens with it, and with the original combat
zone kept, enemies at the new edges behave as they did off screen in the original. The
menus stay 640×480, centred. So 800×480 needs no change to the game logic.

Options compared side by side (same scene, 400×240 each):

| Option | What is visible | Size of things | Picture |
| ------ | --------------- | -------------- | ------- |
| **800×480 at half size (chosen)** | full height, 125% of the width | 50% | even: every other pixel |
| 640×384 at 62.5% | full width, 80% of the height | 62.5% | uneven: 3 of every 8 rows and columns dropped, or blurred when averaged |
| 640×480 at half size, with bars | the original screen | 50% | even, black bars at the sides |
| 400×240 window at full size | 62% of the width, 50% of the height | 100% | original pixels, but most of the scene hidden |

640×384 at 62.5% keeps things larger, but a scale that is not a whole fraction loses
detail unevenly, which looked worse than the smaller, even picture. Things are small at
50%; that is the accepted cost.

## Consequences

- **Speed.** Drawing 800×480 and then halving it costs about 1.23× today's render on PC
  (more items in view), roughly 65 ms a frame on a classic 3DS. The plan is to draw
  straight at half resolution, every other pixel of every other line, which gives exactly
  the same picture as halving the full one, so it can be tested pixel for pixel against
  it, like the blitter.
- **Text.** Menus, dialogs and the status bar at half size have text 3 to 4 pixels high.
  They need their own treatment (the bottom screen, or a sharper scale for text).
  The status bar went to the bottom screen. The computers, keypads and yes/no dialogs
  (2026-11-21) are shown at full size over the halved scene (`Game::set_overlay_zoom`):
  each reports its rectangle (`ModalGump::area`), which is copied pixel for pixel into
  the top-screen picture, centred where its halved version was. They all fit (the
  computer is 252×221). Weasel's shop (211×438) does not, and stays at half size, as
  do the menus. The load and save screens (417×348, 2026-11-25) do not fit either:
  the 3DS has six save slots instead of eleven (`Game::set_save_slots`), so the screens
  are 417×240, shown at full size with 8 pixels cut at each side. The rows are labelled
  SLOT 1..6, and the load screen lists the autosave first. Saving proposes the date and
  time as the name (`Game::set_auto_save_names`); saves in slots 7 to 11 stay on the
  card, unseen.
  `e2e/half_render_tests.cpp` checks the zoomed computer and load and save screens.
- **Pre-scaled assets** (shapes averaged when the CIA is built) remain an option for a
  smoother picture at the same speed, at the cost of exact testing.

## Stereoscopic 3D

**Built (2026-11-21), on while the 3D slider is up.** Each pixel's height gives its
depth: the player's floor at the screen, higher floors and the tops of walls out
towards the viewer, lower floors into the screen.

**Drawing the picture twice is too slow** on a classic 3DS, so:

1. `Surface8::attach_depth` adds a byte per pixel. While it is attached, the blitter
   writes each opaque pixel's depth as it draws (translucent pixels keep what they
   cover). The colour pixels stay byte-identical: `e2e/shape_draw_tests.cpp` checks
   colours and depth against a reference, with no depth, flat depth and box depth.
2. Each item is drawn as its box (`Surface8::set_depth`): a pixel `(u, v)` from the
   item's anchor is at height `-v - |u|/2` on a front face, at most the box's height
   (then it is on the top). Walls therefore rise from the floor to the floor above
   instead of standing as flat cards at their base, which split them from the roof
   tiles. Overlays drawn with an item (weapon, marks, casings) are flat at its middle;
   menus, movies, messages and the selection frame stay at the screen.
3. The left eye shows the normal picture. The right eye is made from it in one pass
   over 400×240 (`ctr::draw_right_eye`): each pixel is shifted left by its depth (right
   below the screen), the nearer pixel kept, and gaps filled from the pixel to the
   right (what lies behind).
4. Strength: a storey is 96 high; the floor above the player's stands 4 px out at the
   slider's top, clamped at 8 px. The slider scales it.
5. With the slider at 0 the depth is detached, `gfxSet3D` is off and no right eye is
   made: the 2D picture and its cost are as before.

The screen plane is the height the player is drawn at (so it glides with him on stairs),
or the camera's when he is not in view.

Open:

- Measured cost on a classic 3DS (depth writes + right eye), not yet done.
- Diagonal edges high above the player (wall tops) show small steps in the right eye,
  as each row's shift is a whole pixel. Judge on the console.
- A slight tilt with distance (`x + y`), so the floor looks like a table seen from
  above, is not tried.
- Lime3DS shows the eyes side by side or as anaglyph (`render_3d`, `factor_3d` in
  `qt-config.ini`), which is how this was first checked.

## Through the GPU

**Decision (2026-12-02): the top screen's picture goes through the GPU**
(`platform/3ds/common/top_screen_gpu.hpp`), measured in the spike
(`pica-lighting.md`, "Lean data") at 8.68 ms against 10.68 ms for the CPU conversion
on a classic 3DS, the same picture.

1. The CPU expands the palette indices row by row into a linear RGB8 picture (512×256,
   B, G, R), flushed.
2. The transfer engine tiles it into a `GPU_RGB8` texture in VRAM (vertical flip).
3. citro3d draws one textured quad (`GPU_NEAREST`, texture replace) onto a 240×400
   RGBA8 render target, and the transfer engine copies it into the eye's BGR8
   framebuffer. The render target has no citro3d output: citro3d never swaps, the game
   keeps its own pacing and `gfxSwapBuffers`. All of it is queued in one citro3d frame
   (`GX_CMDLIST_FLUSH`: without it citro3d flushes the whole linear heap) and runs while
   the CPU draws the bottom screen; `finish()` waits for it before the swap.
4. citro3d takes GSP's VBlank0 event (and sets it again after the HOME menu), so the
   game's refresh count is `C3D_FrameCounter(0)` when citro3d is up.

- **Right eye:** the shift (`make_right_eye`) stays on the CPU; its conversion goes
  through the same GPU path, after the left eye's.
- **Bottom screen:** unchanged, CPU, single-buffered; only its framebuffer is flushed on
  GPU frames. The loading screen and the bench keep the CPU conversion.
- **Fallback:** without citro3d or its memory (384 KiB linear, of the 4 MiB linear heap)
  the CPU path is used.
- **Comparison on the console:** while it was measured, one frame in 10 showed the
  picture the old way and the stats line ended with `p<gpu>/<cpu>` (below). Once the
  console checks passed (2026-12-02) that sampling was dropped: the CPU conversion now
  runs only as the fallback (no citro3d, or a stalled GPU).

Checked in Lime3DS (2026-12-02): a build showing the GPU picture in the left eye and
the CPU conversion of the same frame in the right gave identical eyes (0 pixels
different) on the logo screen and on full-colour movie frames, as the emulator's
side-by-side view shows them (scaled down to its window).

**Gotcha found on the console (2026-12-02):** the first build froze with a black top
screen. Inside a frame, `C3D_SyncDisplayTransfer` queues the commands before it
without flushing them from the data cache; citro3d relies on `C3D_FrameEnd(0)`
flushing the whole linear heap, which `GX_CMDLIST_FLUSH` skips. The GPU read stale
commands and hung; Lime3DS has no cache, so it showed nothing. The frame's whole
command buffer (32 KiB) is now flushed before `C3D_FrameEnd`. A GPU that takes over
200 ms for a picture is taken as stalled: the CPU draws from then on and the bottom
screen says so.

**On a classic 3DS (2026-12-02), after that fix:** the picture shows and the game
runs. The stats line read `p9.4/17.5`: 9.4 ms a frame for the top picture through
the GPU (expansion, queueing, and the wait in `finish()`), 17.5 ms for the old CPU
conversion on its sample frames, so about 8 ms a frame saved in the game, more than
the spike's 2 ms. The CPU path in the game costs more than in the spike's bench
(10.7 ms); why is not measured. The CPU figure comes from one frame in ten, so it
may carry some bias.

The 3D slider works on the console too (the right eye through the GPU), and so does
resuming from the HOME menu (the refresh count from citro3d's VBlank0 callback, which
citro3d sets again on resume).

## On the second core

**Decision (2026-12-03): the top picture's palette expansion runs on the second core,
one frame behind** (`platform/3ds/common/picture_worker.hpp`). After drawing a frame the
game copies its picture (400×240 bytes) and palette to the worker and goes on; the
second core expands it into the GPU's picture and flushes it from the data cache while
the game updates and draws the next frame, which then queues it for the GPU. In 3D, or
without the second core, the game's thread expands it as before, and a tap at the very
bottom of the touch screen switches between the two (`m1` / `m0` on the stats line).

- **One thread on the second core.** A classic 3DS lets the game have one thread there,
  the sound's (`ctr_audio.hpp`): a second, even a bare one, is refused with `0xE0A01839`
  (invalid state; measured with the sound's thread running). So the sound's thread does
  the expansion too, 16 rows at a time between its refills (`Audio::set_side_work`);
  the music did not hitch. The emulator (Lime3DS) allows a second thread, so this only
  showed on the console.
- **The CIA must allow the second core**: `AffinityMask: 3` in `app.rsf` (it was 1,
  core 0 only, which the emulator does not check).
- **Cost:** the picture is shown one frame (33 ms) after the game state it shows.

**On a classic 3DS (2026-12-03),** standing still on map 1 in play, each mode for a few
seconds (ms per frame; `p` is both screens' pictures on the game's thread, the GPU's
wait included; `e` the expansion on the second core, start to end):

| Mode | fps | update | render | `p` | `e` |
| ---- | --- | ------ | ------ | --- | --- |
| game's core (`m0`) | 28.9 | 1.2 | 13.6 | 10.5 | |
| second core, 30% (`m1`) | 29.4 | 1.1 | 13.6 | **4.2** | 15.1 |
| second core, 80% | 27.9 | 1.2 | 13.7 | 11.0 | 18.5 |

**The game's thread saves 6.3 ms a frame** (25.3 → 18.9 ms of work). In this light scene
the frame rate barely moves, as it was near 30 already; in a heavy one (render about
24 ms) the old way needs about 36 ms a frame, under 30 fps, the new one about 29 ms.
The expansion takes 15 ms on the second core, inside a 33 ms frame. **Lending the game
80% of that core made things worse:** the system's services there (GSP, which takes the
game's GPU commands and cache flushes, among them) get less time, and the game's thread
waits for them. The game asks for 30%, as the sound did.
