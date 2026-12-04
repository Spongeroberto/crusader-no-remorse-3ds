// Spike: the 3D lighting on the GPU world renderer (docs/3ds/gpu-lighting.md).
//
// The GPU draws the world (docs/3ds/gpu-sprites.md) and lights it
// (docs/3ds/pica-lighting.md) with no scan of the picture by the CPU. Frames
// from the PC tool `gpulight --dump`; four passes:
//
//   1. index   each item's frame a quad (L8 atlas, alpha test on the index)
//              into a 1024x512 buffer of palette indices, at 800x480 or 400x240
//   2. light   each item's polygons (a billboard over its sprite, its box's
//              faces over that) into a 400x240 light buffer, lit by the
//              fragment lighting (up to 8 lights an item, chosen on the CPU
//              each frame), kept to the item's pixels by an alpha test on its
//              frame; one draw per set of lights, the display list's order
//              kept by the depth test; the liquids' glow added (a texture)
//   3. gamma   the light buffer read as a bump map, three directional lights
//              along x, y, z, the D0 table holding the gamma: L.N is each
//              channel
//   4. lookup  the index buffer read as a bump map, N.V picks the R, G, B
//              tables' entry (the palette's colours at light 1), times the
//              gamma'd light (the pixel's 2x2 block's at 800x480)
//
// The CPU each frame: the lights of each item, its polygons and vertices,
// the draws grouped by lights, the quads, the palette tables, the commands.
// Every scene (sdmc:/3ds/gpulight/sceneN.bin, else romfs:/sceneN.bin) in
// four configurations; stats.txt, out-S-C.ppm. START quits.

#include <3ds.h>
#include <citro3d.h>
#include <sys/stat.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "light_shader_shbin.h"

namespace {

constexpr const char* kDir = "sdmc:/3ds/gpulight/";
constexpr int kFW = 800, kFH = 480;    // the view
constexpr int kIW = 1024, kIH = 512;   // the index buffer
constexpr int kLW = 512, kLH = 256;    // the light buffer (400x240 used)
constexpr int kMaxVerts = 30000;
constexpr int kMaxIndex = 120000;
constexpr float kLightZScale = 3.266f;
constexpr float kEnc = 8;  // lighting-space positions in shorts: units of 1/8

struct Vec3 {
    float x, y, z;
};
Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }

struct Vertex {
    s16 x, y, u, v;     // quarter pixels of the view; quarter texels
    s16 px, py, pz, d;  // lighting space less the origin, x kEnc; depth
    s8 q[4];            // normal quaternion x 127
};
static_assert(sizeof(Vertex) == 20);

struct Frame {
    u16 page, x, y, w, h;
};
struct Light {
    Vec3 pos, color;
    float radius;
    Vec3 dir;
    float cos_inner, cos_outer;
    bool liquid;
};
struct ItemD {
    u16 frame;
    s16 left, top;
    bool mirrored, actor, liquid;
    float box[6];  // x_left, x, y_far, y, z, z_top
    Vec3 ambient;
    std::vector<u16> pc_lights;  // chosen by the PC tool, to check the console's choice
    u16 lights[8];
    int nlights = 0;
};
struct Page {
    int w = 0, h = 0;
    C3D_Tex l8{};
};
struct Scene {
    int view_left = 0, view_top = 0;
    Vec3 origin, amb_clear, tint;
    float range = 4, scale = 2;
    u8 albedo[256][3];
    u8 zero_as = 0;
    std::vector<Page> pages;
    std::vector<Frame> frames;
    std::vector<Light> lights;
    std::vector<ItemD> items;
    C3D_Tex glow{};
    std::vector<u8> model400, model800, core_half, core_box;  // 400x240 RGB
    std::vector<u8> model_light, model_gamma;  // the light buffer and its gamma, 400x240 RGB
    std::vector<C3D_LightLut> spots;
    std::vector<int> spot_of;
};

template <class T>
T get(const std::vector<u8>& d, size_t& at) {
    T v;
    std::memcpy(&v, &d[at], sizeof v);
    at += sizeof v;
    return v;
}

double ms_since(u64 t0) { return double(svcGetSystemTick() - t0) / CPU_TICKS_PER_MSEC; }

// Texel (x, y) of a w x h texture, image row y at memory row h - 1 - y.
inline u32 tiled(u32 x, u32 y, u32 w, u32 h) {
    const u32 row = h - 1 - y;
    const u32 m = (x & 1) | ((row & 1) << 1) | ((x & 2) << 1) | ((row & 2) << 2) | ((x & 4) << 2) | ((row & 4) << 3);
    return ((row >> 3) * (w >> 3) + (x >> 3)) * 64 + m;
}

// Lookup tables' shapes.
float g_range = 4, g_scale = 2, g_cos_inner = 1, g_cos_outer = 0;
float gamma_lut(float n, float) { return std::pow(g_range * (n + 1) / 2, 1 / 2.2f) / g_scale; }
float gamma_lut_biased(float n, float) { return std::fmin(4095.0f / 4096, gamma_lut(n, 0) + 0.5f / 255); }
float dist_lut(float t, float, float) { return t >= 1 ? 0.0f : (1 - t * t) * (1 - t * t); }
float spot_lut(float c, float) {
    const float t = std::fmin(1.0f, std::fmax(0.0f, (c - g_cos_outer) / (g_cos_inner - g_cos_outer)));
    return t * t * (3 - 2 * t);
}

bool load(int n, Scene& s) {
    char name[64];
    std::snprintf(name, sizeof name, "%sscene%d.bin", kDir, n);
    FILE* in = std::fopen(name, "rb");
    if (!in) {
        std::snprintf(name, sizeof name, "romfs:/scene%d.bin", n);
        in = std::fopen(name, "rb");
    }
    if (!in) return false;
    std::vector<u8> d;
    std::fseek(in, 0, SEEK_END);
    d.resize(std::ftell(in));
    std::fseek(in, 0, SEEK_SET);
    std::fread(d.data(), 1, d.size(), in);
    std::fclose(in);
    if (d.size() < 8 || std::memcmp(d.data(), "GLT1", 4)) return false;
    size_t at = 4;
    if (get<u16>(d, at) != kFW || get<u16>(d, at) != kFH) return false;
    s.view_left = get<s32>(d, at);
    s.view_top = get<s32>(d, at);
    s.origin = get<Vec3>(d, at);
    s.amb_clear = get<Vec3>(d, at);
    s.range = get<float>(d, at);
    s.scale = get<float>(d, at);
    s.tint = get<Vec3>(d, at);
    std::memcpy(s.albedo, &d[at], 768);
    at += 768;
    s.zero_as = get<u8>(d, at);
    if (s.zero_as) std::memcpy(s.albedo[s.zero_as], s.albedo[0], 3);
    s.pages.resize(get<u32>(d, at));
    for (Page& p : s.pages) p.w = get<u16>(d, at), p.h = get<u16>(d, at);
    s.frames.resize(get<u32>(d, at));
    for (Frame& f : s.frames) f = {get<u16>(d, at), get<u16>(d, at), get<u16>(d, at), get<u16>(d, at), get<u16>(d, at)};
    s.lights.resize(get<u32>(d, at));
    for (Light& l : s.lights) {
        l.pos = get<Vec3>(d, at), l.color = get<Vec3>(d, at), l.radius = get<float>(d, at), l.dir = get<Vec3>(d, at);
        l.cos_inner = get<float>(d, at), l.cos_outer = get<float>(d, at), l.liquid = get<u8>(d, at) != 0;
    }
    s.items.resize(get<u32>(d, at));
    for (ItemD& it : s.items) {
        it.frame = get<u16>(d, at);
        it.left = get<s16>(d, at), it.top = get<s16>(d, at);
        it.mirrored = get<u8>(d, at), it.actor = get<u8>(d, at), it.liquid = get<u8>(d, at);
        for (float& v : it.box) v = get<float>(d, at);
        it.ambient = get<Vec3>(d, at);
        it.pc_lights.resize(get<u8>(d, at));
        for (u16& l : it.pc_lights) l = get<u16>(d, at);
    }
    for (Page& p : s.pages) {
        if (!C3D_TexInit(&p.l8, p.w, p.h, GPU_L8)) return false;
        C3D_TexSetFilter(&p.l8, GPU_NEAREST, GPU_NEAREST);
        u8* t = static_cast<u8*>(p.l8.data);
        for (u32 y = 0; y < u32(p.h); ++y)
            for (u32 x = 0; x < u32(p.w); ++x) t[tiled(x, y, p.w, p.h)] = d[at + y * p.w + x];
        at += size_t(p.w) * p.h;
        GSPGPU_FlushDataCache(t, p.w * p.h);
    }
    C3D_TexInit(&s.glow, kLW, kLH, GPU_L8);
    std::memset(s.glow.data, 0, s.glow.size);
    for (u32 y = 0; y < 240; ++y)
        for (u32 x = 0; x < 400; ++x) static_cast<u8*>(s.glow.data)[tiled(x, y, kLW, kLH)] = d[at + y * 400 + x];
    at += 400 * 240;
    GSPGPU_FlushDataCache(s.glow.data, s.glow.size);
    C3D_TexSetFilter(&s.glow, GPU_NEAREST, GPU_NEAREST);
    for (auto* img : {&s.model400, &s.model800, &s.core_half, &s.core_box, &s.model_light, &s.model_gamma}) {
        img->assign(&d[at], &d[at] + 400 * 240 * 3);
        at += 400 * 240 * 3;
    }
    // The spotlights' tables.
    s.spots.reserve(s.lights.size());
    s.spot_of.assign(s.lights.size(), -1);
    for (size_t l = 0; l < s.lights.size(); ++l) {
        const Light& L = s.lights[l];
        if (L.dir.x == 0 && L.dir.y == 0 && L.dir.z == 0) continue;
        g_cos_inner = L.cos_inner, g_cos_outer = L.cos_outer;
        s.spots.emplace_back();
        LightLut_FromFunc(&s.spots.back(), spot_lut, 0, true);
        s.spot_of[l] = int(s.spots.size()) - 1;
    }
    return true;
}

