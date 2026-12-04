// Spike: can the 3DS GPU (PICA200) draw the world itself, each item's sprite
// frame as a textured quad in display-list order? See docs/3ds/gpu-sprites.md.
//
// The PC side of the spike (the console side is platform/3ds/gpusprites):
//
//   gpusprites [data] --atlas [maps...]
//       Texture memory: every frame of the shapes a map uses, packed into
//       1024x1024 atlases, in MiB per texel format; and the frames in view
//       only, from views swept over the map (a cache of visible frames).
//   gpusprites [data] MAP [cx cy] --dump FILE --ref PREFIX
//       A frame for the console: the display list (frame, place, mirrored,
//       translucent, box heights), the frames it uses packed into atlases
//       (palette indices), the palette and the translucency fitted as alpha
//       blends. PREFIX-half.ppm is the game's picture (Surface8::half),
//       PREFIX-box.ppm the full 800x480 picture filtered 2x2 (what an 800x480
//       render target scaled down by the transfer engine should give).
//   gpusprites --score REF.ppm OUT.ppm [--diff PNG]
//       Mean / p95 / max of |difference| per channel (0-255), and the share of
//       pixels off by more than 16. An OUT twice REF's size is filtered 2x2 first.

#define SDL_MAIN_HANDLED
#include "core/flex.hpp"
#include "core/palette.hpp"
#include "core/png_writer.hpp"
#include "core/typeflags.hpp"
#include "core/xform.hpp"
#include "engine/world/render.hpp"
#include "engine/world/world.hpp"

#include <SDL.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

using namespace crusader;

namespace {

constexpr int kFW = 800, kFH = 480;  // the view
constexpr int kW = kFW / 2, kH = kFH / 2;
constexpr int kPage = 1024;  // the PICA's largest texture side

using Rgb8 = std::array<std::uint8_t, 3>;

// Shelf packing, frames sorted by height (tallest first): good enough for an
// estimate (the waste is reported).
struct Packed {
    int page = 0, x = 0, y = 0;
};
struct Packing {
    std::vector<Packed> at;          // per frame, in the order given
    std::vector<int> page_height;    // rows used on each page
    std::size_t texels = 0;          // the frames' own
};
Packing pack(const std::vector<std::pair<int, int>>& sizes) {
    std::vector<std::size_t> order(sizes.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return sizes[a].second != sizes[b].second ? sizes[a].second > sizes[b].second
                                                  : sizes[a].first > sizes[b].first;
    });
    Packing p;
    p.at.resize(sizes.size());
    struct Shelf {
        int y, h, x;
    };
    std::vector<std::vector<Shelf>> shelves;
    for (std::size_t i : order) {
        const auto [w, h] = sizes[i];
        p.texels += std::size_t(w) * h;
        if (w == 0 || h == 0) continue;
        if (w > kPage || h > kPage) {
            std::fprintf(stderr, "frame %dx%d larger than a page\n", w, h);
            continue;
        }
        bool placed = false;
        for (std::size_t pg = 0; pg < shelves.size() && !placed; ++pg) {
            for (Shelf& s : shelves[pg]) {
                if (h <= s.h && s.x + w <= kPage) {
                    p.at[i] = {int(pg), s.x, s.y};
                    s.x += w;
                    placed = true;
                    break;
                }
            }
            if (!placed) {
                const int top = shelves[pg].empty() ? 0 : shelves[pg].back().y + shelves[pg].back().h;
                if (top + h <= kPage) {
                    shelves[pg].push_back({top, h, w});
                    p.at[i] = {int(pg), 0, top};
                    p.page_height[pg] = top + h;
                    placed = true;
                }
            }
        }
        if (!placed) {
            shelves.push_back({{0, h, w}});
            p.page_height.push_back(h);
            p.at[i] = {int(shelves.size() - 1), 0, 0};
        }
    }
    return p;
}

int pow2_at_least(int v) {
    int p = 8;
    while (p < v) p *= 2;
    return p;
}

// Texture bytes for a packing: whole pages but the last, which is cut to the
// power of two above its rows.
std::size_t packed_texels(const Packing& p) {
    if (p.page_height.empty()) return 0;
    return std::size_t(kPage) * kPage * (p.page_height.size() - 1) +
           std::size_t(kPage) * pow2_at_least(p.page_height.back());
}

