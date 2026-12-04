// Spike: the 3D lighting on the GPU world renderer (docs/3ds/gpu-lighting.md),
// from picalight (docs/3ds/pica-lighting.md) and gpusprites (docs/3ds/gpu-sprites.md).
//
// The GPU draws the world: the items' frames as quads writing palette indices
// (gpu-sprites.md), looked up through the fragment lighting's tables. The
// lighting then needs no CPU scan of the picture: each item's polygons (a
// billboard over its sprite, its box's faces over it: picalight's
// "--sprites" polygons) are lit by the fragment lighting into a 400x240 light
// buffer, kept to the item's own pixels by an alpha test on its frame, the
// last drawn on top (the depth test keeps the display list's order). The
// light buffer goes through the gamma tables, and the lookup pass multiplies
// each pixel's colour by its light: at 400x240, or at 800x480 (each 2x2
// block sharing a light) filtered 2x2.
//
// Usage: gpulight [data_dir] [map] [cx cy] [--ambient 0-4] --out PREFIX [--dump FILE]
//   PREFIX.png as picalight's; FILE: the frame for platform/3ds/gpulight, with
//   the references it scores itself against: the model at 400x240 and at
//   800x480 filtered, and upstream's lighting without shadows, bumps, smoke and
//   halos (the same two ways).

#define SDL_MAIN_HANDLED
#include "core/anim_dat.hpp"
#include "core/flex.hpp"
#include "core/palette.hpp"
#include "core/png_writer.hpp"
#include "core/typeflags.hpp"
#include "core/surface.hpp"
#include "core/xform.hpp"
#include "engine/world/ceiling_lights.hpp"
#include "engine/world/lighting.hpp"
#include "engine/world/render.hpp"
#include "engine/world/world.hpp"

#include <SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <tuple>
#include <string>
#include <vector>

using namespace crusader;

