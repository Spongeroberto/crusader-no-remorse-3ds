// Spike: the world drawn by the PICA200 itself (docs/3ds/gpu-sprites.md).
//
// Draws frames written by the PC tool `gpusprites --dump`: each item of the
// display list is its sprite frame as a textured quad, in draw order, alpha
// tested, the frames packed into atlases. The PICA has no paletted textures,
// so two ways are measured:
//
//   LUT  the atlases hold palette indices (L8, 0 = transparent). The quads
//        write the index into a 1024x512 RGBA8 index buffer (VRAM). A
//        full-screen pass then reads that buffer as the fragment lighting's
//        bump map: n = 2 rgb - 1, the view's direction makes the reflection
//        tables' input N.V a function of the index alone, and the R, G, B
//        tables hold the palette's red, green and blue. Palette changes are
//        table updates (3 x 256 words).
//   RGB  the atlases hold the colours (RGBA5551), drawn straight; the
//        colour-cycled texels (indices 1..14) are rewritten when the palette
//        cycles.
//
// Each at 800x480 (scaled down 2x2 by the transfer engine: a filtered
// picture) or straight at 400x240 (every other pixel, as Surface8::half),
// and in stereo: both eyes, each item cut into its box's faces with a
// stereo shift per vertex (Surface8::set_depth's heights).
//
// First the palette lookup is calibrated and tested: the table value giving
// each output level (16 frames showing every value), the entry each index
// lands on, then indices 0..255 through the tables with each candidate
// (one light or two; entries from the model or the probe; values straight or
// calibrated) compared with the palette (lut.txt); the best is used. On a
// classic 3DS: one light, calibrated values, 218 of 256 exact, the other 38
// (those with a component of 255) at 254: no table value reaches 255.
// Then every scene (sdmc:/3ds/gpusprites/sceneN.bin, else romfs:/sceneN.bin)
// in every configuration: stats.txt, out-S-C.ppm (the left eye, 400x240).
// START quits.

#include <3ds.h>
#include <citro3d.h>
#include <sys/stat.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "sprite_shader_shbin.h"

