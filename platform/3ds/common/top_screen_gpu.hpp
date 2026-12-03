#pragma once
// The game's picture on the 3DS top screen through the GPU
// (docs/3ds/display.md, "Through the GPU"): the palette indices are expanded
// row by row into a linear RGB8 picture, which the transfer engine tiles into
// a texture, drawn as one quad onto a render target, which the transfer
// engine copies into the eye's framebuffer. Same picture as
// top_screen.hpp's draw_top_eye, about 2 ms a frame cheaper on a classic 3DS:
// the CPU writes its memory in order instead of column by column, and the GPU
// does the rest while the CPU goes on.
//
// The GPU work is queued and runs while the CPU goes on; finish() waits for it
// before the swap. The game keeps its own pacing and swaps (gfxSwapBuffers):
// the render target has no citro3d output, so citro3d never swaps.

#include "top_screen.hpp"

#include <3ds.h>
#include <citro3d.h>

#include <algorithm>
#include <array>
#include <cstring>

#include "top_screen_shader_shbin.h"

namespace crusader::ctr {

class TopScreenGpu {
public:
    TopScreenGpu() = default;
    TopScreenGpu(const TopScreenGpu&) = delete;
    TopScreenGpu& operator=(const TopScreenGpu&) = delete;
    ~TopScreenGpu() { fini(); }

    // citro3d and the buffers: 384 KiB of linear memory (the expanded
    // picture) and a little for the commands and the quad, the texture and the
    // render target in VRAM. False when any is missing: draw with
    // top_screen.hpp then. After gfxInit; it also counts the refreshes
    // (vblanks()), and takes GSP's VBlank0 callback for it.
    bool init() {
        if (ok_) return true;
        if (!C3D_Init(kCommandBytes)) return false;
        c3d_ = true;
        dvlb_ = DVLB_ParseFile(reinterpret_cast<u32*>(const_cast<u8*>(top_screen_shader_shbin)), top_screen_shader_shbin_size);
        if (!dvlb_) return fail();
        shaderProgramInit(&program_);
        shaderProgramSetVsh(&program_, &dvlb_->DVLE[0]);
        u_proj_ = shaderInstanceGetUniformLocation(program_.vertexShader, "proj");
        linear_ = static_cast<u8*>(linearAlloc(kTexW * kTexH * 3));
        quad_ = static_cast<Vertex*>(linearAlloc(4 * sizeof(Vertex)));
        if (!linear_ || !quad_) return fail();
        std::memset(linear_, 0, kTexW * kTexH * 3);
        if (!C3D_TexInitVRAM(&tex_, kTexW, kTexH, GPU_RGB8)) return fail();
        tex_ok_ = true;
        C3D_TexSetFilter(&tex_, GPU_NEAREST, GPU_NEAREST);
        target_ = C3D_RenderTargetCreate(kScreenH, kScreenW, GPU_RB_RGBA8, -1);
        if (!target_) return fail();
        Mtx_OrthoTilt(&proj_, 0, kScreenW, kScreenH, 0, 1, -1, true);
        ok_ = true;
        return true;
    }

    void fini() {
        // A stalled GPU never empties citro3d's queue, which every call
        // below waits for: leave it to the system at exit.
        if (c3d_ && !stalled_) {
            finish();
            if (target_) C3D_RenderTargetDelete(target_);
            if (tex_ok_) C3D_TexDelete(&tex_);
            if (quad_) linearFree(quad_);
            if (linear_) linearFree(linear_);
            if (dvlb_) {
                shaderProgramFree(&program_);
                DVLB_Free(dvlb_);
            }
            C3D_Fini();
        }
        target_ = nullptr;
        tex_ok_ = false;
        quad_ = nullptr;
        linear_ = nullptr;
        dvlb_ = nullptr;
        c3d_ = ok_ = false;
    }

    bool ok() const { return ok_; }
    // The GPU did not finish a picture in time (finish()): ok() is false from
    // then on, and the CPU draws the picture.
    bool stalled() const { return stalled_; }

    // The top screen's refreshes since init(), counted by citro3d on GSP's
    // VBlank0 event (C3D_FrameCounter; its frame rate is the default 60, so
    // one a refresh). citro3d takes that event for itself and sets it again
    // after the HOME menu, so a counter of the program's own would stop.
    static u32 vblanks() { return C3D_FrameCounter(0); }