// ------------------------------------------------------------ CPU per frame

// The 8 lights reaching an item's box most (picalight's choice).
void choose_lights(const Scene& s, ItemD& it) {
    const Vec3 lo = Vec3{it.box[0], it.box[2], it.box[4] * kLightZScale} - s.origin;
    const Vec3 hi = Vec3{it.box[1], it.box[3], it.box[5] * kLightZScale} - s.origin;
    float w[64];
    u16 id[64];
    int n = 0;
    for (size_t l = 0; l < s.lights.size() && n < 64; ++l) {
        const Light& L = s.lights[l];
        if (it.liquid && L.liquid) continue;
        // The box's nearest point to the light; far on one axis: out of reach.
        const float r = L.radius;
        const float dx = L.pos.x < lo.x ? lo.x - L.pos.x : L.pos.x > hi.x ? L.pos.x - hi.x : 0;
        if (dx >= r) continue;
        const float dy = L.pos.y < lo.y ? lo.y - L.pos.y : L.pos.y > hi.y ? L.pos.y - hi.y : 0;
        if (dy >= r) continue;
        const float dz = L.pos.z < lo.z ? lo.z - L.pos.z : L.pos.z > hi.z ? L.pos.z - hi.z : 0;
        const float f = 1 - (dx * dx + dy * dy + dz * dz) / (r * r);
        if (f <= 0) continue;
        const float v = f * f * (L.color.x * 0.3f + L.color.y * 0.59f + L.color.z * 0.11f);
        int k = n++;
        while (k > 0 && w[k - 1] < v) w[k] = w[k - 1], id[k] = id[k - 1], --k;
        w[k] = v, id[k] = u16(l);
    }
    it.nlights = std::min(n, 8);
    std::copy(id, id + it.nlights, it.lights);
}

// a sx + b sy + c over the view's absolute pixels (full size).
struct Lin {
    float a = 0, b = 0, c = 0;
    float at(float x, float y) const { return a * x + b * y + c; }
};
Lin operator-(Lin p, Lin q) { return {p.a - q.a, p.b - q.b, p.c - q.c}; }
struct P2 {
    float x, y;
};

int clip(const P2* in, int n, Lin h, P2* out) {
    int m = 0;
    for (int i = 0; i < n; ++i) {
        const P2 p = in[i], q = in[i + 1 == n ? 0 : i + 1];
        const float fp = h.at(p.x, p.y), fq = h.at(q.x, q.y);
        if (fp >= 0) out[m++] = p;
        if ((fp >= 0) != (fq >= 0)) {
            const float t = fp / (fp - fq);
            out[m++] = {p.x + (q.x - p.x) * t, p.y + (q.y - p.y) * t};
        }
    }
    return m;
}

void quat(Vec3 n, s8* q) {
    const float x = -n.y, y = n.x, z = 0, w = 1 + n.z;
    const float l = std::sqrt(x * x + y * y + z * z + w * w);
    q[0] = s8(int(x / l * 127 + (x >= 0 ? 0.5f : -0.5f)));
    q[1] = s8(int(y / l * 127 + (y >= 0 ? 0.5f : -0.5f)));
    q[2] = 0;
    q[3] = s8(int(w / l * 127 + 0.5f));
}

inline s16 clamp16(float v) {
    const float r = v >= 0 ? v + 0.5f : v - 0.5f;
    return s16(r > 32767 ? 32767 : r < -32767 ? -32767 : int(r));
}

struct Geo {
    Vertex* verts;
    u16* index;
    int nv = 0, ni = 0, overflow = 0;
    // Draws: [first, first + count) indices, a page and a group (or -1).
    std::vector<int> first, count, page, group;
};

// The polygons of an item (picalight's item_polys): a billboard through its
// box centre over its sprite, then (not for characters) its box's top, +x
// and +y faces where the view ray meets them, within 24 of s. Each polygon's
// vertices: place, frame texel, lighting-space point, normal.
struct Groups {
    std::vector<std::vector<u16>> idx;  // per (group, page)
    std::vector<int> grp, pg;
    std::vector<int> group_of_key;
};

const Vec3 kToViewer{0.6124f, 0.6124f, 0.5f};

void set_position(Lin s_, Vec3 origin, Lin& px, Lin& py, Lin& pz) {
    px = {(s_.a + 4) / 2, s_.b / 2, s_.c / 2 - origin.x};
    py = {(s_.a - 4) / 2, s_.b / 2, s_.c / 2 - origin.y};
    pz = {s_.a / 8 * kLightZScale, (s_.b / 8 - 1) * kLightZScale, s_.c / 8 * kLightZScale - origin.z};
}

// The light pass's variants (per configuration): the billboard only where
// the faces are not (no polygon of an item over another), and the light
// buffer at 200x120 instead of 400x240.
bool g_partition = false;
// Each item's polygons built once (the first frame) and kept: per frame only
// the lights, the groups and the indices (most items never move).
bool g_cached = false;
// Half a level added to the ambient and the gamma: the console truncates
// where the emulator and the model round (gpu-lighting.md).
bool g_bias = false;