double mib(double bytes) { return bytes / (1024.0 * 1024.0); }

// The densest 2048-unit cell of the map (lightview's).
Camera map_centre(const World& world) {
    std::map<std::pair<std::int32_t, std::int32_t>, std::size_t> cells;
    world.for_each([&](const Item& i) {
        if (!i.parent) ++cells[{world_from_usecode(i.x) / 2048, world_from_usecode(i.y) / 2048}];
    });
    if (cells.empty()) return {};
    const auto best = std::max_element(cells.begin(), cells.end(),
                                       [](const auto& a, const auto& b) { return a.second < b.second; });
    return {best->first.first * 2048 + 1024, best->first.second * 2048 + 1024, 0};
}

View view_of(const Camera& c) {
    return {((c.x - c.y) >> 2) - kFW / 2, (((c.x + c.y) >> 3) - c.z) - kFH / 2};
}

struct Data {
    std::filesystem::path dir;
    FlexArchive fixed, shapes_flex, globs;
    std::vector<ShapeInfo> typeflags;
    Palette palette;
    XformTable xform;
    explicit Data(const std::filesystem::path& d)
        : dir(d),
          fixed(FlexArchive::open(d / "STATIC/FIXED.DAT")),
          shapes_flex(FlexArchive::open(d / "STATIC/SHAPES.FLX")),
          globs(FlexArchive::open(d / "STATIC/GLOB.FLX")),
          typeflags(load_typeflags(d / "STATIC/TYPEFLAG.DAT")),
          palette(Palette::load(d / "STATIC/GAMEPAL.PAL")),
          xform(XformTable::load(d / "STATIC/XFORMPAL.DAT")) {}
};

// ---------------------------------------------------------------- atlases