namespace {

constexpr const char* kDir = "sdmc:/3ds/gpusprites/";
constexpr int kFW = 800, kFH = 480;   // the view
constexpr int kIW = 1024, kIH = 512;  // the index buffer
constexpr int kMaxVerts = 60000;
constexpr int kMaxIndex = 120000;
bool g_debug_test = true;
// mode.txt: variants of the lookup (bits): 1 input L.N (the light along the
// view's direction) instead of N.V, 2 the index buffer on texture unit 2, 4 the view x100.
int g_variant = 0;
// The grouped draws' depth (mode.txt's second and third numbers).
float g_depth_sign = 1;
GPU_TESTFUNC g_depth_func = GPU_GREATER;  // the first LUT test's pictures saved

struct Vertex {
    s16 x, y, shift, pad;  // quarter pixels of the view
    s16 u, v;              // quarter texels
};
static_assert(sizeof(Vertex) == 12);

struct Frame {
    u16 page, x, y, w, h;
};
struct ItemD {
    u16 frame;
    s16 left, top, sx, sy, z, height;
    u8 mirrored, translucent;
};
struct Page {
    int w = 0, h = 0;
    std::vector<u8> idx;  // row-major, top row first
    C3D_Tex l8{}, rgb{};
    std::vector<u32> cycled;  // texel (tiled order) << 8 | index, for indices 1..14
};
struct Scene {
    u8 pal[256][3];
    u8 lut_pal[256][3];  // the tables': colour 0's texels hold zero_as (0 is transparent)
    u8 zero_as = 0;
    std::vector<Page> pages;
    std::vector<Frame> frames;
    std::vector<ItemD> items;
    std::vector<u8> ref_half, ref_box;  // 400x240 RGB: Surface8::half, the full picture filtered 2x2
    double swizzle_l8_ms = 0, build_rgb_ms = 0;
    size_t texels = 0;
};

template <class T>
T get(const std::vector<u8>& d, size_t& at) {
    T v;
    std::memcpy(&v, &d[at], sizeof v);
    at += sizeof v;
    return v;
}

double ms_since(u64 t0) { return double(svcGetSystemTick() - t0) / CPU_TICKS_PER_MSEC; }

// A texture texel's place in memory: 8x8 tiles in Morton order, image row y
// at memory row h - 1 - y (texture coordinate t = y / h fetches it, as the
// render targets drawn with Mtx_Ortho(0, w, 0, h) are read).
inline u32 tiled(u32 x, u32 y, u32 w, u32 h) {
    const u32 row = h - 1 - y;
    const u32 m = (x & 1) | ((row & 1) << 1) | ((x & 2) << 1) | ((row & 2) << 2) | ((x & 4) << 2) | ((row & 4) << 3);
    return ((row >> 3) * (w >> 3) + (x >> 3)) * 64 + m;
}

u16 rgba5551(const u8* c) { return u16((c[0] >> 3) << 11 | (c[1] >> 3) << 6 | (c[2] >> 3) << 1 | 1); }

void build_rgb(Scene& s, Page& p) {
    u16* t = static_cast<u16*>(p.rgb.data);
    for (u32 y = 0; y < u32(p.h); ++y)
        for (u32 x = 0; x < u32(p.w); ++x) {
            const u8 c = p.idx[y * p.w + x];
            t[tiled(x, y, p.w, p.h)] = c ? rgba5551(s.pal[c == s.zero_as ? 0 : c]) : 0;
        }
    GSPGPU_FlushDataCache(t, p.w * p.h * 2);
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
    if (d.size() < 8 || std::memcmp(d.data(), "GSP1", 4)) return false;
    size_t at = 4;
    if (get<u16>(d, at) != kFW || get<u16>(d, at) != kFH) return false;
    std::memcpy(s.pal, &d[at], 768);
    at += 768;
    s.zero_as = get<u8>(d, at);
    std::memcpy(s.lut_pal, s.pal, 768);
    if (s.zero_as) std::memcpy(s.lut_pal[s.zero_as], s.pal[0], 3);
    at += 256 * 4;  // the translucency fit (no translucent item in these scenes)
    s.pages.resize(get<u32>(d, at));
    for (Page& p : s.pages) {
        p.w = get<u16>(d, at);
        p.h = get<u16>(d, at);
    }
    s.frames.resize(get<u32>(d, at));
    for (Frame& f : s.frames) {
        f.page = get<u16>(d, at);
        f.x = get<u16>(d, at);
        f.y = get<u16>(d, at);
        f.w = get<u16>(d, at);
        f.h = get<u16>(d, at);
    }
    s.items.resize(get<u32>(d, at));
    for (ItemD& i : s.items) {
        i.frame = get<u16>(d, at);
        i.left = get<s16>(d, at);
        i.top = get<s16>(d, at);
        i.sx = get<s16>(d, at);
        i.sy = get<s16>(d, at);
        i.z = get<s16>(d, at);
        i.height = get<s16>(d, at);
        i.mirrored = get<u8>(d, at);
        i.translucent = get<u8>(d, at);
    }
    for (Page& p : s.pages) {
        p.idx.assign(&d[at], &d[at] + size_t(p.w) * p.h);
        at += size_t(p.w) * p.h;
        s.texels += size_t(p.w) * p.h;
        // Indices: swizzled once (what a cache of frames pays per texel).
        if (!C3D_TexInit(&p.l8, p.w, p.h, GPU_L8) || !C3D_TexInit(&p.rgb, p.w, p.h, GPU_RGBA5551)) return false;
        C3D_TexSetFilter(&p.l8, GPU_NEAREST, GPU_NEAREST);
        C3D_TexSetFilter(&p.rgb, GPU_NEAREST, GPU_NEAREST);
        u64 t0 = svcGetSystemTick();
        u8* t = static_cast<u8*>(p.l8.data);
        for (u32 y = 0; y < u32(p.h); ++y) {
            const u8* row = &p.idx[y * p.w];
            for (u32 x = 0; x < u32(p.w); ++x) t[tiled(x, y, p.w, p.h)] = row[x];
        }
        GSPGPU_FlushDataCache(t, p.w * p.h);
        s.swizzle_l8_ms += ms_since(t0);
        t0 = svcGetSystemTick();
        build_rgb(s, p);
        s.build_rgb_ms += ms_since(t0);
        for (u32 y = 0; y < u32(p.h); ++y)
            for (u32 x = 0; x < u32(p.w); ++x)
                if (const u8 c = p.idx[y * p.w + x]; c >= 1 && c <= 14) p.cycled.push_back(tiled(x, y, p.w, p.h) << 8 | c);
    }
    if (at + 2 * 400 * 240 * 3 <= d.size()) {
        s.ref_half.assign(&d[at], &d[at] + 400 * 240 * 3);
        s.ref_box.assign(&d[at] + 400 * 240 * 3, &d[at] + 2 * 400 * 240 * 3);
    }
    return true;
}

// ------------------------------------------------------------ palette lookup

// How an index becomes a table entry: the index t (0..255) is read as the
// normal component n = 2 t / 255 - 1, the input is N.V = n s (s set by the
// view's direction), and the entry is floor or round of 128 N.V (signed
// tables: entries -128..127 at i & 0xFF). Each table value is the colour
// component v through an encoding.
struct Cand {
    float s;
    int model;  // 0 floor, 1 round, 2 as measured by the probe (g_probe)
    int enc;    // 0: v * 4096 / 255, 1: v * 16 + 8, 2: calibrated on the console (g_cal)
};

// Measured on the console: the table value giving each output level (the
// middle of the values that give it), and the entry each index lands on.
u32 g_cal[256];
int g_probe[256];

u32 encode(int v, int enc) {
    if (enc == 2) return g_cal[v];
    int e = enc == 0 ? int(std::lround(v * 4096.0 / 255)) : v * 16 + 8;
    return u32(std::clamp(e, 0, 4095));
}

int entry_of(int t, const Cand& c) {
    if (c.model == 2) return g_probe[t] - 128;
    const double x = (2.0 * t / 255 - 1) * c.s * 128;
    const int e = c.model == 1 ? int(std::lround(x)) : int(std::floor(x));
    return std::clamp(e, -128, 127);
}

// The table for one channel: each entry the colour of the index that lands
// there; the entries no index lands on, the nearest one's.
void fill_lut(C3D_LightLut& lut, const u8 pal[256][3], int ch, const Cand& c) {
    int owner[256];
    std::fill(owner, owner + 256, -1);
    for (int t = 0; t < 256; ++t) {
        const int e = entry_of(t, c) + 128;
        if (owner[e] < 0) owner[e] = t;
    }
    int last = -1;
    for (int e = 0; e < 256; ++e) {
        if (owner[e] >= 0) last = owner[e];
        else if (last >= 0) owner[e] = last;
    }
    for (int e = 255; e >= 0; --e)
        if (owner[e] < 0) owner[e] = owner[std::min(255, e + 1)];
    for (int e = 0; e < 256; ++e) lut.data[(e - 128) & 0xFF] = encode(pal[owner[e]][ch], c.enc);
}

// Probe: each entry's value gives its own number (e + 128), to see which
// entry an index lands on.
void fill_probe(C3D_LightLut& lut) {
    for (int e = 0; e < 256; ++e) lut.data[(e - 128) & 0xFF] = encode(e, 2);
}

C3D_FVec view_dir(float s) {
    // (a, -b, 0) with a - b = s, a^2 + b^2 = 1: N.V = n s for N = (n, n, n).
    const float a = (s + std::sqrt(2 - s * s)) / 2, b = a - s;
    return FVec4_New(a, -b, 0, 0);
}

// ------------------------------------------------------------ geometry

struct Geo {
    Vertex* verts;
    u16* index;
    int nv = 0, ni = 0;
    std::vector<int> run_page, run_first, run_count;  // draws: page, first index, count
    void clear() {
        nv = ni = 0;
        run_page.clear();
        run_first.clear();
        run_count.clear();
    }
    void begin(int page) {
        if (run_page.empty() || run_page.back() != page) {
            run_page.push_back(page);
            run_first.push_back(ni);
            run_count.push_back(0);
        }
    }
};

inline s16 q4(float v) { return s16(std::lround(v * 4)); }

// One quad per item (both eyes the same). `grouped`: by page (one draw
// each), the draw order kept by the depth test (each quad's depth its place
// in the list, in the vertex's fourth short).
void build_quads(const Scene& s, Geo& g, bool grouped = false) {
    g.clear();
    const int passes = grouped ? int(s.pages.size()) : 1;
    for (int pass = 0; pass < passes; ++pass)
    for (size_t n = 0; n < s.items.size(); ++n) {
        const ItemD& it = s.items[n];
        const Frame& f = s.frames[it.frame];
        if (!f.w || !f.h || g.nv + 4 > kMaxVerts || (grouped && f.page != pass)) continue;
        g.begin(f.page);
        const s16 d = grouped ? s16(n + 1) : 0;
        const s16 x0 = s16(it.left * 4), y0 = s16(it.top * 4), x1 = s16((it.left + f.w) * 4), y1 = s16((it.top + f.h) * 4);
        s16 u0 = s16(f.x * 4), u1 = s16((f.x + f.w) * 4);
        if (it.mirrored) std::swap(u0, u1);
        const s16 v0 = s16(f.y * 4), v1 = s16((f.y + f.h) * 4);
        Vertex* v = g.verts + g.nv;
        v[0] = {x0, y0, 0, d, u0, v0};
        v[1] = {x1, y0, 0, d, u1, v0};
        v[2] = {x1, y1, 0, d, u1, v1};
        v[3] = {x0, y1, 0, d, u0, v1};
        u16* i = g.index + g.ni;
        const u16 b = u16(g.nv);
        i[0] = b, i[1] = u16(b + 1), i[2] = u16(b + 2), i[3] = b, i[4] = u16(b + 2), i[5] = u16(b + 3);
        g.nv += 4;
        g.ni += 6;
        g.run_count.back() += 6;
    }
}

struct P2 {
    float x, y;
};
// The part of a convex polygon where a x + b y + c >= 0.
int clip(const P2* in, int n, float a, float b, float c, P2* out) {
    int m = 0;
    for (int i = 0; i < n; ++i) {
        const P2 p = in[i], q = in[(i + 1) % n];
        const float fp = a * p.x + b * p.y + c, fq = a * q.x + b * q.y + c;
        if (fp >= 0) out[m++] = p;
        if ((fp >= 0) != (fq >= 0)) {
            const float t = fp / (fp - fq);
            out[m++] = {p.x + (q.x - p.x) * t, p.y + (q.y - p.y) * t};
        }
    }
    return m;
}

// Stereo: each item's sprite cut into its box's faces (Surface8::set_depth):
// a pixel (u, v) from the anchor is at height z - v - |u| / 2, at most the
// box's top (z + height). Four convex pieces: left / right of the anchor,
// below / above the top's edge; each vertex shifted by its height (full-size
// pixels: height / 12, at most 16 either way, a storey of 96 standing 8 px
// out at half size).
void build_faces(const Scene& s, Geo& g) {
    g.clear();
    for (const ItemD& it : s.items) {
        const Frame& f = s.frames[it.frame];
        if (!f.w || !f.h || g.nv + 32 > kMaxVerts) continue;
        g.begin(f.page);
        const float L = it.left, T = it.top, R = it.left + f.w, B = it.top + f.h;
        const P2 rect[4] = {{L, T}, {R, T}, {R, B}, {L, B}};
        const float sx = it.sx, sy = it.sy, H = it.height, z = it.z;
        for (int piece = 0; piece < 4; ++piece) {
            const bool right = piece & 1, top = piece & 2;
            P2 a[12], b[12];
            // Side: u <= 0 (left) or u >= 0 (right): u = x - sx.
            int n = clip(rect, 4, right ? 1.0f : -1.0f, 0, right ? -sx : sx, a);
            // Height on that side's face: h = -v + u/2 (left), -v - u/2 (right).
            // Below the top's edge: h <= H; above: h >= H.
            const float hu = right ? -0.5f : 0.5f;  // dh/du
            // h - H = -(y - sy) + hu (x - sx) - H
            const float ca = hu, cb = -1, cc = sy - hu * sx - H;
            n = top ? clip(a, n, ca, cb, cc, b) : clip(a, n, -ca, -cb, -cc, b);
            if (n < 3) continue;
            const u16 base = u16(g.nv);
            for (int k = 0; k < n; ++k) {
                const float x = b[k].x, y = b[k].y;
                const float h = top ? z + H : z + ca * x + cb * y + (sy - hu * sx);
                const float shift = std::clamp(h / 12, -16.0f, 16.0f);
                const float fx = it.mirrored ? f.x + (R - x) : f.x + (x - L);
                const float fy = f.y + (y - T);
                g.verts[g.nv++] = {q4(x), q4(y), q4(shift), 0, q4(fx), q4(fy)};
            }
            for (int k = 1; k + 1 < n; ++k) {
                g.index[g.ni++] = base;
                g.index[g.ni++] = u16(base + k);
                g.index[g.ni++] = u16(base + k + 1);
                g.run_count.back() += 3;
            }
        }
    }
}

// ------------------------------------------------------------ configurations

enum Config { kLut800, kLut400, kRgb800, kRgb400, kResolve800, kLut800Grouped, kStereoLut800, kStereoLut400, kStereoRgb800, kConfigs };
const char* kNames[kConfigs] = {"lut 800", "lut 400", "rgb 800", "rgb 400", "resolve", "lut 800 grp", "st lut 800", "st lut 400", "st rgb 800"};
bool is_lut(int c) { return c != kRgb800 && c != kRgb400 && c != kStereoRgb800; }
bool is_800(int c) { return c != kLut400 && c != kRgb400 && c != kStereoLut400; }
bool is_stereo(int c) { return c >= kStereoLut800; }

struct Gpu {
    shaderProgram_s program;
    int u_proj, u_xf, u_ts, u_eye, u_view;
    C3D_Tex idx;
    C3D_RenderTarget *idx_t, *out800, *out400;  // one output for both eyes, in turn
    C3D_LightEnv env;
    C3D_Light light, light2;  // light2: the same, doubling the output (on with g_lights == 2)
    C3D_LightLut lut[3];
    Vertex* quad;  // full-screen quads: 800x480 and 400x240 (output), indices after
    u16* quad_index;
};

constexpr u32 kTransfer800 = GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
                             GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) |
                             GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_XY);