    // The palette as the expanded picture stores it: B, G, R.
    using Bgr = std::array<std::array<u8, 3>, 256>;
    static Bgr bgr(const Palette& palette) {
        Bgr out;
        for (int i = 0; i < 256; ++i) out[i] = {palette.colors[i].b, palette.colors[i].g, palette.colors[i].r};
        return out;
    }

    // The w x h picture whose row y is row(y), every step-th pixel of it
    // kept, expanded into `out` (rows of kTexW pixels, B, G, R): what show()
    // gives the GPU when `out` is picture(). Touches nothing else, so another
    // thread may run it.
    template <class Row>
    static void expand(u8* out, int w, int h, int step, const Bgr& bgr, Row row) {
        w = std::min(w, kScreenW);
        h = std::min(h, kScreenH);
        for (int y = 0; y < h; ++y) {
            const std::uint8_t* in = row(y);
            u8* o = out + y * kTexW * 3;
            for (int x = 0; x < w; ++x, o += 3) {
                const auto& c = bgr[in[step * x]];
                o[0] = c[0];
                o[1] = c[1];
                o[2] = c[2];
            }
        }
    }
    // The expanded picture's memory (linear, kTexW x kTexH, B, G, R).
    u8* picture() { return linear_; }
    static constexpr std::size_t kPictureBytes = std::size_t{512} * 256 * 3;

    // Starts showing the w x h picture whose row y is row(y), every step-th
    // pixel of it kept, centred in `eye`'s back buffer. The CPU expands it;
    // the GPU work is queued and runs while the caller goes on. The previous
    // draw is finished first (one picture buffer). Call finish() before the
    // swap.
    template <class Row>
    void draw(gfx3dSide_t eye, int w, int h, int step, const Palette& palette, Row row) {
        finish();
        if (stalled_) return;
        expand(linear_, w, h, step, bgr(palette), row);
        GSPGPU_FlushDataCache(linear_, kTexW * kTexH * 3);
        show(eye, w, h);
    }