int atlas_report(Data& data, const std::vector<int>& maps) {
    ShapeCache shapes(data.shapes_flex, ShapeLayout::World);
    // Palette indices used by opaque texels, over every map asked.
    std::array<std::size_t, 256> used{};
    std::printf("Texture memory per map (all frames of the shapes its items use, fixed and globbed)\n");
    std::printf("%4s %6s %7s %9s %6s %6s %8s %8s %8s  %s\n", "map", "shapes", "frames", "Mtexels", "fill", "pages",
                "1B MiB", "2B MiB", "4B MiB", "cycled texels");
    for (int map : maps) {
        World world(data.typeflags);
        world.load_fixed_map(data.fixed, std::size_t(map));
        world.expand_glob_eggs(data.globs);
        std::set<std::uint16_t> ids;
        world.for_each([&](const Item& i) { ids.insert(i.shape); });
        std::vector<std::pair<int, int>> sizes;
        std::size_t opaque = 0, cycled = 0;
        for (std::uint16_t s : ids) {
            const Shape* shape = shapes.get(s);
            if (!shape) continue;
            for (const ShapeFrame& f : shape->frames()) {
                sizes.push_back({f.width, f.height});
                for (int y = 0; y < f.height; ++y)
                    for (int x = 0; x < f.width; ++x) {
                        const int c = f.pixel(x, y);
                        if (c < 0) continue;
                        ++opaque;
                        ++used[c];
                        if (c >= 1 && c <= 14) ++cycled;
                    }
            }
        }
        const Packing p = pack(sizes);
        const std::size_t t = packed_texels(p);
        std::printf("%4d %6zu %7zu %9.2f %5.0f%% %6zu %8.2f %8.2f %8.2f  %zu (%.2f%% of opaque)\n", map, ids.size(),
                    sizes.size(), p.texels / 1e6, 100.0 * p.texels / t, p.page_height.size(), mib(t), mib(2.0 * t),
                    mib(4.0 * t), cycled, 100.0 * cycled / std::max<std::size_t>(1, opaque));

        // The frames in view only: views swept over the map on a grid of
        // 512 world units (a quarter of a screen's width), the frames of
        // each view's display list.
        std::int32_t x0 = INT32_MAX, y0 = INT32_MAX, x1 = INT32_MIN, y1 = INT32_MIN;
        world.for_each([&](const Item& i) {
            if (i.parent) return;
            x0 = std::min(x0, world_from_usecode(i.x)), x1 = std::max(x1, world_from_usecode(i.x));
            y0 = std::min(y0, world_from_usecode(i.y)), y1 = std::max(y1, world_from_usecode(i.y));
        });
        std::vector<double> view_texels;
        std::vector<double> new_texels;  // per step along x, frames not in the last view
        std::size_t views = 0, empty = 0;
        constexpr int kStep = 512;
        for (std::int32_t cy = y0; cy <= y1; cy += kStep) {
            std::set<const ShapeFrame*> last;
            for (std::int32_t cx = x0; cx <= x1; cx += kStep) {
                const Camera c{cx, cy, 0};
                const auto list = build_display_list(world, shapes, view_of(c), kFW, kFH);
                std::set<const ShapeFrame*> now;
                for (const DrawItem& d : list) now.insert(d.frame);
                ++views;
                if (list.size() < 20) {  // outside the map
                    ++empty;
                    last.clear();
                    continue;
                }
                double tex = 0, fresh = 0;
                for (const ShapeFrame* f : now) {
                    tex += double(f->width) * f->height;
                    if (!last.empty() && !last.count(f)) fresh += double(f->width) * f->height;
                }
                view_texels.push_back(tex);
                if (!last.empty()) new_texels.push_back(fresh);
                last = std::move(now);
            }
        }
        std::sort(view_texels.begin(), view_texels.end());
        std::sort(new_texels.begin(), new_texels.end());
        auto pct = [](const std::vector<double>& v, double q) { return v.empty() ? 0.0 : v[std::size_t(q * (v.size() - 1))]; };
        double mean = 0;
        for (double v : view_texels) mean += v;
        mean /= std::max<std::size_t>(1, view_texels.size());
        std::printf("     in view (%zu views): Mtexels mean %.2f p95 %.2f max %.2f; new per 512-unit step: p50 %.3f p95 %.3f max %.3f\n",
                    view_texels.size(), mean / 1e6, pct(view_texels, 0.95) / 1e6, pct(view_texels, 1.0) / 1e6,
                    pct(new_texels, 0.5) / 1e6, pct(new_texels, 0.95) / 1e6, pct(new_texels, 1.0) / 1e6);
    }
    std::printf("palette indices never used by an opaque texel of these maps:");
    for (int c = 0; c < 256; ++c)
        if (!used[c]) std::printf(" %d", c);
    std::printf("\nindex 0 used by %zu texels\n", used[0]);
    return 0;
}

// ---------------------------------------------------------------- scenes

void write_ppm(const std::string& path, const std::vector<Rgb8>& px, int w, int h) {
    std::ofstream o(path, std::ios::binary);
    o << "P6\n" << w << " " << h << "\n255\n";
    o.write(reinterpret_cast<const char*>(px.data()), std::streamsize(px.size() * 3));
}

std::optional<std::vector<Rgb8>> read_ppm(const std::string& path, int& w, int& h) {
    std::ifstream in(path, std::ios::binary);
    std::string magic;
    int maxv = 0;
    if (!(in >> magic >> w >> h >> maxv) || magic != "P6") return std::nullopt;
    in.get();
    std::vector<Rgb8> px(std::size_t(w) * h);
    in.read(reinterpret_cast<char*>(px.data()), std::streamsize(px.size() * 3));
    if (!in) return std::nullopt;
    return px;
}

template <class T>
void put(std::ofstream& o, const T& v) {
    o.write(reinterpret_cast<const char*>(&v), sizeof v);
}

Rgb8 rgb_of(const Palette& pal, int c) { return {pal.colors[c].r, pal.colors[c].g, pal.colors[c].b}; }