constexpr u32 kTransfer400 = GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
                             GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) |
                             GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO);

void reset_tev() {
    for (int s = 0; s < 6; ++s) C3D_TexEnvInit(C3D_GetTexEnv(s));
}

void set_proj(Gpu& g, bool tilt, float w, float h, float sx, float sy, float ox, float oy) {
    C3D_Mtx m;
    if (tilt) Mtx_OrthoTilt(&m, 0, w, h, 0, 1, -1, true);
    else Mtx_Ortho(&m, 0, w, 0, h, 1, -1, true);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, g.u_proj, &m);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, g.u_xf, sx, sy, ox, oy);
}

// The sprites: index (L8, A from the index: 0 is transparent) or colour (RGBA5551).
void sprite_state(bool lut) {
    C3D_LightEnvBind(nullptr);
    reset_tev();
    C3D_TexEnv* e = C3D_GetTexEnv(0);
    C3D_TexEnvSrc(e, C3D_Both, GPU_TEXTURE0);
    C3D_TexEnvFunc(e, C3D_Both, GPU_REPLACE);
    if (lut) C3D_TexEnvOpAlpha(e, GPU_TEVOP_A_SRC_R);
    C3D_AlphaTest(true, GPU_GREATER, 0);
}

void draw_runs(Gpu& g, const Scene& s, const Geo& geo, bool lut, int& draws) {
    for (size_t r = 0; r < geo.run_page.size(); ++r) {
        if (!geo.run_count[r]) continue;
        const Page& p = s.pages[geo.run_page[r]];
        C3D_TexBind(0, lut ? const_cast<C3D_Tex*>(&p.l8) : const_cast<C3D_Tex*>(&p.rgb));
        C3D_FVUnifSet(GPU_VERTEX_SHADER, g.u_ts, 0.25f / p.w, 0.25f / p.h, 0, 0);
        C3D_DrawElements(GPU_TRIANGLES, geo.run_count[r], C3D_UNSIGNED_SHORT, geo.index + geo.run_first[r]);
        ++draws;
    }
}

