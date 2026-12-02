#pragma once
// Isometric world rendering (DISPLAY.C / SPRITE.C / DLIST.C).
//
// Coordinates: world x/y = 2 * usecode x/y (what FIXED.DAT and getX store);
// z is unscaled. An item's location is the corner of its box nearest to the
// viewer at the bottom; the box extends towards -x, -y and +z by the shape's
// footpad (TYPEFLAG.DAT) * 32 for x/y and * 8 for z (checked against tile and
// wall frame sizes). Projection of a world point:
//   sx = x/4 - y/4        sy = x/8 + y/8 - z
// A frame is drawn with its anchor (xoff, yoff) on the projected location.
//
// Draw order: items whose screen rectangles overlap are ordered by the
// original's comparator (DLIST 11A0:0000): boxes apart on x, y, then z are
// drawn back to front; intersecting boxes by the depth of their far bottom
// corner (x + y + 2z). The constraints are then topologically sorted.

#include "core/flex.hpp"
#include "core/flex_file.hpp"
#include "core/shape_reach.hpp"
#include "core/shape.hpp"
#include "core/surface.hpp"
#include "engine/world/world.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace crusader {

constexpr int kFootpadXY = 32;  // world units per footpad unit (x, y)
constexpr int kFootpadZ = 8;    // world units per footpad unit (z)

// Item flags (Item::flags) used by rendering.
enum ItemFlag : std::uint16_t {
    kItemInvisible = 0x0010,
    kItemFlipped = 0x0020,  // drawn mirrored
};

struct Camera {
    std::int32_t x = 0;  // world units
    std::int32_t y = 0;
    std::int32_t z = 0;
};

inline std::int32_t world_from_usecode(std::int32_t v) { return v * 2; }

// Parses shapes of an archive on first use. Built on a FlexFile instead of a
// FlexArchive, it reads each shape from the file and holds its bytes, so the
// archive need not be in memory: load() reads many shapes in few requests and
// keep_only() frees the others. The pointers get() returns stay valid until
// keep_only() drops their shape.
class ShapeCache {
public:
    ShapeCache(const FlexArchive& archive, ShapeLayout layout)
        : archive_(&archive), layout_(layout), entries_(archive.count()) {}
    ShapeCache(FlexFile& file, ShapeLayout layout) : file_(&file), layout_(layout), entries_(file.count()) {}
    const Shape* get(std::uint16_t shape);
    // Port addition (the No Regret moves, no_regret_moves.hpp): adds frames
    // after the shape's last, before any of its frames is in use (pointers to
    // them may move). Returns the number of the first, -1 without the shape.
    // The shape is then held for good: keep_only() leaves it.
    int append_frames(std::uint16_t shape, std::span<const ShapeFrame> frames);

    // From a FlexFile only (no-ops otherwise): reads the shapes not held yet,
    // and drops every shape not in `shapes`.
    void load(std::span<const std::uint16_t> shapes);
    // Port only, for slow media: load() reads on `readers` threads of their
    // own (0: on the calling thread) while the calling thread parses what has
    // arrived, so that parsing overlaps the reads instead of following them.
    // With several readers the shapes are split by place in the file and
    // read at once, each reader through its own handle (FlexFile::reopen).
    // The shapes are the same either way. `setup`, when set, runs first on
    // each reader (a console raises its priority there, so that each read is
    // issued as soon as the last ends).
    void set_threaded_reads(int readers, std::function<void()> setup = {}) {
        readers_ = readers;
        reader_setup_ = std::move(setup);
    }
    // What the last load() did, timed by `clock_us` (set_clock) when set.
    struct LoadStats {
        std::size_t shapes = 0;     // read
        std::size_t bytes = 0;      // their file bytes
        std::size_t requests = 0;   // file reads
        double total_us = 0;        // the whole load()
        double parse_us = 0;        // parsing, on the calling thread
        double wait_us = 0;         // the calling thread waiting for the reads (threaded only)
        int readers = 0;            // threads that read (0: the calling thread)
    };
    const LoadStats& last_load() const { return last_load_; }
    void set_clock(std::function<double()> clock_us) { clock_us_ = std::move(clock_us); }
    void keep_only(std::span<const std::uint16_t> shapes);
    // How many of `shapes` load() would read (from a FlexFile; 0 otherwise).
    std::size_t missing(std::span<const std::uint16_t> shapes) const;

    // A bound on how far any shape's frames reach from their anchor
    // (ShapeReach), or null when there is none. From an archive it is
    // computed over the whole archive on first use; from a FlexFile it must be
    // given (set_reach). Every shape parsed is checked against it: one that
    // reaches further (a stale bound) withdraws it for good.
    const ShapeReach* reach();
    void set_reach(const ShapeReach& reach) { reach_ = reach; }