namespace {

constexpr int kFW = 800, kFH = 480;  // the view, drawn at half size
constexpr int kW = kFW / 2, kH = kFH / 2;
constexpr float kAmbient[] = {0.08f, 0.22f, 0.45f, 0.85f, 1.0f};
constexpr float kGamma = 1 / 2.2f;
constexpr int kMaxLights = 8;  // the PICA's
const Vec3 kToViewer{0.6124f, 0.6124f, 0.5f};

Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 operator*(Vec3 a, float k) { return {a.x * k, a.y * k, a.z * k}; }
float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 normalize(Vec3 v) {
    const float l = std::sqrt(dot(v, v));
    return l > 0 ? v * (1 / l) : v;
}

// Fixed point as the PICA keeps it.
float q8(float v) { return std::round(std::clamp(v, 0.0f, 1.0f) * 255) / 255; }
float q12(float v) { return std::round(std::clamp(v, 0.0f, 1.0f) * 4095) / 4095; }

// A lighting lookup table: 256 entries over [lo, hi], interpolated.
struct Lut {
    float lo = 0, hi = 1;
    float v[257]{};
    template <class F>
    Lut(float lo_, float hi_, F f) : lo(lo_), hi(hi_) {
        for (int i = 0; i <= 256; ++i) v[i] = q12(f(lo + (hi - lo) * i / 256.0f));
    }
    float operator()(float x) const {
        const float t = std::clamp((x - lo) / (hi - lo), 0.0f, 1.0f) * 256;
        const int i = std::min(255, int(t));
        return v[i] + (t - i) * (v[i + 1] - v[i]);
    }
};

const Lut kDistLut(0, 1, [](float t) { return t >= 1 ? 0.0f : (1 - t * t) * (1 - t * t); });

float smoothstep(float a, float b, float x) {
    const float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}

// a sx + b sy + c, over absolute screen positions (full size).
struct Lin {
    float a = 0, b = 0, c = 0;
    float at(float x, float y) const { return a * x + b * y + c; }
};
Lin operator-(Lin p, Lin q) { return {p.a - q.a, p.b - q.b, p.c - q.c}; }
Lin operator+(Lin p, float k) { return {p.a, p.b, p.c + k}; }

struct V2 {
    float x, y;
};

// Sutherland-Hodgman: the part of a convex polygon where h >= 0.
std::vector<V2> clip(const std::vector<V2>& in, Lin h) {
    std::vector<V2> out;
    for (std::size_t i = 0; i < in.size(); ++i) {
        const V2 a = in[i], b = in[(i + 1) % in.size()];
        const float fa = h.at(a.x, a.y), fb = h.at(b.x, b.y);
        if (fa >= 0) out.push_back(a);
        if ((fa >= 0) != (fb >= 0)) {
            const float t = fa / (fa - fb);
            out.push_back({a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t});
        }
    }
    return out;
}

struct Poly {
    std::vector<V2> v;  // absolute screen, full size
    Vec3 n;
    bool billboard = false;
    Lin px, py, pz;  // lighting space, less the origin
    Vec3 at(float sx, float sy) const { return {px.at(sx, sy), py.at(sx, sy), pz.at(sx, sy)}; }
    bool inside(float sx, float sy) const {
        // Convex, either winding.
        int sign = 0;
        for (std::size_t i = 0; i < v.size(); ++i) {
            const V2 a = v[i], b = v[(i + 1) % v.size()];
            const float e = (b.x - a.x) * (sy - a.y) - (b.y - a.y) * (sx - a.x);
            if (e == 0) continue;
            const int s = e > 0 ? 1 : -1;
            if (sign && s != sign) return false;
            sign = s;
        }
        return true;
    }
};

struct PItem {
    int slot = 0;
    Vec3 ambient;  // over kRange, as the register holds it
    bool liquid = false;
    std::vector<int> lights;
    std::vector<Poly> polys;
};

struct PLight {
    Vec3 pos, color;  // less the origin; colour halved
    float radius;
    Vec3 dir;
    float cos_inner, cos_outer;
    bool liquid;
    std::optional<Lut> spot;
};

// The surface's position as an affine function of the screen from its s
// (x + y of the point): x = (s + 4sx)/2, y = (s - 4sx)/2, z = s/8 - sy.
void set_position(Poly& p, Lin s, Vec3 origin) {
    p.px = {(s.a + 4) / 2, s.b / 2, s.c / 2 - origin.x};
    p.py = {(s.a - 4) / 2, s.b / 2, s.c / 2 - origin.y};
    p.pz = {s.a / 8 * kLightZScale, (s.b / 8 - 1) * kLightZScale, s.c / 8 * kLightZScale - origin.z};
}

// The polygons of an item (lighting.cpp, surface_s): a billboard through its
// box centre over its whole sprite, then for anything but a character the
// three faces where the view ray meets its box (within 24 of s).
std::vector<Poly> item_polys(const DrawItem& d, bool actor, int view_left, int view_top, Vec3 origin) {
    const float xl = float(d.x_left), xh = float(d.x), yl = float(d.y_far), yh = float(d.y);
    const float zl = float(d.z), zh = float(d.z_top);
    const Lin ux{-4, 0, 2 * xh}, uy{4, 0, 2 * yh}, uz{0, 8, 8 * zh};
    const Lin lx{-4, 0, 2 * xl}, ly{4, 0, 2 * yl}, lz{0, 8, 8 * zl};
    const float x0 = float(view_left + d.left), x1 = float(view_left + d.right);
    const float y0 = float(view_top + d.top), y1 = float(view_top + d.bottom);
    const std::vector<V2> rect{{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}};
    std::vector<Poly> out;
    Poly bb;
    bb.v = rect;
    bb.n = kToViewer;
    bb.billboard = true;
    set_position(bb, Lin{0, 0, (xl + xh + yl + yh) * 0.5f}, origin);
    out.push_back(bb);
    if (actor) return out;
    std::vector<V2> box = rect;
    for (const Lin& u : {ux, uy, uz})
        for (const Lin& l : {lx, ly, lz}) box = clip(box, (u - l) + 24);
    if (box.size() < 3) return out;
    const Lin faces[3] = {uz, ux, uy};
    const Vec3 normals[3] = {{0, 0, 1}, {1, 0, 0}, {0, 1, 0}};
    for (int f = 0; f < 3; ++f) {
        std::vector<V2> v = box;
        for (int g = 0; g < 3; ++g)
            if (g != f) v = clip(v, faces[g] - faces[f]);
        if (v.size() < 3) continue;
        Poly p;
        p.v = std::move(v);
        p.n = normals[f];
        set_position(p, faces[f], origin);
        out.push_back(std::move(p));
    }
    return out;
}

// Light is kept divided by kRange (the PICA's light colours, sums and the
// light buffer's 8 bits stop at 1). The picture's colour is the pixel's
// times the light's gamma, divided by kScale (a combiner's output scale).
float kRange = 4, kScale = 2;

// The gamma pass (pica-lighting.md): the light buffer read as a normal map,
// n = 2 rgb - 1; two directional lights, (1, 0, 0) and (0, 0, 1), and the
// view (0, 1, 0) make the reflection tables' inputs n.x, n.y, n.z: each
// channel's table holds its gamma. 256 entries over [-1, 1], interpolated.
struct GammaPass {
    std::optional<Lut> lut;
    GammaPass() {
        lut.emplace(-1.0f, 1.0f, [](float n) {
            const float t = (n + 1) / 2;
            return std::pow(kRange * t, kGamma) / kScale;
        });
    }
    float g(float t) const { return (*lut)(2 * t - 1); }  // t: the light buffer's, 8 bits
};

struct Stats {
    double sum = 0;
    std::vector<int> errs;
    int over16 = 0;
    void add(std::uint32_t p, std::uint32_t q) {
        int most = 0;
        for (int s = 0; s < 24; s += 8) {
            const int e = std::abs(int((p >> s) & 255) - int((q >> s) & 255));
            sum += e;
            most = std::max(most, e);
        }
        errs.push_back(most);
        if (most > 16) ++over16;
    }
    void print(const char* name) {
        std::sort(errs.begin(), errs.end());
        const std::size_t n = errs.size();
        std::printf("  %-34s mean %5.2f  p95 %3d  p99 %3d  >16: %5.2f%%\n", name, sum / (3.0 * n), errs[n * 95 / 100],
                    errs[n * 99 / 100], 100.0 * over16 / n);
    }
};

std::uint32_t rgb(float r, float g, float b) {
    auto c = [](float v) { return std::uint32_t(std::lround(std::clamp(v, 0.0f, 1.0f) * 255)); };
    return 0xFF000000u | c(r) << 16 | c(g) << 8 | c(b);
}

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

template <class T>
void put(std::ofstream& o, const T& v) {
    o.write(reinterpret_cast<const char*>(&v), sizeof v);
}

}  // namespace