// The palette lookup: the index buffer as the bump map, the tables'
// output (the second specular colour) straight out.
void resolve(Gpu& g, bool big, C3D_FVec view) {
    C3D_LightEnvBind(&g.env);
    g.env.flags |= C3DF_LightEnv_Dirty | C3DF_LightEnv_MtlDirty | C3DF_LightEnv_LCDirty;
    g.light.flags |= C3DF_Light_Dirty;
    g.light2.flags |= C3DF_Light_Dirty;
    reset_tev();
    C3D_TexEnv* e = C3D_GetTexEnv(0);
    C3D_TexEnvSrc(e, C3D_RGB, GPU_FRAGMENT_SECONDARY_COLOR);
    C3D_TexEnvFunc(e, C3D_RGB, GPU_REPLACE);
    C3D_TexEnvSrc(e, C3D_Alpha, GPU_CONSTANT);
    C3D_TexEnvFunc(e, C3D_Alpha, GPU_REPLACE);
    C3D_TexEnvColor(e, 0xFFFFFFFF);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_TexBind(g_variant & 2 ? 2 : 0, &g.idx);
    if (g_variant & 1) {
        C3D_FVec l = view;
        C3D_LightPosition(&g.light, &l);
    }
    C3D_FVUnifSet(GPU_VERTEX_SHADER, g.u_ts, 0.25f / kIW, 0.25f / kIH, 0, 0);
    const float vk = g_variant & 4 ? 100 : 1;
    C3D_FVUnifSet(GPU_VERTEX_SHADER, g.u_view, view.x * vk, view.y * vk, view.z * vk, 0);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, g.u_eye, 0, 0, 0, 0);
    set_proj(g, true, big ? kFW : kFW / 2, big ? kFH : kFH / 2, 0.25f, 0.25f, 0, 0);
    C3D_DrawElements(GPU_TRIANGLES, 6, C3D_UNSIGNED_SHORT, g.quad_index + (big ? 0 : 6));
}

void set_luts(Gpu& g) {
    C3D_LightEnvLut(&g.env, GPU_LUT_RR, g_variant & 1 ? GPU_LUTINPUT_LN : GPU_LUTINPUT_NV, true, &g.lut[0]);
    C3D_LightEnvLut(&g.env, GPU_LUT_RG, g_variant & 1 ? GPU_LUTINPUT_LN : GPU_LUTINPUT_NV, true, &g.lut[1]);
    C3D_LightEnvLut(&g.env, GPU_LUT_RB, g_variant & 1 ? GPU_LUTINPUT_LN : GPU_LUTINPUT_NV, true, &g.lut[2]);
}

// Reads the 400x240 picture from a render target (scaled down 2x2 when 800x480).
std::vector<u8> read_back(C3D_RenderTarget* t, bool big) {
    u8* lin = static_cast<u8*>(linearAlloc(240 * 400 * 4));
    C3D_SyncDisplayTransfer(static_cast<u32*>(t->frameBuf.colorBuf), big ? GX_BUFFER_DIM(480, 800) : GX_BUFFER_DIM(240, 400),
                            reinterpret_cast<u32*>(lin), GX_BUFFER_DIM(240, 400),
                            GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
                                GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                                GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                                GX_TRANSFER_SCALING(big ? GX_TRANSFER_SCALE_XY : GX_TRANSFER_SCALE_NO));
    std::vector<u8> rgb(400 * 240 * 3);
    for (int y = 0; y < 240; ++y)
        for (int x = 0; x < 400; ++x) {
            const u8* v = lin + 4 * (x * 240 + (239 - y));  // A, B, G, R
            u8* o = &rgb[3 * (y * 400 + x)];
            o[0] = v[3], o[1] = v[2], o[2] = v[1];
        }
    linearFree(lin);
    return rgb;
}