    struct Stats {
        std::size_t shapes = 0;        // held now
        std::size_t bytes = 0;         // their file bytes, from a FlexFile
        std::size_t misses = 0;        // shapes get() read one by one from a FlexFile
        std::size_t requests = 0;      // file reads, misses included
    };
    Stats stats() const;

private:
    struct Entry {
        std::vector<std::uint8_t> bytes;  // from a FlexFile; the shape points into it
        std::optional<Shape> shape;
        bool pinned = false;  // frames appended (append_frames): never dropped
    };
    Entry& add(std::uint16_t shape, std::vector<std::uint8_t> bytes);
    void check_reach(const Shape& shape);

    const FlexArchive* archive_ = nullptr;
    FlexFile* file_ = nullptr;
    ShapeLayout layout_;
    // By shape number, null until the shape is first asked for. Looked up for
    // every item drawn and by the game logic, so an array, not a hash map;
    // each entry on its own so the pointers get() returns stay put.
    std::vector<std::unique_ptr<Entry>> entries_;
    std::optional<ShapeReach> reach_;
    bool reach_exceeded_ = false;
    std::size_t bytes_ = 0;
    std::size_t misses_ = 0;
    int readers_ = 0;
    std::vector<FlexFile> more_files_;  // the readers' handles after the first (file_)
    std::function<void()> reader_setup_;
    std::function<double()> clock_us_;
    LoadStats last_load_;
};

struct DrawItem {
    const Item* item;
    const ShapeFrame* frame;
    int sx, sy;  // projected location on screen
    bool mirrored;
    // World box.
    std::int32_t x, y, z, x_left, y_far, z_top;
    // Screen rectangle.
    int left, top, right, bottom;
    int sx_left;                 // screen x of the box's left corner (x_left, y)
    std::uint32_t shape_flags;   // ShapeInfo::flags, for tie-breaking
};

struct RenderStats {
    std::size_t candidates = 0;   // items in view
    std::size_t drawn = 0;
    std::size_t missing_shape = 0;
    std::size_t visited = 0;      // items looked at to find those in view
    std::size_t cycle_edges = 0;  // ordering constraints dropped to break cycles
    // First dropped constraints: (item drawn first, item that should have been).
    std::vector<std::pair<const Item*, const Item*>> cycle_samples;
};

// Ordering constraint between two items: true when `a` must be drawn before
// `b`, false for the reverse, nullopt when they do not cover each other.
std::optional<bool> draw_before(const DrawItem& a, const DrawItem& b);

// Top-left corner of the view in projected coordinates (pixels).
struct View {
    int left = 0, top = 0;
};

// Port addition (glass debris, glass_debris.hpp): sprites that are not items,
// drawn and ordered among them, and items left out. A sprite has a box in
// world units (its location the corner nearest to the viewer at the bottom,
// as an item's) and `proxy` stands for it in the display list.
struct ExtraSprite {
    const Item* proxy = nullptr;
    const ShapeFrame* frame = nullptr;
    bool mirrored = false;
    std::int32_t x = 0, y = 0, z = 0, x_left = 0, y_far = 0, z_top = 0;
};
struct DisplayExtras {
    std::vector<ExtraSprite> sprites;
    std::vector<ObjId> hidden;  // sorted
};

// Items of `world` visible on a w x h screen whose top-left corner is `view`,
// in draw order; with `extras`, its sprites among them and its hidden items
// left out. With a reach bound from `shapes` and every item inside the grid
// (World::items_in_grid), only the map cells whose items can reach the screen
// are visited; otherwise, or with `walk_all`, every item is. The list is the
// same either way.
std::vector<DrawItem> build_display_list(const World& world, ShapeCache& shapes, const View& view, int w, int h,
                                         RenderStats* stats = nullptr, const DisplayExtras* extras = nullptr,
                                         bool walk_all = false);
// Port addition (lighting): the items whose sprite falls on that screen
// widened by `margin` pixels on each side, placed as in the display list
// (screen coordinates from `view`), unsorted.
std::vector<DrawItem> items_around_view(const World& world, ShapeCache& shapes, const View& view, int w, int h,
                                        int margin);
// Same, centred on `camera` (world units).
std::vector<DrawItem> build_display_list(const World& world, ShapeCache& shapes, const Camera& camera, int w,
                                         int h, RenderStats* stats = nullptr);

// Items of translucent shapes are blended through `xform` (opaque without it).
// `after` runs right after each item is drawn (overlays drawn with it). With
// a depth attached to `screen` (stereoscopic 3D), each item is drawn as its
// box at its height above `screen_z` (Surface8::set_depth), and what `after`
// draws with it flat at the middle of that box.
void draw_display_list(Surface8& screen, const std::vector<DrawItem>& list, const XformTable* xform = nullptr,
                       const std::function<void(Surface8&, const DrawItem&)>& after = {},
                       std::int32_t screen_z = 0);

// Indices (in draw order) of the items with an opaque pixel at screen (x, y).
std::vector<std::size_t> pick(const std::vector<DrawItem>& list, int x, int y);

}  // namespace crusader
