#include "engine/world/render.hpp"

#include <algorithm>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <optional>
#include <thread>

namespace crusader {

// @orig none: shape cache
const Shape* ShapeCache::get(std::uint16_t shape) {
    if (shape >= entries_.size()) return nullptr;  // an empty entry, as the archive gives
    if (const Entry* e = entries_[shape].get()) return e->shape ? &*e->shape : nullptr;
    if (file_) {
        ++misses_;
        Entry& e = add(shape, file_->read(shape));
        return e.shape ? &*e.shape : nullptr;
    }
    Entry& e = *(entries_[shape] = std::make_unique<Entry>());
    const auto data = archive_->entry(shape);
    if (!data.empty()) {
        try {
            e.shape = Shape::parse(data, layout_);
        } catch (const std::exception&) {
            e.shape.reset();
        }
    }
    if (e.shape) check_reach(*e.shape);
    return e.shape ? &*e.shape : nullptr;
}

// @orig none: shapes read on request
ShapeCache::Entry& ShapeCache::add(std::uint16_t shape, std::vector<std::uint8_t> bytes) {
    Entry& e = *(entries_[shape] = std::make_unique<Entry>());
    bytes_ += bytes.size();
    e.bytes = std::move(bytes);
    if (!e.bytes.empty()) {
        try {
            e.shape = Shape::parse(e.bytes, layout_);
        } catch (const std::exception&) {
            e.shape.reset();
        }
    }
    if (e.shape) check_reach(*e.shape);
    return e;
}

// @orig none: port-only bound for the display list
void ShapeCache::check_reach(const Shape& shape) {
    if (!reach_ || reach_exceeded_) return;
    ShapeReach r;
    r.include(shape);
    if (!reach_->covers(r)) reach_exceeded_ = true;
}

const ShapeReach* ShapeCache::reach() {
    if (!reach_ && archive_) reach_ = archive_reach(*archive_, layout_);
    return reach_ && !reach_exceeded_ ? &*reach_ : nullptr;
}

// @orig none: shapes read on request
void ShapeCache::load(std::span<const std::uint16_t> shapes) {
    if (!file_) return;
    const auto now = [this] { return clock_us_ ? clock_us_() : 0.0; };
    const double start = now();
    const std::size_t requests_before = file_->requests();
    last_load_ = {};
    std::vector<std::size_t> wanted;
    for (std::uint16_t s : shapes) {
        if (s < entries_.size() && !entries_[s]) wanted.push_back(s);
    }
    const auto parse = [&](std::size_t s, std::vector<std::uint8_t> bytes) {
        const double t = now();
        ++last_load_.shapes;
        last_load_.bytes += bytes.size();
        add(static_cast<std::uint16_t>(s), std::move(bytes));
        last_load_.parse_us += now() - t;
    };
    if (readers_ > 0 && !wanted.empty()) {
        // Each reader hands over the bytes of its shapes as each request
        // completes; this thread parses them meanwhile. Nothing else uses the
        // files until the readers are joined.
        const std::size_t readers = std::min<std::size_t>(static_cast<std::size_t>(readers_), wanted.size());
        while (more_files_.size() + 1 < readers) more_files_.push_back(file_->reopen());
        // Split in file order, into parts of about the same bytes.
        std::sort(wanted.begin(), wanted.end(),
                  [this](std::size_t a, std::size_t b) { return file_->offset(a) < file_->offset(b); });
        std::size_t all_bytes = 0;
        for (std::size_t s : wanted) all_bytes += file_->size(s);
        std::vector<std::vector<std::size_t>> parts(readers);
        std::size_t so_far = 0;
        for (std::size_t s : wanted) {
            const std::size_t part = std::min(readers - 1, all_bytes ? so_far * readers / all_bytes : 0);
            parts[part].push_back(s);
            so_far += file_->size(s);
        }
        std::mutex mutex;
        std::condition_variable arrived;
        std::vector<std::pair<std::size_t, std::vector<std::uint8_t>>> queue, taken;
        std::size_t running = readers;
        std::exception_ptr error;
        std::vector<std::size_t> requests_before_more;
        for (const FlexFile& f : more_files_) requests_before_more.push_back(f.requests());
        std::vector<std::thread> threads;
        for (std::size_t r = 0; r < readers; ++r) {
            FlexFile& file = r == 0 ? *file_ : more_files_[r - 1];
            threads.emplace_back([&, r, file_ptr = &file] {
                if (reader_setup_) reader_setup_();
                try {
                    file_ptr->read_many(parts[r], [&](std::size_t s, std::vector<std::uint8_t> bytes) {
                        std::lock_guard lock(mutex);
                        queue.emplace_back(s, std::move(bytes));
                        arrived.notify_one();
                    });
                } catch (...) {
                    std::lock_guard lock(mutex);
                    if (!error) error = std::current_exception();
                }
                std::lock_guard lock(mutex);
                --running;
                arrived.notify_one();
            });
        }
        for (;;) {
            {
                const double t = now();
                std::unique_lock lock(mutex);
                arrived.wait(lock, [&] { return running == 0 || !queue.empty(); });
                last_load_.wait_us += now() - t;
                if (queue.empty()) break;  // every reader done, all parsed
                taken.swap(queue);
            }
            for (auto& [s, bytes] : taken) parse(s, std::move(bytes));
            taken.clear();
        }
        for (std::thread& t : threads) t.join();
        for (std::size_t f = 0; f < requests_before_more.size(); ++f) {
            last_load_.requests += more_files_[f].requests() - requests_before_more[f];
        }
        last_load_.readers = static_cast<int>(readers);
        if (error) std::rethrow_exception(error);
    } else {
        file_->read_many(wanted, parse);
    }
    // Empty entries are not read; remember them so get() does not try again.
    for (std::size_t s : wanted) {
        if (!entries_[s]) entries_[s] = std::make_unique<Entry>();
    }
    last_load_.requests += file_->requests() - requests_before;
    last_load_.total_us = now() - start;
}

// @orig none: shapes read on request
std::size_t ShapeCache::missing(std::span<const std::uint16_t> shapes) const {
    if (!file_) return 0;
    std::size_t n = 0;
    for (std::uint16_t s : shapes) n += s < entries_.size() && !entries_[s];
    return n;
}

// @orig none: shapes read on request
void ShapeCache::keep_only(std::span<const std::uint16_t> shapes) {
    if (!file_) return;
    std::vector<bool> keep(entries_.size());
    for (std::uint16_t s : shapes) {
        if (s < keep.size()) keep[s] = true;
    }
    for (std::size_t s = 0; s < entries_.size(); ++s) {
        if (entries_[s] && !keep[s] && !entries_[s]->pinned) {
            bytes_ -= entries_[s]->bytes.size();
            entries_[s].reset();
        }
    }
}

ShapeCache::Stats ShapeCache::stats() const {
    std::size_t held = 0;
    for (const auto& e : entries_) held += e != nullptr;
    std::size_t requests = file_ ? file_->requests() : 0;
    for (const FlexFile& f : more_files_) requests += f.requests();
    return {held, bytes_, misses_, requests};
}

// @orig none: port addition, the No Regret moves
int ShapeCache::append_frames(std::uint16_t shape, std::span<const ShapeFrame> frames) {
    if (!get(shape)) return -1;
    Entry& e = *entries_[shape];
    e.pinned = true;  // keep_only() would drop the frames added
    Shape& s = *e.shape;
    const int first = static_cast<int>(s.frames().size());
    for (const ShapeFrame& f : frames) s.append(f);
    return first;
}

namespace {

// World units (2 x usecode). Same rounding as the original (SHAPHAND.C,
// usecode units): the difference or sum is shifted, not each term.
int project_x(std::int32_t x, std::int32_t y) { return (x - y) >> 2; }
int project_y(std::int32_t x, std::int32_t y, std::int32_t z) { return ((x + y) >> 3) - z; }

bool screen_overlap(const DrawItem& a, const DrawItem& b) {
    return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;
}

// A box in the original's display units (DLIST 11A0:095D): x and y are the
// item's usecode x / 2 (world / 4), footpads * 8; a shape of height 0 is 1
// high unless it is fixed (TYPEFLAG byte 0 bit 0).
struct SortBox {
    int x, y, z, dx, dy, dz;
};

// @orig 11A0:095D (the box part of the display entry)
SortBox sort_box(const DrawItem& d) {
    int dz = d.z_top - d.z;
    if (dz == 0 && !(d.shape_flags & ShapeInfo::kFixed)) dz = 1;
    return {d.x >> 2, d.y >> 2, d.z, (d.x - d.x_left) >> 2, (d.y - d.y_far) >> 2, dz};
}

enum class Order { kNone, kOtherFirst, kThisFirst };

// Draw order of two items (DLIST 11A0:0000, US 0035:0000). First whether
// their screen hexagons overlap, tested on the three screen axes x - z,
// y - z and x - y (strictly: touching boxes get no constraint). Then the
// first axis on which the boxes are apart (x, y, then z) decides; boxes
// that intersect are ordered by the sum x + y + 2z of their far bottom
// corners, the smaller first. Equal sums leave them unordered. No shape
// property (roof, land, flat, translucent) takes part.
// @orig 11A0:0000
// The boxes are computed once per item by the caller (sort_box).
Order compare(const SortBox& a, const SortBox& b) {
    const bool overlap = a.x - a.z - a.dx - a.dz < b.x - b.z && b.x - b.z - b.dx - b.dz < a.x - a.z &&
                         a.y - a.z - a.dy - a.dz < b.y - b.z && b.y - b.z - b.dy - b.dz < a.y - a.z &&
                         a.x - a.y - a.dx < b.x - b.y + b.dy && b.x - b.y - b.dx < a.x - a.y + a.dy;
    if (!overlap) return Order::kNone;
    if (b.x <= a.x - a.dx) return Order::kOtherFirst;
    if (a.x <= b.x - b.dx) return Order::kThisFirst;
    if (b.y <= a.y - a.dy) return Order::kOtherFirst;
    if (a.y <= b.y - b.dy) return Order::kThisFirst;
    if (b.z + b.dz <= a.z && b.z < a.z + a.dz) return Order::kOtherFirst;
    if (a.z + a.dz <= b.z && a.z < b.z + b.dz) return Order::kThisFirst;
    const int far_a = a.x - a.dx + a.y - a.dy + 2 * a.z;
    const int far_b = b.x - b.dx + b.y - b.dy + 2 * b.z;
    if (far_b < far_a) return Order::kOtherFirst;
    if (far_a < far_b) return Order::kThisFirst;
    return Order::kNone;
}

}  // namespace

// The edge that 1198:08A0 adds between two display entries.
// @orig 1198:08A0
std::optional<bool> draw_before(const DrawItem& a, const DrawItem& b) {
    if (!screen_overlap(a, b)) return std::nullopt;
    switch (compare(sort_box(a), sort_box(b))) {
    case Order::kThisFirst: return true;
    case Order::kOtherFirst: return false;
    case Order::kNone: break;
    }
    return std::nullopt;
}

std::vector<DrawItem> build_display_list(const World& world, ShapeCache& shapes, const Camera& camera, int w,
                                         int h, RenderStats* stats) {
    return build_display_list(world, shapes, View{project_x(camera.x, camera.y) - w / 2,
                                                  project_y(camera.x, camera.y, camera.z) - h / 2},
                              w, h, stats);
}

namespace {

// The items whose sprite falls on the w x h screen at `view` widened by
// `margin` pixels on each side, placed on it, unsorted.
// @orig ?: display list (DLIST.C), not located
std::vector<DrawItem> items_on_screen(const World& world, ShapeCache& shapes, const View& view, int w, int h,
                                      int margin, RenderStats& st, const DisplayExtras* extras, bool walk_all) {
    // Screen = projection - view corner.
    const int cam_sx = view.left + w / 2, cam_sy = view.top + h / 2;
    std::vector<DrawItem> items;
    const auto consider = [&](const Item& item) {
        ++st.visited;
        if (item.off_map || item.parent != 0 || (item.flags & (kItemInvisible | kItemContained | kItemEthereal))) return;
        if (extras && std::binary_search(extras->hidden.begin(), extras->hidden.end(), item.id)) return;
        const ShapeInfo* info = world.shape_info(item.shape);
        if (info && info->is(ShapeInfo::kEditor)) return;  // editor-only markers
        const Shape* shape = shapes.get(item.shape);
        if (!shape || item.frame >= shape->frames().size()) {
            ++st.missing_shape;
            return;
        }
        DrawItem d{};
        d.item = &item;
        d.frame = &shape->frames()[item.frame];
        d.mirrored = item.flags & kItemFlipped;
        // A glide (World::start_glide) draws the item away from its place.
        const World::Offset glide = world.glide_offset(item.id);
        d.x = world_from_usecode(item.x + glide.x);
        d.y = world_from_usecode(item.y + glide.y);
        d.z = item.z + glide.z;
        const int fx = info ? info->footpad_x : 0;
        const int fy = info ? info->footpad_y : 0;
        // A mirrored item has its footpad x/y swapped.
        d.x_left = d.x - (d.mirrored ? fy : fx) * kFootpadXY;
        d.y_far = d.y - (d.mirrored ? fx : fy) * kFootpadXY;
        d.z_top = d.z + (info ? info->footpad_z : 0) * kFootpadZ;
        d.sx = project_x(d.x, d.y) - cam_sx + w / 2;
        d.sy = project_y(d.x, d.y, d.z) - cam_sy + h / 2;
        d.sx_left = project_x(d.x_left, d.y) - cam_sx + w / 2;
        d.shape_flags = info ? info->flags : 0;
        const int fw = d.frame->width, fh = d.frame->height;
        d.left = d.mirrored ? d.sx + d.frame->xoff - (fw - 1) : d.sx - d.frame->xoff;
        d.top = d.sy - d.frame->yoff;
        d.right = d.left + fw;
        d.bottom = d.top + fh;
        if (d.right <= -margin || d.bottom <= -margin || d.left >= w + margin || d.top >= h + margin) return;
        items.push_back(d);
    };
    // Only the cells whose items can reach the widened screen
    // (World::for_each_near_view). Items are collected in any order: the
    // display list sorts them by a total order (left, then id).
    const ShapeReach* reach = walk_all ? nullptr : shapes.reach();
    if (reach && world.items_in_grid()) {
        world.for_each_near_view(view.left - margin, view.top - margin, w + 2 * margin, h + 2 * margin, *reach,
                                 consider);
    } else {
        world.for_each(consider);
    }
    return items;
}

}  // namespace

// @orig none: port lighting
std::vector<DrawItem> items_around_view(const World& world, ShapeCache& shapes, const View& view, int w, int h,
                                        int margin) {
    RenderStats st;
    return items_on_screen(world, shapes, view, w, h, margin, st, nullptr, false);
}

// @orig ?: display list (DLIST.C), not located
std::vector<DrawItem> build_display_list(const World& world, ShapeCache& shapes, const View& view, int w, int h,
                                         RenderStats* stats, const DisplayExtras* extras, bool walk_all) {
    RenderStats local;
    RenderStats& st = stats ? *stats : local;
    st = {};
    // Screen = projection - view corner.
    const int cam_sx = view.left + w / 2, cam_sy = view.top + h / 2;

    std::vector<DrawItem> items = items_on_screen(world, shapes, view, w, h, 0, st, extras, walk_all);
    // Port addition: the extra sprites, placed as items are.
    if (extras) {
        for (const ExtraSprite& e : extras->sprites) {
            if (!e.proxy || !e.frame) continue;
            DrawItem d{};
            d.item = e.proxy;
            d.frame = e.frame;
            d.mirrored = e.mirrored;
            d.x = e.x;
            d.y = e.y;
            d.z = e.z;
            d.x_left = e.x_left;
            d.y_far = e.y_far;
            d.z_top = e.z_top;
            d.sx = project_x(d.x, d.y) - cam_sx + w / 2;
            d.sy = project_y(d.x, d.y, d.z) - cam_sy + h / 2;
            d.sx_left = project_x(d.x_left, d.y) - cam_sx + w / 2;
            d.shape_flags = 0;
            const int fw = d.frame->width, fh = d.frame->height;
            d.left = d.mirrored ? d.sx + d.frame->xoff - (fw - 1) : d.sx - d.frame->xoff;
            d.top = d.sy - d.frame->yoff;
            d.right = d.left + fw;
            d.bottom = d.top + fh;
            if (d.right <= 0 || d.bottom <= 0 || d.left >= w || d.top >= h) continue;
            items.push_back(d);
        }
    }
    st.candidates = items.size();

    // Dependency graph between screen-overlapping items, then DFS topological
    // order (cycles, which the original also had to break, are cut by the DFS).
    // Ties are broken by id: the order of unconstrained items follows from the
    // order of this list, and must not change as the camera moves.
    std::sort(items.begin(), items.end(), [](const DrawItem& a, const DrawItem& b) {
        if (a.left != b.left) return a.left < b.left;
        return a.item->id < b.item->id;
    });
    const std::size_t n = items.size();
    // Each item's box, once: the pair tests below use each one many times.
    std::vector<SortBox> boxes(n);
    for (std::size_t i = 0; i < n; ++i) boxes[i] = sort_box(items[i]);
    // The constraints as (item, item to draw before it), in the order found,
    // then grouped by item in one array (before_start[i] .. before_start[i + 1]
    // in `before`), each item's list keeping that order, which the DFS below
    // follows. One array instead of a vector per item: no allocation per item.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> edges;
    for (std::size_t i = 0; i < n; ++i) {
        for (std::size_t j = i + 1; j < n && items[j].left < items[i].right; ++j) {
            if (!screen_overlap(items[i], items[j])) continue;
            const Order order = compare(boxes[i], boxes[j]);
            const auto a = static_cast<std::uint32_t>(i), b = static_cast<std::uint32_t>(j);
            if (order == Order::kThisFirst) edges.emplace_back(b, a);
            else if (order == Order::kOtherFirst) edges.emplace_back(a, b);
        }
    }
    std::vector<std::uint32_t> before_start(n + 1, 0);
    for (const auto& e : edges) ++before_start[e.first + 1];
    for (std::size_t i = 0; i < n; ++i) before_start[i + 1] += before_start[i];
    std::vector<std::uint32_t> before(edges.size());
    {
        std::vector<std::uint32_t> fill(before_start.begin(), before_start.end() - 1);
        for (const auto& e : edges) before[fill[e.first]++] = e.second;
    }
    std::vector<std::uint8_t> state(n, 0);  // 0 new, 1 visiting, 2 done
    std::vector<DrawItem> ordered;
    ordered.reserve(n);
    std::vector<std::pair<std::uint32_t, std::size_t>> stack;
    // Visit in depth order so unconstrained items keep a sensible order: low z
    // first, flat before thick (the original's list order, ScummVM's
    // SortItem::listLessThan), then by depth and, for a total order, by id.
    std::vector<std::uint32_t> roots(n);
    for (std::uint32_t i = 0; i < n; ++i) roots[i] = i;
    std::sort(roots.begin(), roots.end(), [&](std::uint32_t a, std::uint32_t b) {
        const auto& A = items[a];
        const auto& B = items[b];
        if (A.z != B.z) return A.z < B.z;
        const bool flat_a = A.z == A.z_top, flat_b = B.z == B.z_top;
        if (flat_a != flat_b) return flat_a;
        if (A.x + A.y != B.x + B.y) return A.x + A.y < B.x + B.y;
        return A.item->id < B.item->id;
    });
    for (std::uint32_t root : roots) {
        if (state[root]) continue;
        stack.emplace_back(root, 0);
        state[root] = 1;
        while (!stack.empty()) {
            auto& [node, next] = stack.back();
            if (next < before_start[node + 1] - before_start[node]) {
                const std::uint32_t dep = before[before_start[node] + next++];
                if (state[dep] == 0) {
                    state[dep] = 1;
                    stack.emplace_back(dep, 0);
                } else if (state[dep] == 1) {
                    ++st.cycle_edges;  // dep is an ancestor: constraint cannot hold
                    if (st.cycle_samples.size() < 12) st.cycle_samples.emplace_back(items[node].item, items[dep].item);
                }
            } else {
                state[node] = 2;
                ordered.push_back(items[node]);
                stack.pop_back();
            }
        }
    }
    st.drawn = ordered.size();
    return ordered;
}

// @orig ?: item under the mouse, not located
std::vector<std::size_t> pick(const std::vector<DrawItem>& list, int x, int y) {
    std::vector<std::size_t> hits;
    for (std::size_t i = 0; i < list.size(); ++i) {
        const DrawItem& d = list[i];
        if (x < d.left || x >= d.right || y < d.top || y >= d.bottom) continue;
        const int fy = y - d.top;
        const int fx = d.mirrored ? (d.right - 1 - x) : (x - d.left);
        if (d.frame->pixel(fx, fy) >= 0) hits.push_back(i);
    }
    return hits;
}

// @orig 11A0:02E4 (blitter choice; the walk over the list is not located)
void draw_display_list(Surface8& screen, const std::vector<DrawItem>& list, const XformTable* xform,
                       const std::function<void(Surface8&, const DrawItem&)>& after, std::int32_t screen_z) {
    const bool depth = screen.has_depth();
    for (const DrawItem& d : list) {
        if (depth) screen.set_depth(d.z - screen_z, d.z_top - d.z);
        // TYPEFLAG translucent shapes (windows, force fields...) go through
        // the translucent blitter (asm_blit_4, mirrored asm_blit_5).
        const bool translucent = d.shape_flags & ShapeInfo::kTranslucent;
        d.frame->draw(screen, d.sx, d.sy, d.mirrored, translucent ? xform : nullptr);
        if (depth) screen.set_depth(d.z - screen_z + (d.z_top - d.z) / 2);
        if (after) after(screen, d);
    }
}

}  // namespace crusader