// Emits an item's polygons.
void item_polys(const Scene& s, const ItemD& it, s16 depth, Geo& g, std::vector<u16>& out) {
    const Frame& f = s.frames[it.frame];
    const float xl = it.box[0], xh = it.box[1], yl = it.box[2], yh = it.box[3], zl = it.box[4], zh = it.box[5];
    const Lin ux{-4, 0, 2 * xh}, uy{4, 0, 2 * yh}, uz{0, 8, 8 * zh};
    const Lin lx{-4, 0, 2 * xl}, ly{4, 0, 2 * yl}, lz{0, 8, 8 * zl};
    const float x0 = float(s.view_left + it.left), x1 = x0 + f.w;
    const float y0 = float(s.view_top + it.top), y1 = y0 + f.h;
    const P2 rect[4] = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}};
    auto emit = [&](const P2* v, int n, Lin s_, Vec3 nrm) {
        if (n < 3 || g.nv + n > kMaxVerts) return;
        Lin px, py, pz;
        set_position(s_, s.origin, px, py, pz);
        s8 q[4];
        quat(nrm, q);
        const u16 base = u16(g.nv);
        for (int k = 0; k < n; ++k) {
            const float x = v[k].x, y = v[k].y;
            Vertex& o = g.verts[g.nv++];
            o.x = clamp16((x - s.view_left) * 4), o.y = clamp16((y - s.view_top) * 4);
            const float fx = it.mirrored ? f.x + (x1 - x) : f.x + (x - x0);
            o.u = clamp16(fx * 4), o.v = clamp16((f.y + (y - y0)) * 4);
            const float a = px.at(x, y) * kEnc, b = py.at(x, y) * kEnc, c = pz.at(x, y) * kEnc;
            if (std::fabs(a) > 32767 || std::fabs(b) > 32767 || std::fabs(c) > 32767) ++g.overflow;
            o.px = clamp16(a), o.py = clamp16(b), o.pz = clamp16(c), o.d = depth;
            std::memcpy(o.q, q, 4);
        }
        for (int k = 1; k + 1 < n; ++k) out.push_back(base), out.push_back(u16(base + k)), out.push_back(u16(base + k + 1));
    };
    const Lin bb{0, 0, (xl + xh + yl + yh) * 0.5f};
    if (it.actor) {
        emit(rect, 4, bb, kToViewer);
        return;
    }
    P2 a[16], b[16];
    int n = 4;
    std::memcpy(a, rect, sizeof rect);
    for (const Lin& u : {ux, uy, uz})
        for (const Lin& l : {lx, ly, lz}) {
            Lin h = u - l;
            h.c += 24;
            n = clip(a, n, h, b);
            std::memcpy(a, b, sizeof(P2) * n);
            if (n < 3) break;
        }
    if (!g_partition || n < 3) {
        emit(rect, 4, bb, kToViewer);
        if (n < 3) return;
    } else {
        // The rest of the sprite: outside the box's region a, one piece per
        // edge (outside it, inside the edges before it).
        float cx = 0, cy = 0;
        for (int k = 0; k < n; ++k) cx += a[k].x, cy += a[k].y;
        cx /= n, cy /= n;
        Lin edge[16];
        for (int k = 0; k < n; ++k) {
            const P2 p = a[k], q = a[k + 1 == n ? 0 : k + 1];
            Lin h{q.y - p.y, p.x - q.x, 0};
            h.c = -(h.a * p.x + h.b * p.y);
            if (h.at(cx, cy) < 0) h = {-h.a, -h.b, -h.c};  // >= 0 inside
            edge[k] = h;
        }
        for (int k = 0; k < n; ++k) {
            P2 v[24], w[24];
            int m = clip(rect, 4, Lin{-edge[k].a, -edge[k].b, -edge[k].c}, v);
            for (int j = 0; j < k && m >= 3; ++j) {
                m = clip(v, m, edge[j], w);
                std::memcpy(v, w, sizeof(P2) * m);
            }
            emit(v, m, bb, kToViewer);
        }
    }
    const Lin faces[3] = {uz, ux, uy};
    const Vec3 normals[3] = {{0, 0, 1}, {1, 0, 0}, {0, 1, 0}};
    for (int fc = 0; fc < 3; ++fc) {
        P2 v[16], w[16];
        int m = n;
        std::memcpy(v, a, sizeof(P2) * n);
        for (int o = 0; o < 3 && m >= 3; ++o)
            if (o != fc) {
                m = clip(v, m, faces[o] - faces[fc], w);
                std::memcpy(v, w, sizeof(P2) * m);
            }
        emit(v, m, faces[fc], normals[fc]);
    }
}

// Lights, groups and the light pass's vertices: per (group, page) one draw,
// the order kept by the depth (the item's place in the list).
double g_lists_ms = 0;  // build_light_pass's draw lists and flush, last call

void build_light_pass(Scene& s, Geo& g, Groups& gr, double& choose_ms, double& polys_ms) {
    u64 t0 = svcGetSystemTick();
    // Groups: same lights (sorted), ambient and liquid flag; found by a
    // linear search (a few dozen a frame).
    struct Key {
        u16 lights[8];
        int n;
        Vec3 ambient;
        bool liquid;
    };
    static std::vector<Key> keys;
    keys.clear();
    std::vector<int> group(s.items.size());
    for (size_t i = 0; i < s.items.size(); ++i) {
        ItemD& it = s.items[i];
        choose_lights(s, it);
        Key k;
        k.n = it.nlights;
        std::copy(it.lights, it.lights + it.nlights, k.lights);
        std::sort(k.lights, k.lights + k.n);
        k.ambient = it.ambient, k.liquid = it.liquid;
        int found = -1;
        for (size_t j = 0; j < keys.size() && found < 0; ++j) {
            const Key& o = keys[j];
            if (o.n == k.n && o.liquid == k.liquid && o.ambient.x == k.ambient.x && o.ambient.y == k.ambient.y &&
                o.ambient.z == k.ambient.z && std::equal(k.lights, k.lights + k.n, o.lights))
                found = int(j);
        }
        if (found < 0) found = int(keys.size()), keys.push_back(k);
        group[i] = found;
    }
    choose_ms = ms_since(t0);
    t0 = svcGetSystemTick();
    const int ng = int(keys.size()), np = int(s.pages.size());
    gr.idx.resize(size_t(ng) * np);
    for (auto& v : gr.idx) v.clear();
    g.ni = 0;
    static const Scene* cached_scene = nullptr;
    static bool cached_partition = false;
    static std::vector<std::vector<u16>> tris;  // per item, into the kept vertices
    const bool reuse = g_cached && cached_scene == &s && cached_partition == g_partition;
    if (!reuse) {
        g.nv = g.overflow = 0;
        tris.assign(s.items.size(), {});
    }
    for (size_t i = 0; i < s.items.size(); ++i) {
        const ItemD& it = s.items[i];
        auto& out = gr.idx[size_t(group[i]) * np + s.frames[it.frame].page];
        if (reuse) {
            out.insert(out.end(), tris[i].begin(), tris[i].end());
        } else {
            item_polys(s, it, s16(i + 1), g, tris[i]);
            out.insert(out.end(), tris[i].begin(), tris[i].end());
        }
    }
    if (!reuse) GSPGPU_FlushDataCache(g.verts, g.nv * sizeof(Vertex));
    cached_scene = g_cached ? &s : nullptr;
    cached_partition = g_partition;
    polys_ms = ms_since(t0);
    t0 = svcGetSystemTick();
    g.first.clear(), g.count.clear(), g.page.clear(), g.group.clear();
    for (int k = 0; k < ng * np; ++k) {
        const auto& v = gr.idx[k];
        if (v.empty() || g.ni + int(v.size()) > kMaxIndex) continue;
        g.first.push_back(g.ni), g.count.push_back(int(v.size())), g.page.push_back(k % np), g.group.push_back(k / np);
        std::memcpy(g.index + g.ni, v.data(), v.size() * 2);
        g.ni += int(v.size());
    }
    // The group's item: its lights, ambient and liquid flag.
    gr.group_of_key.assign(ng, -1);
    for (size_t i = 0; i < s.items.size(); ++i)
        if (gr.group_of_key[group[i]] < 0) gr.group_of_key[group[i]] = int(i);
    GSPGPU_FlushDataCache(g.index, g.ni * sizeof(u16));
    g_lists_ms = ms_since(t0);
}