    // Starts showing the w x h picture already expanded in picture() and
    // flushed from the data cache, as draw() does. Nothing may write
    // picture() until finish() returns.
    void show(gfx3dSide_t eye, int w, int h) {
        finish();
        if (stalled_) return;
        w = std::min(w, kScreenW);
        h = std::min(h, kScreenH);
        if (w != quad_w_ || h != quad_h_) set_quad(w, h);

        C3D_FrameBegin(0);
        u32* const commands = gpuCmdBuf;  // the frame's commands start at the buffer's start
        // Queued inside a frame, a "sync" transfer does not wait.
        // The vertical flip puts image row y at texture row y / 256 counted
        // as the texture coordinates count it.
        C3D_SyncDisplayTransfer(reinterpret_cast<u32*>(linear_), GX_BUFFER_DIM(kTexW, kTexH),
                                static_cast<u32*>(tex_.data), GX_BUFFER_DIM(kTexW, kTexH),
                                GX_TRANSFER_FLIP_VERT(1) | GX_TRANSFER_OUT_TILED(1) | GX_TRANSFER_RAW_COPY(0) |
                                    GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB8) |
                                    GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) |
                                    GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
        if (w < kScreenW || h < kScreenH) C3D_RenderTargetClear(target_, C3D_CLEAR_COLOR, 0x000000FF, 0);
        C3D_FrameDrawOn(target_);
        C3D_BindProgram(&program_);
        C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, u_proj_, &proj_);
        C3D_AttrInfo* attr = C3D_GetAttrInfo();
        AttrInfo_Init(attr);
        AttrInfo_AddLoader(attr, 0, GPU_FLOAT, 2);  // place
        AttrInfo_AddLoader(attr, 1, GPU_FLOAT, 2);  // texture coordinate
        C3D_BufInfo* buf = C3D_GetBufInfo();
        BufInfo_Init(buf);
        BufInfo_Add(buf, quad_, sizeof(Vertex), 2, 0x10);
        C3D_CullFace(GPU_CULL_NONE);
        C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
        C3D_AlphaTest(false, GPU_ALWAYS, 0);
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
        C3D_TexBind(0, &tex_);
        // A stage is sent only when C3D_GetTexEnv marks it changed: set
        // every frame, as nothing else here draws.
        C3D_TexEnv* env = C3D_GetTexEnv(0);
        C3D_TexEnvInit(env);
        C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0);
        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
        for (int s = 1; s < 6; ++s) C3D_TexEnvInit(C3D_GetTexEnv(s));
        C3D_DrawArrays(GPU_TRIANGLE_STRIP, 0, 4);
        // The render target (240 x 400, RGBA8, tiled) into the framebuffer
        // (BGR8, linear, the same column layout): what citro3d's output does,
        // without its swap.
        u8* fb = gfxGetFramebuffer(GFX_TOP, eye, nullptr, nullptr);
        C3D_SyncDisplayTransfer(static_cast<u32*>(target_->frameBuf.colorBuf), GX_BUFFER_DIM(kScreenH, kScreenW),
                                reinterpret_cast<u32*>(fb), GX_BUFFER_DIM(kScreenH, kScreenW),
                                GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
                                    GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                                    GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) |
                                    GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
        // Without GX_CMDLIST_FLUSH citro3d flushes the whole linear heap
        // (4 MiB) from the data cache at each frame's end. With it, only the
        // frame's last command list is flushed, not those split off before
        // each transfer above (C3D_SyncDisplayTransfer queues them unflushed):
        // the GPU would read stale commands from memory and hang, on a
        // console only (an emulator has no cache). So the whole command
        // buffer is flushed here; the picture and the quad were above.
        GSPGPU_FlushDataCache(commands, kCommandBytes);
        C3D_FrameEnd(GX_CMDLIST_FLUSH);
        pending_ = true;
    }

    // Waits until the last draw's picture is in its framebuffer. A GPU that
    // takes longer than kStallUs (a frame takes about 1 ms) has stalled:
    // the game goes on with the CPU's picture instead of freezing.
    void finish() {
        if (!pending_) return;
        pending_ = false;
        // Beginning a frame waits for the queue; the frame is empty, so
        // ending it runs nothing.
        const u64 start = svcGetSystemTick();
        while (!C3D_FrameBegin(C3D_FRAME_NONBLOCK)) {
            if (svcGetSystemTick() - start > kStallUs * (SYSCLOCK_ARM11 / 1'000'000)) {
                stalled_ = true;
                ok_ = false;
                return;
            }
            svcSleepThread(100'000);
        }
        C3D_FrameEnd(GX_CMDLIST_FLUSH);
    }

private:
    static constexpr int kScreenW = 400, kScreenH = 240;
    static constexpr int kTexW = 512, kTexH = 256;
    static constexpr std::size_t kCommandBytes = 0x8000;  // a few hundred bytes a frame
    static constexpr u64 kStallUs = 200'000;

    struct Vertex {
        float x, y, u, v;
    };

    // The quad over the picture's place, centred as draw_top_eye centres it.
    void set_quad(int w, int h) {
        const float x0 = (kScreenW - w) / 2, y0 = (kScreenH - h) / 2;
        const float x1 = x0 + w, y1 = y0 + h;
        const float u = float(w) / kTexW, v = float(h) / kTexH;
        quad_[0] = {x0, y0, 0, 0};
        quad_[1] = {x1, y0, u, 0};
        quad_[2] = {x0, y1, 0, v};
        quad_[3] = {x1, y1, u, v};
        GSPGPU_FlushDataCache(quad_, 4 * sizeof(Vertex));
        quad_w_ = w;
        quad_h_ = h;
    }

    bool fail() {
        fini();
        return false;
    }

    bool c3d_ = false, ok_ = false, tex_ok_ = false, pending_ = false, stalled_ = false;
    DVLB_s* dvlb_ = nullptr;
    shaderProgram_s program_{};
    int u_proj_ = -1;
    u8* linear_ = nullptr;
    Vertex* quad_ = nullptr;
    int quad_w_ = -1, quad_h_ = -1;
    C3D_Tex tex_{};
    C3D_RenderTarget* target_ = nullptr;
    C3D_Mtx proj_{};
};

}  // namespace crusader::ctr