// The 800x480 picture as rendered (no scaling).
std::vector<u8> read_full(C3D_RenderTarget* t) {
    u8* lin = static_cast<u8*>(linearAlloc(480 * 800 * 4));
    C3D_SyncDisplayTransfer(static_cast<u32*>(t->frameBuf.colorBuf), GX_BUFFER_DIM(480, 800), reinterpret_cast<u32*>(lin),
                            GX_BUFFER_DIM(480, 800),
                            GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
                                GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                                GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
    std::vector<u8> rgb(800 * 480 * 3);
    for (int y = 0; y < 480; ++y)
        for (int x = 0; x < 800; ++x) {
            const u8* v = lin + 4 * (x * 480 + (479 - y));
            u8* o = &rgb[3 * (y * 800 + x)];
            o[0] = v[3], o[1] = v[2], o[2] = v[1];
        }
    linearFree(lin);
    return rgb;
}

void write_ppm(const char* name, const std::vector<u8>& rgb, int w = 400, int h = 240) {
    if (FILE* o = std::fopen(name, "wb")) {
        std::fprintf(o, "P6\n%d %d\n255\n", w, h);
        std::fwrite(rgb.data(), 1, rgb.size(), o);
        std::fclose(o);
    }
}

// |difference| per channel against a reference: mean, max, share exact.
struct Score {
    double mean = 0, exact = 0;
    int most = 0;
};
Score score(const std::vector<u8>& a, const std::vector<u8>& ref) {
    Score r;
    if (ref.size() != a.size()) return r;
    long sum = 0, exact = 0;
    for (size_t i = 0; i < a.size(); i += 3) {
        int m = 0;
        for (int k = 0; k < 3; ++k) {
            const int e = std::abs(int(a[i + k]) - int(ref[i + k]));
            sum += e;
            m = std::max(m, e);
        }
        exact += m == 0;
        r.most = std::max(r.most, m);
    }
    r.mean = double(sum) / a.size();
    r.exact = 300.0 * exact / a.size();
    return r;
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

u32 clear_colour(const u8* c) { return u32(c[0]) << 24 | u32(c[1]) << 16 | u32(c[2]) << 8 | 0xFF; }

}  // namespace

int main() {
    gfxInitDefault();
    gfxSet3D(true);
    consoleInit(GFX_BOTTOM, nullptr);
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE * 8);
    romfsInit();
    mkdir("sdmc:/3ds", 0777);
    mkdir("sdmc:/3ds/gpusprites", 0777);
    if (FILE* m = std::fopen((std::string(kDir) + "mode.txt").c_str(), "r")) {
        int sign = 1, func = GPU_GREATER;
        const int n = std::fscanf(m, "%d %d %d", &g_variant, &sign, &func);
        if (n < 1) g_variant = 0;
        if (n >= 3) g_depth_sign = float(sign), g_depth_func = GPU_TESTFUNC(func);
        std::fclose(m);
    }

    std::vector<Scene> scenes;
    for (int n = 0; n < 8; ++n) {
        Scene s;
        if (!load(n, s)) break;
        scenes.push_back(std::move(s));
    }
    std::printf("gpusprites: %zu scenes\n", scenes.size());

    Gpu g;
    DVLB_s* dvlb = DVLB_ParseFile((u32*)sprite_shader_shbin, sprite_shader_shbin_size);
    shaderProgramInit(&g.program);
    shaderProgramSetVsh(&g.program, &dvlb->DVLE[0]);
    C3D_BindProgram(&g.program);
    g.u_proj = shaderInstanceGetUniformLocation(g.program.vertexShader, "proj");
    g.u_xf = shaderInstanceGetUniformLocation(g.program.vertexShader, "xf");
    g.u_ts = shaderInstanceGetUniformLocation(g.program.vertexShader, "tscale");
    g.u_eye = shaderInstanceGetUniformLocation(g.program.vertexShader, "eye");
    g.u_view = shaderInstanceGetUniformLocation(g.program.vertexShader, "viewv");
    C3D_AttrInfo* attr = C3D_GetAttrInfo();
    AttrInfo_Init(attr);
    AttrInfo_AddLoader(attr, 0, GPU_SHORT, 4);
    AttrInfo_AddLoader(attr, 1, GPU_SHORT, 2);

    Geo geo;
    geo.verts = static_cast<Vertex*>(linearAlloc((kMaxVerts + 12) * sizeof(Vertex)));
    geo.index = static_cast<u16*>(linearAlloc(kMaxIndex * sizeof(u16)));
    g.quad = geo.verts + kMaxVerts;
    // Full-screen quads (output pixels, texels of the index buffer the same),
    // and the LUT test's 16x16 cells of 16 px (a quad of the test texture).
    const s16 W = kFW * 4, H = kFH * 4;
    g.quad[0] = {0, 0, 0, 0, 0, 0};
    g.quad[1] = {W, 0, 0, 0, W, 0};
    g.quad[2] = {W, H, 0, 0, W, H};
    g.quad[3] = {0, H, 0, 0, 0, H};
    for (int c = 0; c < 4; ++c) {
        g.quad[4 + c] = g.quad[c];
        g.quad[4 + c].x /= 2, g.quad[4 + c].y /= 2, g.quad[4 + c].u /= 2, g.quad[4 + c].v /= 2;
    }
    const s16 T = 256 * 4, TT = 16 * 4;  // the test: 256 px, 16 texels
    g.quad[8] = {0, 0, 0, 0, 0, 0};
    g.quad[9] = {T, 0, 0, 0, TT, 0};
    g.quad[10] = {T, T, 0, 0, TT, TT};
    g.quad[11] = {0, T, 0, 0, 0, TT};
    GSPGPU_FlushDataCache(g.quad, 12 * sizeof(Vertex));
    g.quad_index = static_cast<u16*>(linearAlloc(18 * sizeof(u16)));
    for (int q = 0; q < 3; ++q) {
        const u16 b = u16(kMaxVerts + 4 * q);
        const u16 i[6] = {b, u16(b + 1), u16(b + 2), b, u16(b + 2), u16(b + 3)};
        std::memcpy(g.quad_index + 6 * q, i, sizeof i);
    }
    GSPGPU_FlushDataCache(g.quad_index, 18 * sizeof(u16));
    C3D_BufInfo* buf = C3D_GetBufInfo();
    BufInfo_Init(buf);
    BufInfo_Add(buf, geo.verts, sizeof(Vertex), 2, 0x10);

    // Render targets: the index buffer (a texture), the outputs.
    C3D_TexInitVRAM(&g.idx, kIW, kIH, GPU_RGBA8);
    C3D_TexSetFilter(&g.idx, GPU_NEAREST, GPU_NEAREST);
    g.idx_t = C3D_RenderTargetCreateFromTex(&g.idx, GPU_TEXFACE_2D, 0, GPU_RB_DEPTH16);
    g.out800 = C3D_RenderTargetCreate(480, 800, GPU_RB_RGBA8, -1);
    g.out400 = C3D_RenderTargetCreate(240, 400, GPU_RB_RGBA8, -1);
    std::printf("targets %d %d %d\n", g.idx_t != nullptr, g.out800 != nullptr, g.out400 != nullptr);

    // The palette lookup's lighting: one directional light (needed, unused
    // by the tables), its second specular colour white; R, G, B tables on N.V.
    static const C3D_Material mtl = {{0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {1, 1, 1}, {0, 0, 0}};
    C3D_LightEnvInit(&g.env);
    C3D_LightEnvMaterial(&g.env, &mtl);
    C3D_LightEnvBumpMode(&g.env, GPU_BUMP_AS_BUMP);
    C3D_LightEnvBumpSel(&g.env, g_variant & 2 ? 2 : 0);
    C3D_LightEnvBumpNormalZ(&g.env, true);
    C3D_LightEnvClampHighlights(&g.env, false);
    C3D_LightInit(&g.light, &g.env);
    C3D_LightAmbient(&g.light, 0, 0, 0);
    C3D_LightDiffuse(&g.light, 0, 0, 0);
    C3D_LightSpecular0(&g.light, 0, 0, 0);
    C3D_LightSpecular1(&g.light, 1, 1, 1);
    C3D_FVec ldir = FVec4_New(0, 0, 1, 0);
    C3D_LightPosition(&g.light, &ldir);
    C3D_LightInit(&g.light2, &g.env);
    C3D_LightAmbient(&g.light2, 0, 0, 0);
    C3D_LightDiffuse(&g.light2, 0, 0, 0);
    C3D_LightSpecular0(&g.light2, 0, 0, 0);
    C3D_LightSpecular1(&g.light2, 1, 1, 1);
    C3D_LightPosition(&g.light2, &ldir);
    C3D_LightEnable(&g.light2, false);
    set_luts(g);

    C3D_CullFace(GPU_CULL_NONE);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_ALL);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);

    std::string report, lutrep;
    char line[256];

    // ---------------------------------------------------------- LUT test
    // A 16x16 L8 texture of the indices 0..255, drawn into the index buffer
    // at 16 px a texel (no alpha test), looked up, read back (cells of 8 px).
    const u8 (*pal)[3] = scenes.empty() ? nullptr : scenes[0].pal;
    u8 test_pal[256][3];
    if (!pal) {
        for (int c = 0; c < 256; ++c) test_pal[c][0] = u8(c), test_pal[c][1] = u8(255 - c), test_pal[c][2] = u8(c * 7);
        pal = test_pal;
    }
    C3D_Tex test;
    C3D_TexInit(&test, 16, 16, GPU_L8);
    C3D_TexSetFilter(&test, GPU_NEAREST, GPU_NEAREST);
    for (u32 y = 0; y < 16; ++y)
        for (u32 x = 0; x < 16; ++x) static_cast<u8*>(test.data)[tiled(x, y, 16, 16)] = u8(y * 16 + x);
    GSPGPU_FlushDataCache(test.data, 256);
    auto run_test = [&](C3D_FVec view) {
        C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
        C3D_RenderTargetClear(g.idx_t, C3D_CLEAR_COLOR, 0, 0);
        C3D_FrameDrawOn(g.idx_t);
        sprite_state(true);
        C3D_AlphaTest(false, GPU_ALWAYS, 0);
        set_proj(g, false, kIW, kIH, 0.25f, 0.25f, 0, 0);
        C3D_FVUnifSet(GPU_VERTEX_SHADER, g.u_eye, 0, 0, 0, 0);
        C3D_TexBind(0, &test);
        C3D_FVUnifSet(GPU_VERTEX_SHADER, g.u_ts, 0.25f / 16, 0.25f / 16, 0, 0);
        C3D_DrawElements(GPU_TRIANGLES, 6, C3D_UNSIGNED_SHORT, g.quad_index + 12);
        C3D_FrameDrawOn(g.out800);
        resolve(g, true, view);
        C3D_FrameEnd(0);
        C3D_FrameBegin(C3D_FRAME_SYNCDRAW);  // waits for it
        C3D_FrameEnd(0);
        const std::vector<u8> rgb = read_full(g.out800);
        if (g_debug_test) {
            g_debug_test = false;
            write_ppm((std::string(kDir) + "lut-probe.ppm").c_str(), rgb, 800, 480);
            // The index buffer's red, 1024x512 as stored (rows from the bottom).
            u8* lin = static_cast<u8*>(linearAlloc(kIW * kIH * 4));
            C3D_SyncDisplayTransfer(static_cast<u32*>(g.idx.data), GX_BUFFER_DIM(kIW, kIH), reinterpret_cast<u32*>(lin),
                                    GX_BUFFER_DIM(kIW, kIH),
                                    GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
                                        GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                                        GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                                        GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
            if (FILE* o = std::fopen((std::string(kDir) + "lut-index.pgm").c_str(), "wb")) {
                std::fprintf(o, "P5\n%d %d\n255\n", kIW, kIH);
                for (int i = 0; i < kIW * kIH; ++i) std::fputc(lin[4 * i + 3], o);
                std::fclose(o);
            }
            linearFree(lin);
        }
        std::vector<int> out(256 * 3);
        for (int i = 0; i < 256; ++i) {
            const int x = (i % 16) * 16 + 8, y = (i / 16) * 16 + 8;
            for (int k = 0; k < 3; ++k) out[i * 3 + k] = rgb[3 * (y * 800 + x) + k];
        }
        return out;
    };
    // With one light, and with two (the output doubled: level 255 out of reach
    // with one on the console).
    Cand best{1, 0, 0};
    int best_exact = -1, best_lights = 1;
    u32 best_cal[256];
    std::string fails;
    for (int nl = 1; nl <= 2; ++nl) {
    C3D_LightEnable(&g.light2, nl == 2);
    // Calibration: entry e holds 256 k + e (k = 0..15), so every table value
    // is seen once; index t lands on entry t (s = 1, the emulator's and the
    // first console run's mapping, near enough: neighbours differ by one).
    {
        std::vector<int> out_of(4096, -1);
        for (int k = 0; k < 16; ++k) {
            for (int c = 0; c < 3; ++c)
                for (int e = 0; e < 256; ++e) g.lut[c].data[(e - 128) & 0xFF] = u32(256 * k + e);
            set_luts(g);
            const std::vector<int> o = run_test(view_dir(1));
            for (int t = 0; t < 256; ++t) out_of[256 * k + t] = o[t * 3];
        }
        int missing = 0;
        for (int v = 0; v < 256; ++v) {
            int lo = -1, hi = -1;
            for (int x = 0; x < 4096; ++x)
                if (out_of[x] == v) {
                    if (lo < 0) lo = x;
                    hi = x;
                }
            if (lo < 0) {
                ++missing;
                // The nearest value above.
                int x = 0;
                while (x < 4095 && out_of[x] < v) ++x;
                g_cal[v] = u32(x);
            } else {
                g_cal[v] = u32((lo + hi) / 2);
            }
        }
        lutrep += nl == 1 ? "1 light: " : "2 lights: ";
        lutrep += "calibration: table value for output 0, 1, 2, 128, 254, 255:";
        for (int v : {0, 1, 2, 128, 254, 255}) {
            std::snprintf(line, sizeof line, " %lu", (unsigned long)g_cal[v]);
            lutrep += line;
        }
        std::snprintf(line, sizeof line, "; levels no value gives: %d\n", missing);
        lutrep += line;
        std::printf("L%d cal %lu %lu %lu %lu miss %d\n", nl, (unsigned long)g_cal[1], (unsigned long)g_cal[128],
                    (unsigned long)g_cal[254], (unsigned long)g_cal[255], missing);
    }
    // Which entry each index lands on (the probe), for s = 1.
    for (int k = 0; k < 3; ++k) fill_probe(g.lut[k]);
    set_luts(g);
    {
        const std::vector<int> o = run_test(view_dir(1));
        lutrep += "probe s=1: entry+128 (R channel) per index, 16 a row:\n";
        int off = 0;
        for (int i = 0; i < 256; ++i) {
            g_probe[i] = o[i * 3];
            off += g_probe[i] != i;
            std::snprintf(line, sizeof line, "%4d%s", o[i * 3], i % 16 == 15 ? "\n" : "");
            lutrep += line;
        }
        std::printf("probe: %d indices not on entry t-128\n", off);
    }
    for (int model = 0; model < 3; model += 2)
        for (float sv : {1.0f}) {
            for (int enc = 0; enc < 3; enc += 2) {
                const Cand c{sv, model, enc};
                for (int k = 0; k < 3; ++k) fill_lut(g.lut[k], pal, k, c);
                set_luts(g);
                const std::vector<int> o = run_test(view_dir(sv));
                int exact = 0, most = 0, off1 = 0;
                double sum = 0;
                std::string f;
                for (int i = 0; i < 256; ++i) {
                    int m = 0;
                    for (int k = 0; k < 3; ++k) {
                        const int e = std::abs(o[i * 3 + k] - pal[i][k]);
                        m = std::max(m, e);
                        sum += e;
                    }
                    exact += m == 0;
                    off1 += m == 1;
                    most = std::max(most, m);
                    if (m) {
                        std::snprintf(line, sizeof line, " %d:%d", i, m);
                        f += line;
                    }
                }
                std::snprintf(line, sizeof line, "s %.4f %s enc %d: exact %3d, off by 1 %3d, max %3d, mean %.3f\n", sv,
                              model == 0 ? "floor" : model == 1 ? "round" : "probe", enc, exact, off1, most, sum / 768);
                lutrep += line;
                std::printf("L%d m%d e%d: ex %d off1 %d max %d\n", nl, model, enc, exact, off1, most);
                if (exact > best_exact) {
                    best_exact = exact, best = c, fails = f, best_lights = nl;
                    std::memcpy(best_cal, g_cal, sizeof g_cal);
                }
            }
        }
    }
    std::memcpy(g_cal, best_cal, sizeof g_cal);
    C3D_LightEnable(&g.light2, best_lights == 2);
    lutrep += "failing (index:max error):" + fails + "\n";
    std::snprintf(line, sizeof line, "best: %d light(s) model %d enc %d (%d exact)\n", best_lights, best.model, best.enc, best_exact);
    lutrep += line;
    std::printf("lut %s", line);
    // A palette change: the three tables rebuilt and sent (timed below per frame).
    if (FILE* o = std::fopen((std::string(kDir) + "lut.txt").c_str(), "w")) {
        std::fputs(lutrep.c_str(), o);
        std::fclose(o);
    }
    const C3D_FVec view = view_dir(best.s);

    // ---------------------------------------------------------- scenes
    constexpr int kWarm = 20, kTimed = 60;
    struct Sum {
        double gpu = 0, cmd = 0, verts = 0, pal = 0, frame = 0;
        long draws = 0, nv = 0, tris = 0;
    };
    for (size_t sn = 0; sn < scenes.size(); ++sn) {
        Scene& s = scenes[sn];
        std::snprintf(line, sizeof line, "s%zu: %zu items, %zu frames, %zu pages (%.2f Mtexels): swizzle L8 %.1f ms, RGBA5551 %.1f ms, cycled texels %zu\n",
                      sn, s.items.size(), s.frames.size(), s.pages.size(), s.texels / 1e6, s.swizzle_l8_ms, s.build_rgb_ms,
                      [&] { size_t n = 0; for (auto& p : s.pages) n += p.cycled.size(); return n; }());
        report += line;
        std::printf("s%zu: %zu items, %zu pages, swizzle %.0f ms\n", sn, s.items.size(), s.pages.size(), s.swizzle_l8_ms);
        u16 pal5551[256];
        for (int c = 0; c < 256; ++c) pal5551[c] = rgba5551(s.pal[c]);

        for (int cfg = 0; cfg < kConfigs; ++cfg) {
            const bool lut = is_lut(cfg), big = is_800(cfg), stereo = is_stereo(cfg);
            C3D_RenderTarget* out = big ? g.out800 : g.out400;
            if (!out) continue;
            C3D_RenderTargetSetOutput(nullptr, GFX_TOP, GFX_RIGHT, 0);
            Sum m;
            std::vector<double> gpu_reads;  // each the citro3d frame before
            u64 last = osGetTime();
            for (int fr = 0; fr < kWarm + kTimed; ++fr) {
                if (!aptMainLoop()) goto quit;
                hidScanInput();
                if (hidKeysDown() & KEY_START) goto quit;
                double cmd = 0;
                // The palette's cycling, every frame (the game's 30 Hz): the
                // tables rebuilt, or the cycled texels rewritten (same values
                // here, so the pictures stay comparable).
                u64 t0 = svcGetSystemTick();
                if (lut) {
                    for (int k = 0; k < 3; ++k) fill_lut(g.lut[k], s.lut_pal, k, best);
                    set_luts(g);
                } else {
                    for (Page& p : s.pages) {
                        u16* t = static_cast<u16*>(p.rgb.data);
                        for (u32 c : p.cycled) t[c >> 8] = pal5551[c & 0xFF];
                        if (!p.cycled.empty()) GSPGPU_FlushDataCache(t, p.w * p.h * 2);
                    }
                }
                const double pal_ms = ms_since(t0);
                t0 = svcGetSystemTick();
                if (stereo) build_faces(s, geo);
                else build_quads(s, geo, cfg == kLut800Grouped);
                GSPGPU_FlushDataCache(geo.verts, geo.nv * sizeof(Vertex));
                GSPGPU_FlushDataCache(geo.index, geo.ni * sizeof(u16));
                const double verts_ms = ms_since(t0);
                int draws = 0;
                for (int eye = 0; eye < (stereo ? 2 : 1); ++eye) {
                    C3D_RenderTarget* o = out;
                    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
                    // The last frame (and its transfer) is done: this one's eye.
                    C3D_RenderTargetSetOutput(o, GFX_TOP, eye ? GFX_RIGHT : GFX_LEFT, big ? kTransfer800 : kTransfer400);
                    gpu_reads.push_back(C3D_GetDrawingTime());  // the last frame's
                    t0 = svcGetSystemTick();
                    C3D_FVUnifSet(GPU_VERTEX_SHADER, g.u_eye, eye ? -1.0f : 0.0f, 0, 0, 0);
                    // 800: quarter pixels to pixels; 400: half a pixel on, halved.
                    const float sc = big ? 0.25f : 0.125f, of = big ? 0 : 0.25f;
                    if (lut) {
                        const bool grouped = cfg == kLut800Grouped;
                        C3D_RenderTargetClear(g.idx_t, grouped ? C3D_CLEAR_ALL : C3D_CLEAR_COLOR, 0, 0);
                        C3D_FrameDrawOn(g.idx_t);
                        if (cfg != kResolve800) {
                            sprite_state(true);
                            set_proj(g, false, kIW, kIH, sc, sc, of, of);
                            // Depth: the place in the list over 1024 (later on top; 16 bits).
                            C3D_FVUnifSet(GPU_VERTEX_SHADER, g.u_eye, eye ? -1.0f : 0.0f, grouped ? g_depth_sign / 1024.0f : 0, 0, 0);
                            if (grouped) C3D_DepthTest(true, g_depth_func, GPU_WRITE_ALL);
                            draw_runs(g, s, geo, true, draws);
                            if (grouped) C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_ALL);
                        }
                        C3D_FrameDrawOn(o);
                        resolve(g, big, view);
                    } else {
                        C3D_RenderTargetClear(o, C3D_CLEAR_COLOR, clear_colour(s.pal[0]), 0);
                        C3D_FrameDrawOn(o);
                        sprite_state(false);
                        set_proj(g, true, big ? kFW : kFW / 2, big ? kFH : kFH / 2, sc, sc, of, of);
                        C3D_FVUnifSet(GPU_VERTEX_SHADER, g.u_eye, eye ? -1.0f : 0.0f, 0, 0, 0);
                        draw_runs(g, s, geo, false, draws);
                    }
                    cmd += ms_since(t0);
                    C3D_FrameEnd(0);
                }
                const u64 now = osGetTime();
                if (fr >= kWarm) {
                    m.cmd += cmd;
                    m.verts += verts_ms;
                    m.pal += pal_ms;
                    m.frame += double(now - last);
                    m.draws += draws;
                    m.nv += geo.nv;
                    m.tris += geo.ni / 3;
                }
                last = now;
            }
            // The last frame's GPU time, then the picture.
            C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
            gpu_reads.push_back(C3D_GetDrawingTime());
            C3D_FrameEnd(0);
            for (size_t k = gpu_reads.size() - size_t(kTimed) * (stereo ? 2 : 1); k < gpu_reads.size(); ++k)
                m.gpu += gpu_reads[k];
            std::snprintf(line, sizeof line,
                          "s%zu %-11s gpu %5.2f cmd %5.2f verts %5.2f pal %5.2f frame %5.1f draws %3ld verts %5ld tris %5ld\n",
                          sn, kNames[cfg], m.gpu / kTimed, m.cmd / kTimed, m.verts / kTimed, m.pal / kTimed,
                          m.frame / kTimed, m.draws / kTimed, m.nv / kTimed, m.tris / kTimed);
            report += line;
            std::printf("%zu %-10s g%5.2f c%4.2f v%4.2f p%4.2f\n", sn, kNames[cfg], m.gpu / kTimed, m.cmd / kTimed,
                        m.verts / kTimed, m.pal / kTimed);
            {
                // The picture (stereo: the right eye, the last drawn), scored
                // against the software's when it is the left eye's.
                const std::vector<u8> pic = read_back(out, big);
                char name[64];
                std::snprintf(name, sizeof name, "%sout-%zu-%d.ppm", kDir, sn, cfg);
                write_ppm(name, pic);
                if (!stereo && cfg != kResolve800) {
                    const Score a = score(pic, big ? s.ref_box : s.ref_half);
                    if (big) {
                        const Score b = score(box_filter(read_full(out)), s.ref_box);
                        std::snprintf(line, sizeof line, "   %.2f/%d %.1f%% cpu %.2f/%d %.1f%%\n", a.mean, a.most,
                                      a.exact, b.mean, b.most, b.exact);
                    } else {
                        std::snprintf(line, sizeof line, "   diff %.2f max %d ex %.1f%%\n", a.mean, a.most, a.exact);
                    }
                    report += line;
                    std::printf("%s", line);
                }
            }
            if (FILE* o = std::fopen((std::string(kDir) + "stats.txt").c_str(), "w")) {
                std::fputs(lutrep.c_str(), o);
                std::fputs(report.c_str(), o);
                std::fclose(o);
            }
        }
    }
    report += "done\n";
    if (FILE* o = std::fopen((std::string(kDir) + "stats.txt").c_str(), "w")) {
        std::fputs(lutrep.c_str(), o);
        std::fputs(report.c_str(), o);
        std::fclose(o);
    }
    std::printf("%sfailing:%.200s\nsaved stats.txt, lut.txt, out-S-C.ppm\nSTART quits\n", lutrep.substr(lutrep.rfind("best:")).c_str(), fails.c_str());
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) break;
        gspWaitForVBlank();
    }
quit:
    C3D_TexDelete(&test);
    C3D_TexDelete(&g.idx);
    for (Scene& s : scenes)
        for (Page& p : s.pages) {
            C3D_TexDelete(&p.l8);
            C3D_TexDelete(&p.rgb);
        }
    linearFree(geo.verts);
    linearFree(geo.index);
    linearFree(g.quad_index);
    shaderProgramFree(&g.program);
    DVLB_Free(dvlb);
    romfsExit();
    C3D_Fini();
    gfxExit();
    return 0;
}