// The index pass's quads, in draw order, one draw per run of a page.
void build_quads(const Scene& s, Geo& g) {
    g.nv = g.ni = 0;
    g.first.clear(), g.count.clear(), g.page.clear(), g.group.clear();
    for (const ItemD& it : s.items) {
        const Frame& f = s.frames[it.frame];
        if (!f.w || !f.h || g.nv + 4 > kMaxVerts) continue;
        if (g.page.empty() || g.page.back() != f.page) {
            g.first.push_back(g.ni), g.count.push_back(0), g.page.push_back(f.page), g.group.push_back(-1);
        }
        const s16 x0 = s16(it.left * 4), y0 = s16(it.top * 4), x1 = s16((it.left + f.w) * 4), y1 = s16((it.top + f.h) * 4);
        s16 u0 = s16(f.x * 4), u1 = s16((f.x + f.w) * 4);
        if (it.mirrored) std::swap(u0, u1);
        const s16 v0 = s16(f.y * 4), v1 = s16((f.y + f.h) * 4);
        Vertex* v = g.verts + g.nv;
        v[0] = {x0, y0, u0, v0, 0, 0, 0, 0, {0, 0, 0, 127}};
        v[1] = {x1, y0, u1, v0, 0, 0, 0, 0, {0, 0, 0, 127}};
        v[2] = {x1, y1, u1, v1, 0, 0, 0, 0, {0, 0, 0, 127}};
        v[3] = {x0, y1, u0, v1, 0, 0, 0, 0, {0, 0, 0, 127}};
        u16* i = g.index + g.ni;
        const u16 b = u16(g.nv);
        i[0] = b, i[1] = u16(b + 1), i[2] = u16(b + 2), i[3] = b, i[4] = u16(b + 2), i[5] = u16(b + 3);
        g.nv += 4, g.ni += 6;
        g.count.back() += 6;
    }
    GSPGPU_FlushDataCache(g.verts, g.nv * sizeof(Vertex));
    GSPGPU_FlushDataCache(g.index, g.ni * sizeof(u16));
}

// ------------------------------------------------------------ GPU state

u32 rgba(Vec3 c, float a = 1) {
    auto b = [](float v) { return u32(std::lround(std::fmin(1.0f, std::fmax(0.0f, v)) * 255)); };
    return b(c.x) | b(c.y) << 8 | b(c.z) << 16 | b(a) << 24;
}

// The 8 light slots of the light pass (pica-lighting.md's): a scene light
// stays in its slot while the next draws use it too.
struct Slots {
    C3D_Light light[8];
    int scene[8];
    bool on[8];
    C3D_LightLutDA da;
    int updates = 0;

    void init(C3D_LightEnv* env) {
        LightLutDA_Create(&da, dist_lut, 0, 1, 0, 0);
        for (int s = 0; s < 8; ++s) {
            C3D_LightInit(&light[s], env);
            C3D_LightAmbient(&light[s], 0, 0, 0);
            C3D_LightSpecular0(&light[s], 0, 0, 0);
            C3D_LightSpecular1(&light[s], 0, 0, 0);
            C3D_LightDistAttnEnable(&light[s], true);
            C3D_LightDistAttn(&light[s], &da);
            C3D_LightEnable(&light[s], false);
        }
    }
    void reset() {
        for (int s = 0; s < 8; ++s) scene[s] = -1;
    }
    void put(int s, int l, const Scene& sc) {
        C3D_Light& c = light[s];
        if (l < 0) {
            C3D_LightDiffuse(&c, 0, 0, 0);
            C3D_LightSpotEnable(&c, false);
        } else {
            const Light& L = sc.lights[l];
            C3D_FVec pos = FVec4_New(L.pos.x, L.pos.y, L.pos.z, 1);
            C3D_LightPosition(&c, &pos);
            C3D_LightDiffuse(&c, L.color.x, L.color.y, L.color.z);
            c.conf.distAttnBias = f32tof20(0);
            c.conf.distAttnScale = f32tof20(1 / L.radius);
            c.flags |= C3DF_Light_Dirty;
            if (sc.spot_of[l] >= 0) {
                C3D_LightSpotEnable(&c, true);
                C3D_LightSpotDir(&c, L.dir.x, L.dir.y, L.dir.z);
                C3D_LightSpotLut(&c, const_cast<C3D_LightLut*>(&sc.spots[sc.spot_of[l]]));
            } else {
                C3D_LightSpotEnable(&c, false);
            }
        }
        scene[s] = l;
        ++updates;
    }
    void bind(const u16* lights, int n, const Scene& sc) {
        bool keep[8]{};
        int missing[9], n_missing = 0;
        for (int k = 0; k < n; ++k) {
            int s = 0;
            while (s < 8 && scene[s] != int(lights[k])) ++s;
            if (s < 8) keep[s] = true;
            else missing[n_missing++] = lights[k];
        }
        if (n == 0) missing[n_missing++] = -2;  // the hardware wants a light: a black one
        for (int k = 0; k < n_missing; ++k) {
            const int l = missing[k];
            int s = 0;
            while (keep[s]) ++s;
            if (l == -2) {
                if (scene[s] != -2) put(s, -1, sc), scene[s] = -2;
            } else {
                put(s, l, sc);
            }
            keep[s] = true;
        }
        bool changed = false;
        for (int s = 0; s < 8; ++s)
            if (on[s] != keep[s]) C3D_LightEnable(&light[s], keep[s]), on[s] = keep[s], changed = true;
        if (changed)
            for (int s = 0; s < 8; ++s)
                if (on[s]) {
                    light[s].flags |= C3DF_Light_Dirty | C3DF_Light_MatDirty;
                    if (scene[s] >= 0 && sc.spot_of[scene[s]] >= 0) light[s].flags |= C3DF_Light_SPDirty;
                }
    }
    void prime_begin() {
        for (int s = 0; s < 8; ++s) {
            C3D_LightEnable(&light[s], true);
            light[s].flags |= C3DF_Light_DADirty;
        }
    }
    void prime_end() {
        for (int s = 0; s < 8; ++s) {
            C3D_LightEnable(&light[s], false);
            on[s] = false, scene[s] = -1;
        }
    }
};

// An environment's registers all sent again when it is bound (they take
// turns), not its tables (each environment has its own).
void bind_env(C3D_LightEnv* env) {
    env->flags |= C3DF_LightEnv_Dirty | C3DF_LightEnv_MtlDirty | C3DF_LightEnv_LCDirty;
    for (C3D_Light* l : env->lights)
        if (l) l->flags |= C3DF_Light_Dirty | C3DF_Light_MatDirty;
    C3D_LightEnvBind(env);
}

// The vertex buffer of the next draws (each pass has its own, indices from 0).
void use_buffer(Vertex* base) {
    C3D_BufInfo* buf = C3D_GetBufInfo();
    BufInfo_Init(buf);
    BufInfo_Add(buf, base, sizeof(Vertex), 3, 0x210);
}

void reset_tev() {
    for (int s = 0; s < 6; ++s) C3D_TexEnvInit(C3D_GetTexEnv(s));
}

struct Gpu {
    shaderProgram_s program;
    int u_proj, u_xf, u_ts, u_misc, u_tc1;
    C3D_Tex idx, lightbuf, gammabuf;
    C3D_RenderTarget *idx_t, *light_t, *gamma_t, *out800, *out400;
    C3D_LightEnv item_env, gamma_env, gamma_rr_env, lookup_env;  // gamma_rr: the gamma in R, G, B (the lighting spike's tables)
    Slots slots;
    C3D_Light gl[3], gr[3], ll;
    C3D_LightLut gamma, gamma_b, lut[3];
    Vertex* quad;  // full-screen quads at 800x480 and 400x240, then their indices
    u16* quad_index;
};

void set_proj(Gpu& g, bool tilt, float w, float h, float sx, float sy, float ox, float oy) {
    C3D_Mtx m;
    if (tilt) Mtx_OrthoTilt(&m, 0, w, h, 0, 1, -1, true);
    else Mtx_Ortho(&m, 0, w, 0, h, 1, -1, true);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, g.u_proj, &m);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, g.u_xf, sx, sy, ox, oy);
}

// Table value for an output level: the console truncates (value x 255 / 4096),
// the emulator rounds; a quarter level up suits both (gpu-sprites.md).
u32 encode(int v) { return u32(std::min(4095L, std::lround((v + 0.25) * 4096.0 / 255))); }

