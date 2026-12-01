// The benchmark loop shared by the PC tool (bench.cpp) and ports that run it
// on their own hardware (platform/3ds/bench): starts a new game, skips the
// movies, then plays the first map for a number of frames, timing the game
// update and the render separately.
#pragma once

#include <array>
#include <filesystem>
#include <optional>
#include <functional>
#include <string>

namespace crusader {

struct Surface8;
struct Palette;

struct BenchOptions {
    std::filesystem::path data = "data";
    // Where the game saves: the run autosaves, which must not replace the
    // player's own autosave, so the default is a folder in the system's
    // temporary directory. Ports without one point it somewhere writable.
    std::filesystem::path saves;
    int frames = 1800;
    bool stream_shapes = false;  // Game's stream_shapes: SHAPES.FLX read per map
    // Drawn straight at half resolution (Surface8::half): the picture is
    // the full one with every other pixel kept, for a screen a quarter of
    // the size.
    bool half = false;
    // A hash of every timed frame (pixels and palette), to check that a
    // change leaves the pictures untouched. Costs time: not for timing runs.
    bool hash = false;
    // A third of the way in, the player is teleported to another map, and back
    // two thirds of the way: map loading and freed shapes are exercised too.
    bool map_tour = false;
    // When set, the player is teleported there (usecode units, current map)
    // before the timed frames: a run at a chosen place.
    std::optional<std::array<int, 3>> at;
    // The enhancements a fresh install turns on (GameConfig::set_fresh_install_defaults), lighting off.
    bool enhancements = false;
    int width = 640, height = 480;
    bool walk = false;  // up arrow held for the whole run
    bool fire = false;  // space tapped every 40 frames
    std::filesystem::path png;  // last frame, when set
    // Platform hooks. now_us: a monotonic clock in microseconds (default:
    // std::chrono::steady_clock). peak_memory_kb: the most memory used so far
    // (default: VmHWM from /proc, 0 where there is none). progress: called
    // every 60 timed frames.
    std::function<double()> now_us;
    std::function<long()> peak_memory_kb;
    std::function<void(int done, int total)> progress;
    // Called with the last frame and its palette, to show it.
    std::function<void(const Surface8& screen, const Palette& palette)> last_frame;
};

// Runs the benchmark and returns its results as one JSON object. Throws
// what the game throws (missing data, for instance).
std::string run_bench(const BenchOptions& options);

}  // namespace crusader