int main(int argc, char** argv) {
    SDL_SetMainReady();
    std::filesystem::path data = "data", save, dump;
    std::string out;
    std::size_t map = 1;
    std::optional<Camera> forced;
    int ambient = 2;
    bool owned = false;  // --owned: picalight's polygons over each item's own pixels
    int extra_lights = 0;  // --lights N: N coloured lights over the surfaces (a firefight's flashes)  // polygons over each item's own pixels (else over its whole sprite)
    std::vector<std::string> pos;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--out" && i + 1 < argc) out = argv[++i];
        else if (a == "--dump" && i + 1 < argc) dump = argv[++i];
        else if (a == "--save" && i + 1 < argc) save = argv[++i];
        else if (a == "--ambient" && i + 1 < argc) ambient = std::clamp(std::stoi(argv[++i]), 0, 4);
        else if (a == "--range" && i + 1 < argc) kRange = std::stof(argv[++i]);
        else if (a == "--owned") owned = true;
        else if (a == "--lights" && i + 1 < argc) extra_lights = std::stoi(argv[++i]);
        else if (a == "--scale" && i + 1 < argc) kScale = std::stof(argv[++i]);
        else pos.push_back(a);
    }
    if (pos.size() > 0) data = pos[0];
    if (pos.size() > 1) map = std::stoul(pos[1]);
    if (pos.size() > 3) forced = Camera{std::stoi(pos[2]), std::stoi(pos[3]), 0};
    if (out.empty()) {
        std::fprintf(stderr, "usage: picalight [data] [map] [cx cy] [--save F] [--ambient 0-4] --out PREFIX [--dump F]\n");
        return 2;
    }

    const auto fixed = FlexArchive::open(data / "STATIC/FIXED.DAT");
    const auto shapes_flex = FlexArchive::open(data / "STATIC/SHAPES.FLX");
    const auto globs = FlexArchive::open(data / "STATIC/GLOB.FLX");
    const auto typeflags = load_typeflags(data / "STATIC/TYPEFLAG.DAT");
    const auto palette = Palette::load(data / "STATIC/GAMEPAL.PAL");
    const auto xform = XformTable::load(data / "STATIC/XFORMPAL.DAT");
    ShapeCache shapes(shapes_flex, ShapeLayout::World);
    std::optional<AnimDat> anims;
    try {
        anims = AnimDat::load(data / "STATIC/ANIM.DAT");
    } catch (const std::exception&) {
    }
    set_ceiling_lights_dirs({CRUSADER_CEILING_LIGHTS_DIR});
    WorldLighting lighting(shapes, xform, anims ? &*anims : nullptr);

    World world(typeflags);
    Camera camera;
    if (!save.empty()) {
        world.load_saved_items(FlexArchive::open(save));
        world.expand_glob_eggs(globs);
        if (const Item* player = world.get(1)) {
            map = player->map_number;
            camera = {world_from_usecode(player->x), world_from_usecode(player->y), player->z};
        }
    } else {
        world.load_fixed_map(fixed, map);
        world.expand_glob_eggs(globs);
        camera = map_centre(world);
    }
    if (forced) camera = *forced;

    // The picture, captured, lit by the port twice: as it is, and with only
    // what the PICA model attempts (no shadows, bumps, smoke or halos).
    LightingOptions full;
    full.ambient = kAmbient[ambient];
    LightingOptions core = full;
    core.shadows = false;
    core.bump = false;
    core.smoke = false;
    core.halos = false;
    const int left = ((camera.x - camera.y) >> 2) - kFW / 2;
    const int top = (((camera.x + camera.y) >> 3) - camera.z) - kFH / 2;
    const auto list = build_display_list(world, shapes, View{left, top}, kFW, kFH);
    Surface8 screen(kFW, kFH);
    draw_display_list(screen, list, &xform);
    std::vector<PointLight> extra;
    add_ceiling_lights(ceiling_lights(static_cast<int>(map)), full.ambient, extra);
    std::vector<std::uint32_t> ref_full(kFW * kFH), ref_core(kFW * kFH);
    lighting.capture(world, list, screen, left, top, palette, full, 0);
    {
        // Spread over the view on a fixed sequence (R2), 30 z units over the surface.
        const Vec3 colours[] = {{1.6f, 1.2f, 0.6f}, {0.6f, 0.9f, 1.6f}, {1.7f, 0.5f, 0.3f}, {0.6f, 1.6f, 0.7f}};
        for (int k = 0, tries = 0; k < extra_lights && tries < extra_lights * 20; ++tries) {
            const double a = std::fmod(0.5 + tries * 0.7548776662, 1.0), b = std::fmod(0.5 + tries * 0.5698402910, 1.0);
            if (const auto at = lighting.light_spot(int(a * kFW), int(b * kFH), 30)) {
                extra.push_back({*at, colours[k % 4], 500.0f + 100.0f * (k % 5)});
                ++k;
            }
        }
    }
    lighting.shade(world, screen, palette, full, extra, ref_full.data());
    lighting.capture(world, list, screen, left, top, palette, core, 0);
    lighting.shade(world, screen, palette, core, extra, ref_core.data());
    const auto cap = lighting.capture_view();
    const auto& lin = lighting.linear_palette();
    const std::vector<PointLight>& lights = lighting.lights();

    // The colour each palette entry shows at light 1 (the port's: linear, then gamma).
    std::array<Vec3, 256> albedo{};
    for (int c = 0; c < 256; ++c)
        albedo[c] = {std::pow(lin[c].x, kGamma), std::pow(lin[c].y, kGamma), std::pow(lin[c].z, kGamma)};
    for (auto& a : albedo) a = {q8(a.x), q8(a.y), q8(a.z)};

    const Vec3 origin{float(camera.x), float(camera.y), float(camera.z) * kLightZScale};
    std::vector<PLight> plights;
    for (const PointLight& L : lights) {
        PLight p{L.pos - origin, {q8(L.color.x / kRange), q8(L.color.y / kRange), q8(L.color.z / kRange)}, L.radius, L.dir,
                 L.cos_inner, L.cos_outer, L.liquid, std::nullopt};
        if (L.dir.x != 0 || L.dir.y != 0 || L.dir.z != 0) {
            const float ci = L.cos_inner, co = L.cos_outer;
            p.spot.emplace(-1.0f, 1.0f, [=](float x) { return smoothstep(co, ci, x); });
        }
        plights.push_back(std::move(p));
    }

    // Per pixel of the half-size picture: how the background pass shows it
    // (as it is, or at the ambient light) and the slot of the item lighting it.
    enum Kind : std::uint8_t { kAsIs, kAmbientOnly, kLit };
    std::vector<std::uint8_t> kind(kW * kH), slot(kW * kH, 0), col(kW * kH);
    int counts[3]{}, glow_pixels = 0, liquid_pixels = 0;
    for (int y = 0; y < kH; ++y)
        for (int x = 0; x < kW; ++x) {
            const std::size_t j = std::size_t(2 * y) * kFW + 2 * x, h = std::size_t(y) * kW + x;
            const int c = screen.pixels[j];
            col[h] = std::uint8_t(c);
            const std::int32_t o = cap.owner[j];
            Kind k = kLit;
            if (c != cap.world[j] || cap.emissive[j]) k = kAsIs;
            else if (o < 0) k = kAmbientOnly;
            else if (c >= 1 && c <= 14) k = kAsIs, ++glow_pixels;  // colour-cycled: glows, left as it is
            if (k == kLit) {
                slot[h] = std::uint8_t(o % 255 + 1);
                if (cap.liquid[o]) ++liquid_pixels;
            }
            kind[h] = k;
            ++counts[k];
        }

    // The items: polygons, ambient, lights.
    const float amb = full.ambient;
    std::vector<PItem> items(cap.list.size());
    int over_limit = 0;
    std::size_t poly_count = 0, vert_count = 0;
    for (std::size_t i = 0; i < cap.list.size(); ++i) {
        const DrawItem& d = cap.list[i];
        PItem& it = items[i];
        it.slot = int(i % 255 + 1);
        it.liquid = cap.liquid[i] != 0;
        it.polys = item_polys(d, cap.actor[i] != 0, cap.view_left, cap.view_top, origin);
        for (const Poly& p : it.polys) ++poly_count, vert_count += p.v.size();
        const Vec3 lo{float(d.x_left), float(d.y_far), float(d.z) * kLightZScale};
        const Vec3 hi{float(d.x), float(d.y), float(d.z_top) * kLightZScale};
        const Vec3 centre = (lo + hi) * 0.5f;
        const float dim = it.liquid ? 1.0f : liquid_dim(lights, nullptr, centre);
        it.ambient = {q8(amb * dim / kRange), q8(amb * dim * 1.02f / kRange), q8(amb * dim * 1.12f / kRange)};
        // The lights reaching its box, the strongest at its nearest point first.
        std::vector<std::pair<float, int>> reach;
        for (std::size_t l = 0; l < lights.size(); ++l) {
            const PointLight& L = lights[l];
            if (it.liquid && L.liquid) continue;
            const Vec3 near{std::clamp(L.pos.x, lo.x, hi.x), std::clamp(L.pos.y, lo.y, hi.y),
                            std::clamp(L.pos.z, lo.z, hi.z)};
            const Vec3 to = L.pos - near;
            const float f = 1 - dot(to, to) / (L.radius * L.radius);
            if (f <= 0) continue;
            reach.push_back({f * f * (L.color.x * 0.3f + L.color.y * 0.59f + L.color.z * 0.11f), int(l)});
        }
        std::sort(reach.begin(), reach.end(), [](auto& a, auto& b) { return a.first > b.first; });
        if (reach.size() > kMaxLights) ++over_limit;
        for (std::size_t k = 0; k < reach.size() && k < kMaxLights; ++k) it.lights.push_back(reach[k].second);
    }

    // Over its own pixels only: the PICA lights every fragment before the
    // alpha test drops those of other items, so polygons over whole sprites
    // light the screen about 10 times over (pica-lighting.md, On the console).
    // Per row, the runs of pixels an item owns on one face (the last of its
    // polygons containing the pixel, as drawn), merged down the rows where a
    // run starts and ends at the same columns: rectangles on pixel edges.
    std::vector<std::uint8_t> face_of(kW * kH, 255);
    std::vector<std::vector<Poly>> faces(items.size());
    for (std::size_t i = 0; i < items.size(); ++i) faces[i] = items[i].polys;
    if (owned) {
        struct Rect {
            int x0, x1, y0, y1;
        };
        std::vector<std::vector<std::vector<Rect>>> rects(items.size());  // item, polygon
        for (std::size_t i = 0; i < items.size(); ++i) rects[i].resize(items[i].polys.size());
        std::map<std::tuple<int, int, int, int>, std::size_t> open, next;  // (item, poly, x0, x1) -> rect
        for (int y = 0; y < kH; ++y) {
            next.clear();
            int x = 0;
            while (x < kW) {
                auto key_at = [&](int px) -> std::pair<int, int> {
                    const std::size_t h = std::size_t(y) * kW + px;
                    if (kind[h] != kLit) return {-1, -1};
                    const int o = cap.owner[std::size_t(2 * y) * kFW + 2 * px];
                    const float sx = cap.view_left + 2 * px + 0.5f, sy = cap.view_top + 2 * y + 0.5f;
                    int hit = -1;
                    for (std::size_t k = 0; k < items[o].polys.size(); ++k)
                        if (items[o].polys[k].inside(sx, sy)) hit = int(k);
                    return {o, hit};
                };
                const auto key = key_at(x);
                int end = x + 1;
                if (key.second >= 0)
                    while (end < kW && key_at(end) == key) ++end;
                for (int k = x; k < end; ++k) face_of[std::size_t(y) * kW + k] = std::uint8_t(key.second);
                if (key.second >= 0) {
                    auto& list = rects[key.first][key.second];
                    const auto k = std::make_tuple(key.first, key.second, x, end);
                    if (const auto it = open.find(k); it != open.end()) {
                        list[it->second].y1 = y + 1;
                        next[k] = it->second;
                    } else {
                        list.push_back({x, end, y, y + 1});
                        next[k] = list.size() - 1;
                    }
                }
                x = end;
            }
            std::swap(open, next);
        }
        poly_count = vert_count = 0;
        std::size_t fragments = 0;
        for (std::size_t i = 0; i < items.size(); ++i) {
            std::vector<Poly> polys;
            for (std::size_t k = 0; k < items[i].polys.size(); ++k)
                for (const Rect& r : rects[i][k]) {
                    Poly p = items[i].polys[k];
                    // Half-size pixel edge x is full-size 2x - 0.5 (its centre 2x + 0.5).
                    const float x0 = cap.view_left + 2 * r.x0 - 0.5f, x1 = cap.view_left + 2 * r.x1 - 0.5f;
                    const float y0 = cap.view_top + 2 * r.y0 - 0.5f, y1 = cap.view_top + 2 * r.y1 - 0.5f;
                    p.v = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}};
                    polys.push_back(std::move(p));
                    fragments += std::size_t(r.x1 - r.x0) * (r.y1 - r.y0);
                    ++poly_count, vert_count += 4;
                }
            items[i].polys = std::move(polys);
        }
        std::printf("owned pixels: %zu rectangles, %zu fragments lit\n", poly_count, fragments);
    }

    const GammaPass tev;
    // The liquids' glow (lighting.cpp, shade_point): a light of kLiquidTint x
    // 2 x the noise, added by the first combiner stage; on the PICA the noise
    // is the procedural texture's, here the port's own (an upper bound).
    const Vec3 tint{0.35f * 2 * 1.3f / kRange, 1.0f * 2 * 1.3f / kRange, 0.15f * 2 * 1.3f / kRange};
    auto glow_at = [&](const PItem& it, Vec3 p) {
        if (!it.liquid) return Vec3{};
        const float g = q8(liquid_glow(p + origin, 0) / 1.3f);
        return Vec3{g * q8(tint.x), g * q8(tint.y), g * q8(tint.z)};
    };
    // Light to colour: the combiners.
    auto shade = [&](Vec3 a, Vec3 t, Vec3 glow) {
        const Vec3 u{q8(t.x + glow.x), q8(t.y + glow.y), q8(t.z + glow.z)};
        return rgb(q8(a.x * q8(tev.g(u.x)) * kScale), q8(a.y * q8(tev.g(u.y)) * kScale),
                   q8(a.z * q8(tev.g(u.z)) * kScale));
    };
    // The PICA's fragment lighting at a point: the light over kRange, 8 bits a channel.
    auto light_at = [&](const PItem& it, Vec3 p, Vec3 n) {
        Vec3 sum = it.ambient;
        for (int l : it.lights) {
            const PLight& L = plights[l];
            const Vec3 to = L.pos - p;
            const float dist = std::max(std::sqrt(dot(to, to)), 1e-3f);
            const float ndl = std::max(0.0f, dot(n, to) / dist);
            const float da = kDistLut(dist / L.radius);
            const float sp = L.spot ? (*L.spot)(-dot(to, L.dir) / dist) : 1.0f;
            sum = sum + L.color * (ndl * da * sp);
        }
        return Vec3{q8(sum.x), q8(sum.y), q8(sum.z)};
    };

    // The background pass, then each item's polygons in draw order, kept to
    // their slot's pixels (alpha test).
    const Vec3 amb_g{std::pow(amb, kGamma), std::pow(amb * 1.02f, kGamma), std::pow(amb * 1.12f, kGamma)};
    std::vector<std::uint32_t> pica(kW * kH), pica_lin(kW * kH), pica_sil(kW * kH);
    // The light buffer as the GPU makes it: cleared to the ambient, each lit
    // pixel the light (and glow) of the item shown there.
    const Vec3 amb_clear{q8(amb / kRange), q8(amb * 1.02f / kRange), q8(amb * 1.12f / kRange)};
    std::vector<Vec3> lightbuf(kW * kH, amb_clear);
    for (int h = 0; h < kW * kH; ++h) {
        const Vec3 a = albedo[col[h]];
        const Rgb& c = palette.colors[col[h]];
        const std::size_t j = std::size_t(2 * (h / kW)) * kFW + 2 * (h % kW);
        std::uint32_t v;
        if (kind[h] != kAsIs) v = rgb(a.x * amb_g.x, a.y * amb_g.y, a.z * amb_g.z);
        else if (cap.world[j] != col[h]) v = 0xFF000000u | std::uint32_t{c.r} << 16 | std::uint32_t{c.g} << 8 | c.b;
        else v = rgb(a.x, a.y, a.z);  // a flash, or a colour-cycled pixel
        pica[h] = pica_lin[h] = pica_sil[h] = v;
    }
    for (const PItem& it : items)
        for (const Poly& p : it.polys) {
            float bx0 = 1e9f, by0 = 1e9f, bx1 = -1e9f, by1 = -1e9f;
            for (const V2& v : p.v) bx0 = std::min(bx0, v.x), by0 = std::min(by0, v.y), bx1 = std::max(bx1, v.x),
                                    by1 = std::max(by1, v.y);
            // Half-size pixel (x, y) samples the full one (2x, 2y): its centre at 2x + 0.5.
            const int hx0 = std::max(0, int(std::floor((bx0 - cap.view_left - 0.5f) / 2)));
            const int hx1 = std::min(kW - 1, int(std::ceil((bx1 - cap.view_left - 0.5f) / 2)));
            const int hy0 = std::max(0, int(std::floor((by0 - cap.view_top - 0.5f) / 2)));
            const int hy1 = std::min(kH - 1, int(std::ceil((by1 - cap.view_top - 0.5f) / 2)));
            for (int y = hy0; y <= hy1; ++y)
                for (int x = hx0; x <= hx1; ++x) {
                    const std::size_t h = std::size_t(y) * kW + x;
                    if (slot[h] != it.slot) continue;
                    const float sx = cap.view_left + 2 * x + 0.5f, sy = cap.view_top + 2 * y + 0.5f;
                    if (!p.inside(sx, sy)) continue;
                    const Vec3 a = albedo[col[h]];
                    const Vec3 pt = p.at(sx, sy);
                    const Vec3 t = light_at(it, pt, p.n);
                    const Vec3 glow = glow_at(it, pt);
                    pica[h] = shade(a, t, glow);
                    lightbuf[h] = {q8(t.x + glow.x), q8(t.y + glow.y), q8(t.z + glow.z)};
                    pica_lin[h] = rgb(a.x * (t.x + glow.x) * kRange, a.y * (t.y + glow.y) * kRange,
                                      a.z * (t.z + glow.z) * kRange);
                    // As with a normal map of the sprites' silhouettes (an atlas).
                    Vec3 n = p.n, up, un;
                    if (p.billboard && lighting.point_normal_at(2 * x, 2 * y, false, up, un)) n = un;
                    const Vec3 ts = light_at(it, pt, n);
                    pica_sil[h] = shade(a, ts, glow);
                }
        }

    // Half-size references, and the geometry checked against the port's.
    std::vector<std::uint32_t> half_full(kW * kH), half_core(kW * kH);
    double pos_err = 0, pos_most = 0;
    int pos_n = 0, normal_off = 0;
    for (int y = 0; y < kH; ++y)
        for (int x = 0; x < kW; ++x) {
            const std::size_t j = std::size_t(2 * y) * kFW + 2 * x, h = std::size_t(y) * kW + x;
            half_full[h] = ref_full[j];
            half_core[h] = ref_core[j];
            if (kind[h] != kLit) continue;
            Vec3 up, un;
            if (!lighting.point_normal_at(2 * x, 2 * y, false, up, un)) continue;
            const PItem& it = items[std::size_t(cap.owner[j])];
            const float sx = cap.view_left + 2 * x + 0.5f, sy = cap.view_top + 2 * y + 0.5f;
            const Poly* hit = nullptr;
            for (const Poly& p : it.polys)
                if (p.inside(sx, sy)) hit = &p;  // the last drawn wins
            if (!hit) continue;
            const Vec3 e = hit->at(sx, sy) - (up - origin);
            const float d = std::sqrt(dot(e, e));
            pos_err += d, pos_most = std::max<double>(pos_most, d), ++pos_n;
            if (!hit->billboard && dot(hit->n, un) < 0.99f) ++normal_off;
        }

    std::printf("map %zu camera (%d, %d), ambient %.2f, %zu lights, %zu items (%d over %d lights), %zu polygons, "
                "%zu vertices\n",
                map, camera.x, camera.y, amb, lights.size(), items.size(), over_limit, kMaxLights, poly_count,
                vert_count);
    std::printf("pixels: %d lit by items, %d ambient only, %d as they are (%d colour-cycled), %d of liquids\n",
                counts[kLit], counts[kAmbientOnly], counts[kAsIs], glow_pixels, liquid_pixels);
    std::printf("geometry: position off by %.3f on average, %.3f at most (lighting units), face normal off at %d "
                "pixels, of %d\n",
                pos_n ? pos_err / pos_n : 0.0, pos_most, normal_off, pos_n);
    std::printf("light / %.0f in the light buffer, gamma / %.0f from the reflection tables\n", kRange, kScale);
    std::printf("error against the port without shadows, bumps, smoke, halos (0..255 a channel):\n");
    {
        Stats s;
        for (int h = 0; h < kW * kH; ++h) s.add(pica[h], half_core[h]);
        s.print("PICA model");
    }
    {
        Stats s;
        for (int h = 0; h < kW * kH; ++h) s.add(pica_sil[h], half_core[h]);
        s.print("PICA model, silhouette normal map");
    }
    {
        Stats s, l;
        for (int h = 0; h < kW * kH; ++h) {
            const std::int32_t o = cap.owner[std::size_t(2 * (h / kW)) * kFW + 2 * (h % kW)];
            (kind[h] == kLit && cap.liquid[o] ? l : s).add(pica_sil[h], half_core[h]);
        }
        if (!s.errs.empty()) s.print("  of it, off the liquids");
        if (!l.errs.empty()) l.print("  of it, on the liquids");
    }
    {
        Stats s;
        for (int h = 0; h < kW * kH; ++h) s.add(pica_lin[h], half_core[h]);
        s.print("PICA model, no gamma (linear)");
    }
    {
        Stats s;
        for (int h = 0; h < kW * kH; ++h) s.add(half_full[h], half_core[h]);
        s.print("the port with all its lighting");
    }
    {
        Stats s;
        for (int h = 0; h < kW * kH; ++h) s.add(pica_sil[h], half_full[h]);
        s.print("PICA model (normal map) vs all");
    }

    // The sheet: port (all) | port (core) / PICA | difference x4.
    std::vector<std::uint8_t> sheet(std::size_t(kFW) * kFH * 3);
    auto blit = [&](const std::vector<std::uint32_t>& img, int ox, int oy) {
        for (int y = 0; y < kH; ++y)
            for (int x = 0; x < kW; ++x) {
                const std::uint32_t v = img[std::size_t(y) * kW + x];
                std::uint8_t* o = &sheet[(std::size_t(oy + y) * kFW + ox + x) * 3];
                o[0] = std::uint8_t(v >> 16), o[1] = std::uint8_t(v >> 8), o[2] = std::uint8_t(v);
            }
    };
    std::vector<std::uint32_t> diff(kW * kH);
    for (int h = 0; h < kW * kH; ++h) {
        std::uint32_t v = 0xFF000000u;
        for (int s = 0; s < 24; s += 8) {
            const int e = std::abs(int((pica_sil[h] >> s) & 255) - int((half_core[h] >> s) & 255));
            v |= std::uint32_t(std::min(255, e * 4)) << s;
        }
        diff[h] = v;
    }
    blit(half_full, 0, 0);
    blit(half_core, kW, 0);
    blit(pica_sil, 0, kH);
    blit(diff, kW, kH);
    write_png_rgb(out + ".png", kFW, kFH, sheet.data());
    {
        std::vector<std::uint8_t> one(std::size_t(kW) * kH * 3);
        for (int h = 0; h < kW * kH; ++h)
            one[h * 3] = std::uint8_t(pica[h] >> 16), one[h * 3 + 1] = std::uint8_t(pica[h] >> 8),
            one[h * 3 + 2] = std::uint8_t(pica[h]);
        write_png_rgb(out + "-pica.png", kW, kH, one.data());
        for (int h = 0; h < kW * kH; ++h)
            one[h * 3] = std::uint8_t(half_core[h] >> 16), one[h * 3 + 1] = std::uint8_t(half_core[h] >> 8),
            one[h * 3 + 2] = std::uint8_t(half_core[h]);
        write_png_rgb(out + "-port.png", kW, kH, one.data());
    }
    std::printf("-> %s.png (port | port without shadows etc. / PICA model | difference x4)\n", out.c_str());

    // The GPU's picture, modelled: the colour (at light 1) of each pixel
    // times the gamma of its light-buffer pixel; the colour-cycled ones as
    // they are (upstream's glow). At 400x240, and at 800x480 (light from
    // pixel (x/2, y/2)) filtered 2x2.
    auto model_px = [&](int c, const Vec3& u) {
        const Vec3 a = albedo[c];
        if (c >= 1 && c <= 14) return rgb(a.x, a.y, a.z);
        return rgb(q8(a.x * q8(tev.g(u.x)) * kScale), q8(a.y * q8(tev.g(u.y)) * kScale), q8(a.z * q8(tev.g(u.z)) * kScale));
    };
    using Rgb8 = std::array<std::uint8_t, 3>;
    auto rgb8 = [](std::uint32_t v) { return Rgb8{std::uint8_t(v >> 16), std::uint8_t(v >> 8), std::uint8_t(v)}; };
    std::vector<Rgb8> model400(kW * kH), model800(kW * kH), core_half(kW * kH), core_box(kW * kH);
    for (int y = 0; y < kH; ++y)
        for (int x = 0; x < kW; ++x) {
            const std::size_t h = std::size_t(y) * kW + x;
            model400[h] = rgb8(model_px(col[h], lightbuf[h]));
            core_half[h] = rgb8(half_core[h]);
            int m[3]{}, c[3]{};
            for (int d = 0; d < 4; ++d) {
                const std::size_t j = std::size_t(2 * y + d / 2) * kFW + 2 * x + d % 2;
                const Rgb8 v = rgb8(model_px(screen.pixels[j], lightbuf[h])), r = rgb8(ref_core[j]);
                for (int k = 0; k < 3; ++k) m[k] += v[k], c[k] += r[k];
            }
            for (int k = 0; k < 3; ++k) model800[h][k] = std::uint8_t((m[k] + 2) / 4), core_box[h][k] = std::uint8_t((c[k] + 2) / 4);
        }
    {
        auto score = [](const char* name, const std::vector<Rgb8>& a, const std::vector<Rgb8>& b) {
            double sum = 0;
            std::vector<int> e;
            for (std::size_t i = 0; i < a.size(); ++i) {
                int m = 0;
                for (int k = 0; k < 3; ++k) {
                    const int d = std::abs(int(a[i][k]) - int(b[i][k]));
                    sum += d, m = std::max(m, d);
                }
                e.push_back(m);
            }
            std::sort(e.begin(), e.end());
            std::printf("  %-44s mean %5.2f  p95 %3d\n", name, sum / (3.0 * a.size()), e[e.size() * 95 / 100]);
        };
        std::printf("the GPU world's lighting (light buffer at 400x240):\n");
        score("model 400x240 vs upstream (core), half", model400, core_half);
        score("model 800x480 filtered vs upstream (core), filtered", model800, core_box);
    }

    if (!dump.empty()) {
        if (owned) {
            std::fprintf(stderr, "--dump needs the polygons over whole sprites (no --owned)\n");
            return 2;
        }
        // The frames, packed (gpusprites): 1024-wide pages of palette indices,
        // 0 transparent, colour 0 at an index no frame uses.
        constexpr int kPage = 1024;
        std::map<const ShapeFrame*, int> frame_id;
        std::vector<const ShapeFrame*> frames;
        for (const DrawItem& d : cap.list)
            if (frame_id.emplace(d.frame, int(frames.size())).second) frames.push_back(d.frame);
        std::array<std::size_t, 256> used{};
        for (const ShapeFrame* f : frames)
            for (int y = 0; y < f->height; ++y)
                for (int x = 0; x < f->width; ++x)
                    if (const int c = f->pixel(x, y); c >= 0) ++used[c];
        int zero_as = 0;
        for (int c = 255; c > 14 && used[0]; --c)
            if (!used[c]) {
                zero_as = c;
                break;
            }
        std::vector<std::size_t> order(frames.size());
        for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return frames[a]->height > frames[b]->height; });
        struct At {
            int page = 0, x = 0, y = 0;
        };
        std::vector<At> at(frames.size());
        std::vector<int> page_h;
        int px = 0, py = 0, shelf = 0;
        for (std::size_t i : order) {
            const int w = frames[i]->width, h = frames[i]->height;
            if (!w || !h) continue;
            if (page_h.empty() || px + w > kPage) {
                py += shelf, px = 0, shelf = 0;
                if (page_h.empty() || py + h > kPage) page_h.push_back(0), py = 0;
            }
            at[i] = {int(page_h.size() - 1), px, py};
            px += w, shelf = std::max(shelf, h);
            page_h.back() = std::max(page_h.back(), py + h);
        }
        std::vector<std::vector<std::uint8_t>> pages(page_h.size());
        for (std::size_t pg = 0; pg < pages.size(); ++pg) {
            int ph = 8;
            while (ph < page_h[pg]) ph *= 2;
            pages[pg].assign(std::size_t(kPage) * ph, 0);
        }
        for (std::size_t i = 0; i < frames.size(); ++i)
            for (int y = 0; y < frames[i]->height; ++y)
                for (int x = 0; x < frames[i]->width; ++x)
                    if (const int c = frames[i]->pixel(x, y); c >= 0)
                        pages[at[i].page][std::size_t(at[i].y + y) * kPage + at[i].x + x] = std::uint8_t(c == 0 ? zero_as : c);

        std::ofstream o(dump, std::ios::binary);
        o.write("GLT1", 4);
        put(o, std::uint16_t(kFW)), put(o, std::uint16_t(kFH));
        put(o, std::int32_t(cap.view_left)), put(o, std::int32_t(cap.view_top));
        put(o, origin);
        put(o, amb_clear), put(o, kRange), put(o, kScale), put(o, Vec3{q8(tint.x), q8(tint.y), q8(tint.z)});
        for (int c = 0; c < 256; ++c)
            put(o, std::uint8_t(std::lround(albedo[c].x * 255))), put(o, std::uint8_t(std::lround(albedo[c].y * 255))),
                put(o, std::uint8_t(std::lround(albedo[c].z * 255)));
        put(o, std::uint8_t(zero_as));
        put(o, std::uint32_t(pages.size()));
        for (const auto& pg : pages) put(o, std::uint16_t(kPage)), put(o, std::uint16_t(pg.size() / kPage));
        put(o, std::uint32_t(frames.size()));
        for (std::size_t i = 0; i < frames.size(); ++i)
            put(o, std::uint16_t(at[i].page)), put(o, std::uint16_t(at[i].x)), put(o, std::uint16_t(at[i].y)),
                put(o, std::uint16_t(frames[i]->width)), put(o, std::uint16_t(frames[i]->height));
        put(o, std::uint32_t(plights.size()));
        for (const PLight& L : plights) {
            put(o, L.pos), put(o, L.color), put(o, L.radius), put(o, L.dir), put(o, L.cos_inner), put(o, L.cos_outer);
            put(o, std::uint8_t(L.liquid));
        }
        // Items in draw order: the frame's top-left (view pixels), mirrored,
        // actor, liquid; the box (world units, z unscaled); the ambient over
        // kRange; the lights chosen here (the console chooses its own).
        put(o, std::uint32_t(items.size()));
        for (std::size_t i = 0; i < items.size(); ++i) {
            const DrawItem& d = cap.list[i];
            const ShapeFrame* f = d.frame;
            put(o, std::uint16_t(frame_id[f]));
            put(o, std::int16_t(d.left)), put(o, std::int16_t(d.top));
            put(o, std::uint8_t(d.mirrored)), put(o, std::uint8_t(cap.actor[i])), put(o, std::uint8_t(items[i].liquid));
            for (float v : {float(d.x_left), float(d.x), float(d.y_far), float(d.y), float(d.z), float(d.z_top)}) put(o, v);
            put(o, items[i].ambient);
            put(o, std::uint8_t(items[i].lights.size()));
            for (int l : items[i].lights) put(o, std::uint16_t(l));
        }
        for (const auto& pg : pages) o.write(reinterpret_cast<const char*>(pg.data()), std::streamsize(pg.size()));
        // The liquids' glow per pixel (a stand-in for the procedural texture).
        for (int h = 0; h < kW * kH; ++h) {
            const std::size_t j = std::size_t(2 * (h / kW)) * kFW + 2 * (h % kW);
            std::uint8_t g = 0;
            Vec3 up, un;
            if (cap.owner[j] >= 0 && cap.liquid[std::size_t(cap.owner[j])] &&
                lighting.point_normal_at(2 * (h % kW), 2 * (h / kW), false, up, un))
                g = std::uint8_t(std::lround(q8(liquid_glow(up, 0) / 1.3f) * 255));
            put(o, g);
        }
        for (const auto* img : {&model400, &model800, &core_half, &core_box})
            o.write(reinterpret_cast<const char*>(img->data()), std::streamsize(img->size() * 3));
        // The light buffer and its gamma as the model has them (8 bits a channel).
        for (int h = 0; h < kW * kH; ++h)
            for (float v : {lightbuf[h].x, lightbuf[h].y, lightbuf[h].z}) put(o, std::uint8_t(std::lround(v * 255)));
        for (int h = 0; h < kW * kH; ++h)
            for (float v : {lightbuf[h].x, lightbuf[h].y, lightbuf[h].z}) put(o, std::uint8_t(std::lround(q8(tev.g(v)) * 255)));
        std::printf("-> %s (%lld bytes, %zu pages, %zu frames)\n", dump.string().c_str(), static_cast<long long>(o.tellp()),
                    pages.size(), frames.size());
    }
    return 0;
}