void fill_lookup(Gpu& g, const Scene& s) {
    for (int c = 0; c < 3; ++c) {
        for (int t = 0; t < 256; ++t) g.lut[c].data[(t - 128) & 0xFF] = encode(s.albedo[t][c]);
        C3D_LightEnvLut(&g.lookup_env, c == 0 ? GPU_LUT_RR : c == 1 ? GPU_LUT_RG : GPU_LUT_RB, GPU_LUTINPUT_NV, true,
                        &g.lut[c]);
    }
}

std::vector<u8> read_rgb(C3D_RenderTarget* t, int w, int h) {
    // A render target of the top screen (h x w as stored), linear, unscaled.
    u8* lin = static_cast<u8*>(linearAlloc(w * h * 4));
    C3D_SyncDisplayTransfer(static_cast<u32*>(t->frameBuf.colorBuf), GX_BUFFER_DIM(h, w), reinterpret_cast<u32*>(lin),
                            GX_BUFFER_DIM(h, w),
                            GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
                                GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                                GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
    std::vector<u8> rgb(size_t(w) * h * 3);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const u8* v = lin + 4 * (x * h + (h - 1 - y));
            u8* o = &rgb[3 * (size_t(y) * w + x)];
            o[0] = v[3], o[1] = v[2], o[2] = v[1];
        }
    linearFree(lin);
    return rgb;
}

std::vector<u8> box_filter(const std::vector<u8>& full) {
    std::vector<u8> out(400 * 240 * 3);
    for (int y = 0; y < 240; ++y)
        for (int x = 0; x < 400; ++x)
            for (int k = 0; k < 3; ++k) {
                const int sum = full[3 * ((2 * y) * 800 + 2 * x) + k] + full[3 * ((2 * y) * 800 + 2 * x + 1) + k] +
                                full[3 * ((2 * y + 1) * 800 + 2 * x) + k] + full[3 * ((2 * y + 1) * 800 + 2 * x + 1) + k];
                out[3 * (y * 400 + x) + k] = u8((sum + 2) / 4);
            }
    return out;
}

struct Score {
    double mean = 0;
    int p95 = 0, most = 0;
};
Score score(const std::vector<u8>& a, const std::vector<u8>& ref) {
    Score r;
    if (a.size() != ref.size()) return r;
    long sum = 0;
    int hist[256]{};
    for (size_t i = 0; i < a.size(); i += 3) {
        int m = 0;
        for (int k = 0; k < 3; ++k) {
            const int e = std::abs(int(a[i + k]) - int(ref[i + k]));
            sum += e, m = std::max(m, e);
        }
        ++hist[m];
        r.most = std::max(r.most, m);
    }
    r.mean = double(sum) / a.size();
    long acc = 0;
    const long n = long(a.size() / 3);
    for (int e = 0; e < 256; ++e)
        if ((acc += hist[e]) >= n * 95 / 100) {
            r.p95 = e;
            break;
        }
    return r;
}

void write_ppm(const char* name, const std::vector<u8>& rgb, int w, int h) {
    if (FILE* o = std::fopen(name, "wb")) {
        std::fprintf(o, "P6\n%d %d\n255\n", w, h);
        std::fwrite(rgb.data(), 1, rgb.size(), o);
        std::fclose(o);
    }
}

// All lit ones: polygons kept, not over each other (partition); bias but "nb".
enum Config { kLit800, kLit400, kLit400NoBias, kLit400Low, kNoLight400, kConfigs };
const char* kNames[kConfigs] = {"lit800", "lit400", "lit400nb", "lit400lo", "unlit400"};
constexpr int kLit800Low = -1, kLit400Rr = -2, kNoLight800 = -3;

// A 512x256 texture's 400x240 corner as RGB (image rows from the bottom).
std::vector<u8> read_tex(C3D_Tex& t) {
    u8* lin = static_cast<u8*>(linearAlloc(kLW * kLH * 4));
    C3D_SyncDisplayTransfer(static_cast<u32*>(t.data), GX_BUFFER_DIM(kLW, kLH), reinterpret_cast<u32*>(lin),
                            GX_BUFFER_DIM(kLW, kLH),
                            GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
                                GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                                GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
    std::vector<u8> rgb(400 * 240 * 3);
    for (int y = 0; y < 240; ++y)
        for (int x = 0; x < 400; ++x) {
            const u8* v = lin + 4 * ((kLH - 1 - y) * kLW + x);
            u8* o = &rgb[3 * (y * 400 + x)];
            o[0] = v[3], o[1] = v[2], o[2] = v[1];
        }
    linearFree(lin);
    return rgb;
}

}  // namespace