int scene(Data& data, std::size_t map, std::optional<Camera> forced, const std::string& dump, const std::string& ref) {
    ShapeCache shapes(data.shapes_flex, ShapeLayout::World);
    World world(data.typeflags);
    world.load_fixed_map(data.fixed, map);
    world.expand_glob_eggs(data.globs);
    const Camera camera = forced ? *forced : map_centre(world);
    const View view = view_of(camera);
    const auto list = build_display_list(world, shapes, view, kFW, kFH);

    // The software pictures: full size (the filtered reference) and half
    // (the game's), and full size with no translucency (to count it).
    Surface8 full(kFW, kFH), opaque(kFW, kFH);
    Surface8 half = Surface8::half(kFW, kFH);
    draw_display_list(full, list, &data.xform);
    draw_display_list(opaque, list, nullptr);
    draw_display_list(half, list, &data.xform);
    std::size_t translucent_px = 0, half_mismatch = 0;
    for (int y = 0; y < kH; ++y)
        for (int x = 0; x < kW; ++x) {
            const std::size_t j = std::size_t(2 * y) * kFW + 2 * x;
            if (full.pixels[j] != opaque.pixels[j]) ++translucent_px;
            if (half.row(y)[x] != full.pixels[j]) ++half_mismatch;
        }

    std::vector<Rgb8> half_rgb(kW * kH), box_rgb(kW * kH);
    for (int y = 0; y < kH; ++y)
        for (int x = 0; x < kW; ++x) {
            half_rgb[y * kW + x] = rgb_of(data.palette, half.row(y)[x]);
            int s[3]{};
            for (int dy = 0; dy < 2; ++dy)
                for (int dx = 0; dx < 2; ++dx) {
                    const Rgb8 c = rgb_of(data.palette, full.pixels[std::size_t(2 * y + dy) * kFW + 2 * x + dx]);
                    for (int k = 0; k < 3; ++k) s[k] += c[k];
                }
            for (int k = 0; k < 3; ++k) box_rgb[y * kW + x][k] = std::uint8_t((s[k] + 2) / 4);
        }
    write_ppm(ref + "-half.ppm", half_rgb, kW, kH);
    write_ppm(ref + "-box.ppm", box_rgb, kW, kH);
    write_png(ref + "-full.png", full, data.palette);

    // Frames used, packed.
    std::map<const ShapeFrame*, int> frame_id;
    std::vector<const ShapeFrame*> frames;
    for (const DrawItem& d : list)
        if (frame_id.emplace(d.frame, int(frames.size())).second) frames.push_back(d.frame);
    std::vector<std::pair<int, int>> sizes;
    std::size_t quad_area = 0, opaque_texels = 0;
    for (const ShapeFrame* f : frames) sizes.push_back({f->width, f->height});
    for (const DrawItem& d : list) quad_area += std::size_t(d.frame->width) * d.frame->height;
    const Packing p = pack(sizes);

    // Fill: the quads' area against the opaque pixels drawn, and the frames'
    // convex hulls (what tighter polygons than rectangles would cover).
    double opaque_area = 0, hull_area = 0;
    {
        std::map<const ShapeFrame*, std::pair<double, double>> per;
        for (const ShapeFrame* f : frames) {
            std::vector<std::pair<double, double>> pts;  // row ends, pixel corners
            double op = 0;
            for (int y = 0; y < f->height; ++y) {
                int x0 = -1, x1 = -1;
                for (int x = 0; x < f->width; ++x)
                    if (f->pixel(x, y) >= 0) {
                        ++op;
                        if (x0 < 0) x0 = x;
                        x1 = x + 1;
                    }
                if (x0 >= 0) pts.insert(pts.end(), {{x0, y}, {x1, y}, {x0, y + 1}, {x1, y + 1}});
            }
            std::sort(pts.begin(), pts.end());
            pts.erase(std::unique(pts.begin(), pts.end()), pts.end());
            if (pts.size() < 3) {
                per[f] = {op, op};
                continue;
            }
            auto cross = [](auto o, auto a, auto b) { return (a.first - o.first) * (b.second - o.second) - (a.second - o.second) * (b.first - o.first); };
            std::vector<std::pair<double, double>> h(2 * pts.size() + 1);
            std::size_t k = 0;
            for (std::size_t i = 0; i < pts.size(); ++i) {
                while (k >= 2 && cross(h[k - 2], h[k - 1], pts[i]) <= 0) --k;
                h[k++] = pts[i];
            }
            for (std::size_t i = pts.size() - 1, t = k + 1; i-- > 0;) {
                while (k >= t && cross(h[k - 2], h[k - 1], pts[i]) <= 0) --k;
                h[k++] = pts[i];
            }
            double area = 0;
            for (std::size_t i = 0; i + 1 < k; ++i) area += h[i].first * h[i + 1].second - h[i + 1].first * h[i].second;
            per[f] = {op, std::abs(area) / 2};
        }
        for (const DrawItem& d : list) opaque_area += per[d.frame].first, hull_area += per[d.frame].second;
    }

    // Index used for transparent texels: 0. Colour 0, where a frame uses it,
    // goes to an index no frame of the scene uses, which shows colour 0
    // (a duplicate LUT entry).
    std::array<std::size_t, 256> used{};
    for (const ShapeFrame* f : frames)
        for (int y = 0; y < f->height; ++y)
            for (int x = 0; x < f->width; ++x)
                if (const int c = f->pixel(x, y); c >= 0) ++used[c], ++opaque_texels;
    int zero_as = 0;
    for (int c = 255; c > 14 && used[0]; --c)
        if (!used[c]) {
            zero_as = c;
            break;
        }
    if (used[0] && !zero_as) std::fprintf(stderr, "no free index for colour 0\n");

    std::vector<std::vector<std::uint8_t>> pages(p.page_height.size());
    for (std::size_t pg = 0; pg < pages.size(); ++pg)
        pages[pg].assign(std::size_t(kPage) * pow2_at_least(p.page_height[pg]), 0);
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const ShapeFrame* f = frames[i];
        if (!f->width || !f->height) continue;
        auto& page = pages[p.at[i].page];
        for (int y = 0; y < f->height; ++y)
            for (int x = 0; x < f->width; ++x) {
                const int c = f->pixel(x, y);
                if (c < 0) continue;
                page[std::size_t(p.at[i].y + y) * kPage + p.at[i].x + x] = std::uint8_t(c == 0 ? zero_as : c);
            }
    }

    // Translucency as the GPU's blending could do it: per table d (colours
    // 8..14 in translucent shapes), result = a C + (1 - a) dst, a and C
    // fitted over the 256 destination colours (least squares).
    std::array<std::array<std::uint8_t, 4>, 256> blend{};
    double blend_err = 0;
    int blend_n = 0;
    for (int c = 8; c <= 14; ++c) {
        if (!data.xform.translucent(std::uint8_t(c))) continue;
        double best = 1e30;
        std::array<std::uint8_t, 4> best_v{};
        for (int ai = 1; ai <= 255; ++ai) {
            const double a = ai / 255.0;
            double err = 0;
            std::array<std::uint8_t, 4> v{};
            v[3] = std::uint8_t(ai);
            for (int k = 0; k < 3; ++k) {
                double sum = 0;
                for (int dst = 0; dst < 256; ++dst) {
                    const Rgb8 o = rgb_of(data.palette, data.xform.blend(std::uint8_t(c), std::uint8_t(dst)));
                    const Rgb8 d = rgb_of(data.palette, dst);
                    sum += (o[k] - (1 - a) * d[k]) / a;
                }
                v[k] = std::uint8_t(std::clamp(std::lround(sum / 256), 0L, 255L));
            }
            for (int dst = 0; dst < 256; ++dst) {
                const Rgb8 o = rgb_of(data.palette, data.xform.blend(std::uint8_t(c), std::uint8_t(dst)));
                const Rgb8 d = rgb_of(data.palette, dst);
                for (int k = 0; k < 3; ++k) {
                    const double e = a * v[k] + (1 - a) * d[k] - o[k];
                    err += e * e;
                }
            }
            if (err < best) best = err, best_v = v;
        }
        blend[c] = best_v;
        blend_err += std::sqrt(best / (256 * 3));
        ++blend_n;
    }

    // Stats.
    std::size_t translucent_items = 0, mirrored = 0;
    for (const DrawItem& d : list) {
        if (d.shape_flags & ShapeInfo::kTranslucent) ++translucent_items;
        if (d.mirrored) ++mirrored;
    }
    std::size_t cycled_px = 0;
    for (int y = 0; y < kH; ++y)
        for (int x = 0; x < kW; ++x)
            if (const int c = half.row(y)[x]; c >= 1 && c <= 14) ++cycled_px;
    std::printf("map %zu camera %d %d: %zu items (%zu translucent, %zu mirrored), %zu frames\n", map, camera.x, camera.y,
                list.size(), translucent_items, mirrored, frames.size());
    std::printf("  quads cover %.2f Mpx at 800x480 (%.2fx the screen), %.2f Mpx at 400x240; opaque texels %.2f M\n",
                quad_area / 1e6, double(quad_area) / (kFW * kFH), quad_area / 4e6, opaque_texels / 1e6);
    std::printf("  fill at 800x480: quads %.2f Mpx, convex hulls %.2f Mpx, opaque pixels %.2f Mpx (unclipped)\n",
                quad_area / 1e6, hull_area / 1e6, opaque_area / 1e6);
    std::printf("  atlas pages %zu, %.2f Mtexels used of %.2f (%.2f MiB at 1 B)\n", pages.size(), p.texels / 1e6,
                packed_texels(p) / 1e6, mib(double(packed_texels(p))));
    std::printf("  half picture: %zu translucent pixels (%.2f%%), %zu colour-cycled (%.2f%%), %zu differ from the full one's\n",
                translucent_px, 100.0 * translucent_px / (kW * kH), cycled_px, 100.0 * cycled_px / (kW * kH), half_mismatch);
    std::printf("  colour 0 in %zu texels (drawn as index %d); translucency as alpha blends: rms %.1f levels\n", used[0],
                zero_as, blend_n ? blend_err / blend_n : 0.0);

    if (!dump.empty()) {
        std::ofstream o(dump, std::ios::binary);
        o.write("GSP1", 4);
        put(o, std::uint16_t(kFW));
        put(o, std::uint16_t(kFH));
        for (int c = 0; c < 256; ++c) {
            const Rgb8 v = rgb_of(data.palette, c);
            o.write(reinterpret_cast<const char*>(v.data()), 3);
        }
        put(o, std::uint8_t(zero_as));
        for (int c = 0; c < 256; ++c) o.write(reinterpret_cast<const char*>(blend[c].data()), 4);
        put(o, std::uint32_t(pages.size()));
        for (std::size_t pg = 0; pg < pages.size(); ++pg) {
            put(o, std::uint16_t(kPage));
            put(o, std::uint16_t(pages[pg].size() / kPage));
        }
        put(o, std::uint32_t(frames.size()));
        for (std::size_t i = 0; i < frames.size(); ++i) {
            const ShapeFrame* f = frames[i];
            put(o, std::uint16_t(p.at[i].page));
            put(o, std::uint16_t(p.at[i].x));
            put(o, std::uint16_t(p.at[i].y));
            put(o, std::uint16_t(f->width));
            put(o, std::uint16_t(f->height));
        }
        // Items in draw order: the frame's top-left on screen (full size),
        // mirrored, translucent; for stereo, the anchor and the box: the
        // bottom's height against the screen plane (the camera's) and the
        // box's height (Surface8::set_depth).
        put(o, std::uint32_t(list.size()));
        for (const DrawItem& d : list) {
            const ShapeFrame* f = d.frame;
            const int left = d.mirrored ? d.sx + f->xoff - (f->width - 1) : d.sx - f->xoff;
            put(o, std::uint16_t(frame_id[f]));
            put(o, std::int16_t(left));
            put(o, std::int16_t(d.sy - f->yoff));
            put(o, std::int16_t(d.sx));
            put(o, std::int16_t(d.sy));
            put(o, std::int16_t(d.z - camera.z));
            put(o, std::int16_t(d.z_top - d.z));
            put(o, std::uint8_t(d.mirrored));
            put(o, std::uint8_t((d.shape_flags & ShapeInfo::kTranslucent) != 0));
        }
        for (const auto& page : pages) o.write(reinterpret_cast<const char*>(page.data()), std::streamsize(page.size()));
        // The references, for the console to score itself: half, then box.
        o.write(reinterpret_cast<const char*>(half_rgb.data()), std::streamsize(half_rgb.size() * 3));
        o.write(reinterpret_cast<const char*>(box_rgb.data()), std::streamsize(box_rgb.size() * 3));
        std::printf("  dump %s: %.2f MiB\n", dump.c_str(), mib(double(o.tellp())));
    }
    return 0;
}