int main() {
    gfxInitDefault();
    consoleInit(GFX_BOTTOM, nullptr);
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE * 16);
    romfsInit();
    mkdir("sdmc:/3ds", 0777);
    mkdir("sdmc:/3ds/gpulight", 0777);

    std::vector<Scene> scenes;
    for (int n = 0; n < 8; ++n) {
        Scene s;
        if (!load(n, s)) break;
        scenes.push_back(std::move(s));
    }
    std::printf("gpulight: %zu scenes\n", scenes.size());

    Gpu g;
    DVLB_s* dvlb = DVLB_ParseFile((u32*)light_shader_shbin, light_shader_shbin_size);
    shaderProgramInit(&g.program);
    shaderProgramSetVsh(&g.program, &dvlb->DVLE[0]);
    C3D_BindProgram(&g.program);
    g.u_proj = shaderInstanceGetUniformLocation(g.program.vertexShader, "proj");
    g.u_xf = shaderInstanceGetUniformLocation(g.program.vertexShader, "xf");
    g.u_ts = shaderInstanceGetUniformLocation(g.program.vertexShader, "tscale");
    g.u_misc = shaderInstanceGetUniformLocation(g.program.vertexShader, "misc");
    g.u_tc1 = shaderInstanceGetUniformLocation(g.program.vertexShader, "tc1");
    C3D_AttrInfo* attr = C3D_GetAttrInfo();
    AttrInfo_Init(attr);
    AttrInfo_AddLoader(attr, 0, GPU_SHORT, 4);
    AttrInfo_AddLoader(attr, 1, GPU_SHORT, 4);
    AttrInfo_AddLoader(attr, 2, GPU_BYTE, 4);

    // Vertex buffers: the index quads, the light polygons, the full-screen quads.
    Geo quads, polys;
    Vertex* verts = static_cast<Vertex*>(linearAlloc((2 * kMaxVerts + 12) * sizeof(Vertex)));
    quads.verts = verts;
    polys.verts = verts + kMaxVerts;
    quads.index = static_cast<u16*>(linearAlloc(kMaxIndex * sizeof(u16)));
    polys.index = static_cast<u16*>(linearAlloc(kMaxIndex * sizeof(u16)));
    g.quad = verts + 2 * kMaxVerts;
    const s16 W = kFW * 4, H = kFH * 4;
    // The full-screen quads: place = texel (index or light buffer), the view
    // along x (for the lookup: N.V = n.x), normal unturned.
    const s16 vx = -1000;
    g.quad[0] = {0, 0, 0, 0, vx, 0, 0, 0, {0, 0, 0, 127}};
    g.quad[1] = {W, 0, W, 0, vx, 0, 0, 0, {0, 0, 0, 127}};
    g.quad[2] = {W, H, W, H, vx, 0, 0, 0, {0, 0, 0, 127}};
    g.quad[3] = {0, H, 0, H, vx, 0, 0, 0, {0, 0, 0, 127}};
    for (int c = 0; c < 4; ++c) {
        g.quad[4 + c] = g.quad[c];
        g.quad[4 + c].x /= 2, g.quad[4 + c].y /= 2, g.quad[4 + c].u /= 2, g.quad[4 + c].v /= 2;
    }
    for (int c = 0; c < 4; ++c) {
        g.quad[8 + c] = g.quad[c];
        g.quad[8 + c].x /= 4, g.quad[8 + c].y /= 4, g.quad[8 + c].u /= 4, g.quad[8 + c].v /= 4;
    }
    GSPGPU_FlushDataCache(g.quad, 12 * sizeof(Vertex));
    g.quad_index = static_cast<u16*>(linearAlloc(18 * sizeof(u16)));
    for (int q = 0; q < 3; ++q) {
        const u16 b = u16(4 * q);
        const u16 i[6] = {b, u16(b + 1), u16(b + 2), b, u16(b + 2), u16(b + 3)};
        std::memcpy(g.quad_index + 6 * q, i, sizeof i);
    }
    GSPGPU_FlushDataCache(g.quad_index, 18 * sizeof(u16));

    // Render targets.
    C3D_TexInitVRAM(&g.idx, kIW, kIH, GPU_RGBA8);
    C3D_TexSetFilter(&g.idx, GPU_NEAREST, GPU_NEAREST);
    g.idx_t = C3D_RenderTargetCreateFromTex(&g.idx, GPU_TEXFACE_2D, 0, -1);
    C3D_TexInitVRAM(&g.lightbuf, kLW, kLH, GPU_RGBA8);
    C3D_TexSetFilter(&g.lightbuf, GPU_NEAREST, GPU_NEAREST);
    g.light_t = C3D_RenderTargetCreateFromTex(&g.lightbuf, GPU_TEXFACE_2D, 0, GPU_RB_DEPTH16);
    C3D_TexInitVRAM(&g.gammabuf, kLW, kLH, GPU_RGBA8);
    C3D_TexSetFilter(&g.gammabuf, GPU_NEAREST, GPU_NEAREST);
    g.gamma_t = C3D_RenderTargetCreateFromTex(&g.gammabuf, GPU_TEXFACE_2D, 0, -1);
    g.out800 = C3D_RenderTargetCreate(480, 800, GPU_RB_RGBA8, -1);
    g.out400 = C3D_RenderTargetCreate(240, 400, GPU_RB_RGBA8, -1);
    std::printf("targets %d %d %d %d %d\n", g.idx_t != nullptr, g.light_t != nullptr, g.gamma_t != nullptr,
                g.out800 != nullptr, g.out400 != nullptr);

    // Light pass: the items' lights (diffuse), the ambient per draw.
    static const C3D_Material item_mtl = {{1, 1, 1}, {1, 1, 1}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}};
    C3D_LightEnvInit(&g.item_env);
    C3D_LightEnvMaterial(&g.item_env, &item_mtl);
    g.slots.init(&g.item_env);

    // Gamma: three directional lights along x, y, z, each its channel's
    // first specular colour; D0 on L.N holds the gamma.
    static const C3D_Material gamma_mtl = {{0, 0, 0}, {0, 0, 0}, {1, 1, 1}, {0, 0, 0}, {0, 0, 0}};
    C3D_LightEnvInit(&g.gamma_env);
    C3D_LightEnvMaterial(&g.gamma_env, &gamma_mtl);
    C3D_LightEnvBumpMode(&g.gamma_env, GPU_BUMP_AS_BUMP);
    C3D_LightEnvBumpSel(&g.gamma_env, 0);
    C3D_LightEnvBumpNormalZ(&g.gamma_env, true);
    C3D_LightEnvClampHighlights(&g.gamma_env, false);
    g_range = scenes.empty() ? 4 : scenes[0].range, g_scale = scenes.empty() ? 2 : scenes[0].scale;
    LightLut_FromFunc(&g.gamma, gamma_lut, 0, true);
    LightLut_FromFunc(&g.gamma_b, gamma_lut_biased, 0, true);
    C3D_LightEnvLut(&g.gamma_env, GPU_LUT_D0, GPU_LUTINPUT_LN, true, &g.gamma);
    for (int k = 0; k < 3; ++k) {
        C3D_LightInit(&g.gl[k], &g.gamma_env);
        C3D_LightAmbient(&g.gl[k], 0, 0, 0);
        C3D_LightDiffuse(&g.gl[k], 0, 0, 0);
        C3D_LightSpecular0(&g.gl[k], k == 0, k == 1, k == 2);
        C3D_LightSpecular1(&g.gl[k], 0, 0, 0);
        C3D_FVec dir = FVec4_New(k == 0, k == 1, k == 2, 0);
        C3D_LightPosition(&g.gl[k], &dir);
    }

    // The same in the R, G, B tables (second specular colours), as the
    // lighting spike's gamma: they are the lookup's too, so both are sent
    // again every frame.
    static const C3D_Material gamma_rr_mtl = {{0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {1, 1, 1}, {0, 0, 0}};
    C3D_LightEnvInit(&g.gamma_rr_env);
    C3D_LightEnvMaterial(&g.gamma_rr_env, &gamma_rr_mtl);
    C3D_LightEnvBumpMode(&g.gamma_rr_env, GPU_BUMP_AS_BUMP);
    C3D_LightEnvBumpSel(&g.gamma_rr_env, 0);
    C3D_LightEnvBumpNormalZ(&g.gamma_rr_env, true);
    C3D_LightEnvClampHighlights(&g.gamma_rr_env, false);
    for (int k = 0; k < 3; ++k) {
        C3D_LightInit(&g.gr[k], &g.gamma_rr_env);
        C3D_LightAmbient(&g.gr[k], 0, 0, 0);
        C3D_LightDiffuse(&g.gr[k], 0, 0, 0);
        C3D_LightSpecular0(&g.gr[k], 0, 0, 0);
        C3D_LightSpecular1(&g.gr[k], k == 0, k == 1, k == 2);
        C3D_FVec dir = FVec4_New(k == 0, k == 1, k == 2, 0);
        C3D_LightPosition(&g.gr[k], &dir);
    }

    // Lookup: one light, the second specular colour white; R, G, B on N.V.
    static const C3D_Material lookup_mtl = {{0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {1, 1, 1}, {0, 0, 0}};
    C3D_LightEnvInit(&g.lookup_env);
    C3D_LightEnvMaterial(&g.lookup_env, &lookup_mtl);
    C3D_LightEnvBumpMode(&g.lookup_env, GPU_BUMP_AS_BUMP);
    C3D_LightEnvBumpSel(&g.lookup_env, 0);
    C3D_LightEnvBumpNormalZ(&g.lookup_env, true);
    C3D_LightEnvClampHighlights(&g.lookup_env, false);
    C3D_LightInit(&g.ll, &g.lookup_env);
    C3D_LightAmbient(&g.ll, 0, 0, 0);
    C3D_LightDiffuse(&g.ll, 0, 0, 0);
    C3D_LightSpecular0(&g.ll, 0, 0, 0);
    C3D_LightSpecular1(&g.ll, 1, 1, 1);
    C3D_FVec ldir = FVec4_New(0, 0, 1, 0);
    C3D_LightPosition(&g.ll, &ldir);
    if (!scenes.empty()) fill_lookup(g, scenes[0]);

    C3D_CullFace(GPU_CULL_NONE);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_ALL);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);

    std::string report;
    char line[256];
    constexpr int kWarm = 20, kTimed = 60;
    struct Sum {
        double gpu = 0, cmd = 0, choose = 0, polys = 0, lists = 0, quads = 0, pal = 0;
        long draws = 0, nv = 0, tris = 0, updates = 0;
    };
    bool primed = false;
    for (size_t sn = 0; sn < scenes.size(); ++sn) {
        Scene& s = scenes[sn];
        g_range = s.range, g_scale = s.scale;
        // The console's choice of lights against the PC's.
        int differ = 0;
        for (ItemD& it : s.items) {
            choose_lights(s, it);
            std::vector<u16> a(it.lights, it.lights + it.nlights), b = it.pc_lights;
            std::sort(a.begin(), a.end()), std::sort(b.begin(), b.end());
            differ += a != b;
        }
        std::snprintf(line, sizeof line, "s%zu: %zu items, %zu lights, %zu pages; lights differ from the PC's for %d items\n",
                      sn, s.items.size(), s.lights.size(), s.pages.size(), differ);
        report += line;
        std::printf("s%zu: %zu items, %zu lights, differ %d\n", sn, s.items.size(), s.lights.size(), differ);
        Groups gr;

        for (int cfg = 0; cfg < kConfigs; ++cfg) {
            const bool big = cfg == kLit800 || cfg == kLit800Low || cfg == kNoLight800;
            const bool lit = cfg != kNoLight800 && cfg != kNoLight400, low = cfg == kLit400Low || cfg == kLit800Low;
            g_partition = lit, g_cached = lit, g_bias = lit && cfg != kLit400NoBias;
            C3D_RenderTarget* out = big ? g.out800 : g.out400;
            C3D_RenderTargetSetOutput(out, GFX_TOP, GFX_LEFT,
                                      GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
                                          GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                                          GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) |
                                          GX_TRANSFER_SCALING(big ? GX_TRANSFER_SCALE_XY : GX_TRANSFER_SCALE_NO));
            Sum m;
            std::vector<double> gpu_reads;
            for (int fr = 0; fr < kWarm + kTimed; ++fr) {
                if (!aptMainLoop()) goto quit;
                hidScanInput();
                if (hidKeysDown() & KEY_START) goto quit;
                // CPU: the palette tables, the light pass's draws, the quads.
                u64 t0 = svcGetSystemTick();
                fill_lookup(g, s);
                const double pal_ms = ms_since(t0);
                double choose_ms = 0, polys_ms = 0;
                if (lit) build_light_pass(s, polys, gr, choose_ms, polys_ms);
                t0 = svcGetSystemTick();
                build_quads(s, quads);
                const double quads_ms = ms_since(t0);

                C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
                gpu_reads.push_back(C3D_GetDrawingTime());
                t0 = svcGetSystemTick();
                int draws = 0;
                const float sc = big ? 0.25f : 0.125f, of = big ? 0 : 0.25f;

                // 1. Indices.
                C3D_RenderTargetClear(g.idx_t, C3D_CLEAR_COLOR, 0, 0);
                C3D_FrameDrawOn(g.idx_t);
                C3D_LightEnvBind(nullptr);
                reset_tev();
                {
                    C3D_TexEnv* e = C3D_GetTexEnv(0);
                    C3D_TexEnvSrc(e, C3D_Both, GPU_TEXTURE0);
                    C3D_TexEnvFunc(e, C3D_Both, GPU_REPLACE);
                    C3D_TexEnvOpAlpha(e, GPU_TEVOP_A_SRC_R);
                }
                C3D_AlphaTest(true, GPU_GREATER, 0);
                use_buffer(quads.verts);
                set_proj(g, false, kIW, kIH, sc, sc, of, of);
                C3D_FVUnifSet(GPU_VERTEX_SHADER, g.u_misc, 0, 1 / kEnc, 0, 0);
                for (size_t r = 0; r < quads.first.size(); ++r) {
                    const Page& p = s.pages[quads.page[r]];
                    C3D_TexBind(0, const_cast<C3D_Tex*>(&p.l8));
                    C3D_FVUnifSet(GPU_VERTEX_SHADER, g.u_ts, 0.25f / p.w, 0.25f / p.h, 0, 0);
                    C3D_DrawElements(GPU_TRIANGLES, quads.count[r], C3D_UNSIGNED_SHORT, quads.index + quads.first[r]);
                    ++draws;
                }

                // 2. Light, at 400x240: cleared to the ambient.
                C3D_RenderTargetClear(g.light_t, C3D_CLEAR_ALL,
                                      u32(std::lround(s.amb_clear.x * 255)) << 24 | u32(std::lround(s.amb_clear.y * 255)) << 16 |
                                          u32(std::lround(s.amb_clear.z * 255)) << 8 | 0xFF,
                                      0);
                C3D_FrameDrawOn(g.light_t);
                if (lit) {
                    // 400x240: pixel x samples the view's 2x + 0.5; 200x120: 4x + 0.5.
                    if (low) set_proj(g, false, kLW, kLH, 0.0625f, 0.0625f, 0.375f, 0.375f);
                    else set_proj(g, false, kLW, kLH, 0.125f, 0.125f, 0.25f, 0.25f);
                    C3D_FVUnifSet(GPU_VERTEX_SHADER, g.u_misc, 1.0f / 1024, 1 / kEnc, 0, 0);
                    // The glow (a 400x240 texture) at the place's.
                    C3D_FVUnifSet(GPU_VERTEX_SHADER, g.u_tc1, (low ? 2.0f : 1.0f) / kLW, (low ? 2.0f : 1.0f) / kLH, 0, 0);
                    bind_env(&g.item_env);
                    if (!primed) {
                        // The distance table into every slot: one draw of nothing.
                        primed = true;
                        use_buffer(g.quad);
                        static u16* nothing = [] {
                            u16* p = static_cast<u16*>(linearAlloc(3 * sizeof(u16)));
                            p[0] = p[1] = p[2] = 0;
                            GSPGPU_FlushDataCache(p, 6);
                            return p;
                        }();
                        g.slots.prime_begin();
                        C3D_DrawElements(GPU_TRIANGLES, 3, C3D_UNSIGNED_SHORT, nothing);
                        g.slots.prime_end();
                    }
                    use_buffer(polys.verts);
                    g.slots.reset();
                    g.slots.updates = 0;
                    C3D_TexBind(1, &s.glow);
                    C3D_DepthTest(true, GPU_GEQUAL, GPU_WRITE_ALL);
                    reset_tev();
                    int liquid_tev = -1, page = -1;
                    for (size_t r = 0; r < polys.first.size(); ++r) {
                        const ItemD& it = s.items[gr.group_of_key[polys.group[r]]];
                        if (int(it.liquid) != liquid_tev) {
                            liquid_tev = it.liquid;
                            C3D_TexEnv* e = C3D_GetTexEnv(0);
                            if (it.liquid) {
                                C3D_TexEnvSrc(e, C3D_RGB, GPU_TEXTURE1, GPU_CONSTANT, GPU_FRAGMENT_PRIMARY_COLOR);
                                C3D_TexEnvFunc(e, C3D_RGB, GPU_MULTIPLY_ADD);
                            } else {
                                C3D_TexEnvSrc(e, C3D_RGB, GPU_FRAGMENT_PRIMARY_COLOR);
                                C3D_TexEnvFunc(e, C3D_RGB, GPU_REPLACE);
                            }
                            C3D_TexEnvSrc(e, C3D_Alpha, GPU_TEXTURE0);
                            C3D_TexEnvOpAlpha(e, GPU_TEVOP_A_SRC_R);
                            C3D_TexEnvFunc(e, C3D_Alpha, GPU_REPLACE);
                            C3D_TexEnvColor(e, rgba(s.tint));
                        }
                        if (polys.page[r] != page) {
                            page = polys.page[r];
                            const Page& p = s.pages[page];
                            C3D_TexBind(0, const_cast<C3D_Tex*>(&p.l8));
                            C3D_FVUnifSet(GPU_VERTEX_SHADER, g.u_ts, 0.25f / p.w, 0.25f / p.h, 0, 0);
                        }
                        const float b = g_bias ? 0.5f / 255 : 0;
                        C3D_LightEnvAmbient(&g.item_env, it.ambient.x + b, it.ambient.y + b, it.ambient.z + b);
                        g.slots.bind(it.lights, it.nlights, s);
                        C3D_DrawElements(GPU_TRIANGLES, polys.count[r], C3D_UNSIGNED_SHORT, polys.index + polys.first[r]);
                        ++draws;
                    }
                    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_ALL);
                }

                // 3. Gamma, at 400x240.
                C3D_AlphaTest(false, GPU_ALWAYS, 0);
                C3D_FrameDrawOn(g.gamma_t);
                use_buffer(g.quad);
                set_proj(g, false, kLW, kLH, 0.25f, 0.25f, 0, 0);
                C3D_FVUnifSet(GPU_VERTEX_SHADER, g.u_misc, 0, 1 / kEnc, 0, 0);
                C3D_FVUnifSet(GPU_VERTEX_SHADER, g.u_ts, 0.25f / kLW, 0.25f / kLH, 0, 0);
                if (cfg == kLit400Rr) {
                    for (GPU_LIGHTLUTID id : {GPU_LUT_RR, GPU_LUT_RG, GPU_LUT_RB})
                        C3D_LightEnvLut(&g.gamma_rr_env, id, GPU_LUTINPUT_LN, true, &g.gamma);
                    bind_env(&g.gamma_rr_env);
                } else {
                    C3D_LightEnvLut(&g.gamma_env, GPU_LUT_D0, GPU_LUTINPUT_LN, true, g_bias ? &g.gamma_b : &g.gamma);
                    bind_env(&g.gamma_env);
                }
                C3D_TexBind(0, &g.lightbuf);
                reset_tev();
                {
                    C3D_TexEnv* e = C3D_GetTexEnv(0);
                    C3D_TexEnvSrc(e, C3D_RGB, GPU_FRAGMENT_SECONDARY_COLOR);
                    C3D_TexEnvFunc(e, C3D_RGB, GPU_REPLACE);
                    C3D_TexEnvSrc(e, C3D_Alpha, GPU_CONSTANT);
                    C3D_TexEnvFunc(e, C3D_Alpha, GPU_REPLACE);
                    C3D_TexEnvColor(e, 0xFFFFFFFF);
                }
                C3D_DrawElements(GPU_TRIANGLES, 6, C3D_UNSIGNED_SHORT, g.quad_index + (low ? 12 : 6));

                // 4. Lookup times the light, onto the screen's target.
                C3D_FrameDrawOn(out);
                set_proj(g, true, big ? kFW : kFW / 2, big ? kFH : kFH / 2, 0.25f, 0.25f, 0, 0);
                C3D_FVUnifSet(GPU_VERTEX_SHADER, g.u_ts, 0.25f / kIW, 0.25f / kIH, 0, 0);
                // The light of pixel (x / 2, y / 2) at 800x480, (x, y) at 400x240.
                {
                    const float k = (big ? 0.5f : 1.0f) * (low ? 0.5f : 1.0f);
                    C3D_FVUnifSet(GPU_VERTEX_SHADER, g.u_tc1, k / kLW, k / kLH, 0, 0);
                }
                bind_env(&g.lookup_env);
                C3D_TexBind(0, &g.idx);
                C3D_TexBind(1, &g.gammabuf);
                reset_tev();
                {
                    C3D_TexEnv* e = C3D_GetTexEnv(0);
                    C3D_TexEnvSrc(e, C3D_RGB, GPU_FRAGMENT_SECONDARY_COLOR, GPU_TEXTURE1);
                    C3D_TexEnvFunc(e, C3D_RGB, GPU_MODULATE);
                    C3D_TexEnvScale(e, C3D_RGB, s.scale > 3 ? GPU_TEVSCALE_4 : s.scale > 1.5f ? GPU_TEVSCALE_2 : GPU_TEVSCALE_1);
                    C3D_TexEnvSrc(e, C3D_Alpha, GPU_CONSTANT);
                    C3D_TexEnvFunc(e, C3D_Alpha, GPU_REPLACE);
                    C3D_TexEnvColor(e, 0xFFFFFFFF);
                }
                C3D_DrawElements(GPU_TRIANGLES, 6, C3D_UNSIGNED_SHORT, g.quad_index + (big ? 0 : 6));
                const double cmd_ms = ms_since(t0);
                C3D_FrameEnd(0);
                if (fr >= kWarm) {
                    m.cmd += cmd_ms, m.choose += choose_ms, m.polys += polys_ms, m.lists += lit ? g_lists_ms : 0, m.quads += quads_ms, m.pal += pal_ms;
                    m.draws += draws, m.nv += lit ? polys.nv : 0, m.tris += lit ? polys.ni / 3 : 0;
                    m.updates += g.slots.updates;
                }
            }
            C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
            gpu_reads.push_back(C3D_GetDrawingTime());
            C3D_FrameEnd(0);
            for (size_t k = gpu_reads.size() - kTimed; k < gpu_reads.size(); ++k) m.gpu += gpu_reads[k];
            std::snprintf(line, sizeof line,
                          "s%zu %-9s gpu %5.2f cmd %5.2f lights %5.2f polys %5.2f lists %4.2f quads %4.2f pal %4.2f draws %3ld "
                          "verts %5ld tris %5ld updates %3ld overflow %d\n",
                          sn, kNames[cfg], m.gpu / kTimed, m.cmd / kTimed, m.choose / kTimed, m.polys / kTimed,
                          m.lists / kTimed, m.quads / kTimed, m.pal / kTimed, m.draws / kTimed, m.nv / kTimed, m.tris / kTimed,
                          m.updates / kTimed, polys.overflow);
            report += line;
            std::printf("%zu %-8s g%5.2f c%4.2f l%4.2f p%4.2f s%4.2f q%4.2f\n", sn, kNames[cfg], m.gpu / kTimed,
                        m.cmd / kTimed, m.choose / kTimed, m.polys / kTimed, m.lists / kTimed, m.quads / kTimed);
            if (lit) {
                char name[64];
                std::snprintf(name, sizeof name, "%sout-%zu-%d.ppm", kDir, sn, cfg);
                std::vector<u8> pic = big ? box_filter(read_rgb(out, 800, 480)) : read_rgb(out, 400, 240);
                write_ppm(name, pic, 400, 240);
                const Score a = score(pic, big ? s.model800 : s.model400), b = score(pic, big ? s.core_box : s.core_half);
                std::snprintf(line, sizeof line, "   vs model %.2f p95 %d max %d; vs upstream %.2f p95 %d\n", a.mean, a.p95,
                              a.most, b.mean, b.p95);
                report += line;
                const Score l0 = low ? Score{} : score(read_tex(g.lightbuf), s.model_light);
                const Score g0 = low ? Score{} : score(read_tex(g.gammabuf), s.model_gamma);
                std::printf("  m%.2f/%d u%.2f/%d L%.2f/%d G%.2f/%d\n", a.mean, a.p95, b.mean, b.p95, l0.mean, l0.p95,
                            g0.mean, g0.p95);
                if (!low) {
                    // Which pass: the light buffer and its gamma against the model's.
                    const std::vector<u8> lb = read_tex(g.lightbuf), gb = read_tex(g.gammabuf);
                    const Score l = score(lb, s.model_light), gm = score(gb, s.model_gamma);
                    std::snprintf(name, sizeof name, "%slight-%zu-%d.ppm", kDir, sn, cfg);
                    write_ppm(name, lb, 400, 240);
                    std::snprintf(name, sizeof name, "%sgamma-%zu-%d.ppm", kDir, sn, cfg);
                    write_ppm(name, gb, 400, 240);
                    std::snprintf(line, sizeof line, "   light %.2f p95 %d max %d; gamma %.2f p95 %d max %d\n", l.mean, l.p95,
                                  l.most, gm.mean, gm.p95, gm.most);
                    report += line;
                }
            }
            if (FILE* o = std::fopen((std::string(kDir) + "stats.txt").c_str(), "w")) {
                std::fputs(report.c_str(), o);
                std::fclose(o);
            }
        }
    }
    report += "done\n";
    if (FILE* o = std::fopen((std::string(kDir) + "stats.txt").c_str(), "w")) {
        std::fputs(report.c_str(), o);
        std::fclose(o);
    }
    std::printf("saved stats.txt, out-S-C.ppm\nSTART quits\n");
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) break;
        gspWaitForVBlank();
    }
quit:
    for (Scene& s : scenes) {
        for (Page& p : s.pages) C3D_TexDelete(&p.l8);
        C3D_TexDelete(&s.glow);
    }
    linearFree(verts);
    linearFree(quads.index);
    linearFree(polys.index);
    linearFree(g.quad_index);
    shaderProgramFree(&g.program);
    DVLB_Free(dvlb);
    romfsExit();
    C3D_Fini();
    gfxExit();
    return 0;
}