int score(const std::string& ref_path, const std::string& out_path, const std::string& diff_path) {
    int w = 0, h = 0, w2 = 0, h2 = 0;
    const auto ref = read_ppm(ref_path, w, h);
    auto out = read_ppm(out_path, w2, h2);
    if (out && w2 == 2 * w && h2 == 2 * h) {
        // An 800x480 picture: filtered 2x2 here, as the reference.
        std::vector<Rgb8> box(std::size_t(w) * h);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                for (int k = 0; k < 3; ++k) {
                    int sum = 0;
                    for (int d = 0; d < 4; ++d) sum += (*out)[std::size_t(2 * y + d / 2) * w2 + 2 * x + d % 2][k];
                    box[std::size_t(y) * w + x][k] = std::uint8_t((sum + 2) / 4);
                }
        out = std::move(box);
        w2 = w, h2 = h;
    }
    if (!ref || !out || w != w2 || h != h2) {
        std::fprintf(stderr, "cannot read or sizes differ\n");
        return 1;
    }
    std::array<double, 3> sum{};
    std::array<std::vector<int>, 3> errs;
    std::size_t over16 = 0, exact = 0;
    int most = 0;
    std::vector<std::uint8_t> diff(std::size_t(w) * h * 3);
    for (std::size_t i = 0; i < ref->size(); ++i) {
        int m = 0;
        for (int k = 0; k < 3; ++k) {
            const int e = std::abs(int((*ref)[i][k]) - int((*out)[i][k]));
            sum[k] += e;
            errs[k].push_back(e);
            m = std::max(m, e);
            diff[i * 3 + k] = std::uint8_t(std::min(255, e * 4));
        }
        if (m > 16) ++over16;
        if (m == 0) ++exact;
        most = std::max(most, m);
    }
    std::printf("%s vs %s:", out_path.c_str(), ref_path.c_str());
    const char* names = "RGB";
    for (int k = 0; k < 3; ++k) {
        std::sort(errs[k].begin(), errs[k].end());
        std::printf("  %c mean %.2f p95 %d", names[k], sum[k] / ref->size(), errs[k][errs[k].size() * 95 / 100]);
    }
    std::printf("  max %d  >16: %.2f%%  exact %.2f%%\n", most, 100.0 * over16 / ref->size(), 100.0 * exact / ref->size());
    if (!diff_path.empty()) write_png_rgb(diff_path, w, h, diff.data());
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    SDL_SetMainReady();
    std::vector<std::string> pos;
    std::string dump, ref = "/tmp/gpusprites", diff;
    bool atlas = false, do_score = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--dump" && i + 1 < argc) dump = argv[++i];
        else if (a == "--ref" && i + 1 < argc) ref = argv[++i];
        else if (a == "--diff" && i + 1 < argc) diff = argv[++i];
        else if (a == "--atlas") atlas = true;
        else if (a == "--score") do_score = true;
        else pos.push_back(a);
    }
    try {
        if (do_score) {
            if (pos.size() < 2) return 2;
            return score(pos[0], pos[1], diff);
        }
        Data data(pos.empty() ? "data" : pos[0]);
        if (atlas) {
            std::vector<int> maps;
            for (std::size_t i = 1; i < pos.size(); ++i) maps.push_back(std::stoi(pos[i]));
            if (maps.empty()) maps = {1, 3, 5, 7, 9};
            return atlas_report(data, maps);
        }
        if (pos.size() < 2) {
            std::fprintf(stderr, "usage: gpusprites data --atlas [maps] | data MAP [cx cy] --dump F --ref P | --score A B\n");
            return 2;
        }
        std::optional<Camera> forced;
        if (pos.size() > 3) forced = Camera{std::stoi(pos[2]), std::stoi(pos[3]), 0};
        return scene(data, std::stoul(pos[1]), forced, dump, ref);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
