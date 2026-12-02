#pragma once
// The top screen's palette expansion (TopScreenGpu::expand) on the second
// core, overlapping the game's next frame (docs/3ds/display.md, "On the
// second core"). The game hands over a copy of the frame's picture and its
// palette after drawing it; the second core expands it into the GPU's
// picture and flushes it from the data cache while the first core updates
// and draws the next frame, which then shows it. The picture so appears one
// frame (33 ms) later than when the first core expands it itself.
//
// The second core runs the application's threads only for the share of its
// time the system lends (APT_SetAppCpuTimeLimit, shared with the sound's
// thread); the expansion, about 6 ms of work, then takes longer, but only
// has to end within the next frame.

#include "top_screen_gpu.hpp"

#include <3ds.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

namespace crusader::ctr {

class PictureWorker {
public:
    PictureWorker() = default;
    PictureWorker(const PictureWorker&) = delete;
    PictureWorker& operator=(const PictureWorker&) = delete;
    ~PictureWorker() { stop(); }

    // A thread on the second core at `priority`; false when the system
    // lends that core no time (the caller then expands on its own core).
    bool start(s32 priority) {
        if (thread_) return true;
        LightEvent_Init(&go_, RESET_ONESHOT);
        LightEvent_Init(&done_, RESET_STICKY);
        LightEvent_Signal(&done_);  // nothing pending
        thread_ = threadCreate(&PictureWorker::run, this, kStackSize, priority, 1, false);
        return thread_ != nullptr;
    }

    void stop() {
        if (!thread_) return;
        wait();
        quit_ = true;
        LightEvent_Signal(&go_);
        threadJoin(thread_, U64_MAX);
        threadFree(thread_);
        thread_ = nullptr;
    }

    bool running() const { return thread_ != nullptr; }

    // Expands the w x h picture whose row y is row(y) (copied now, so the
    // caller may draw over it at once) with `palette` into `out`, then
    // flushes `out`. The previous picture must be waited for first.
    template <class Row>
    void submit(u8* out, int w, int h, const Palette& palette, Row row) {
        w_ = w;
        h_ = h;
        out_ = out;
        bgr_ = TopScreenGpu::bgr(palette);
        pixels_.resize(std::size_t(w) * h);
        for (int y = 0; y < h; ++y) std::memcpy(pixels_.data() + std::size_t(y) * w, row(y), std::size_t(w));
        LightEvent_Clear(&done_);
        LightEvent_Signal(&go_);
    }

    // Returns once the last picture submitted is expanded and flushed.
    void wait() {
        if (thread_) LightEvent_Wait(&done_);
    }

    // The last expansion's time on the second core, from its start to its
    // end (the time lent by the system included, and not lent excluded).
    double last_us() const { return last_us_.load(std::memory_order_relaxed); }

private:
    static constexpr std::size_t kStackSize = 16 * 1024;

    static void run(void* self) {
        auto* w = static_cast<PictureWorker*>(self);
        for (;;) {
            LightEvent_Wait(&w->go_);
            if (w->quit_) break;
            const u64 start = svcGetSystemTick();
            const int width = w->w_;
            const std::uint8_t* pixels = w->pixels_.data();
            TopScreenGpu::expand(w->out_, width, w->h_, 1, w->bgr_,
                                 [&](int y) { return pixels + std::size_t(y) * width; });
            // From this core: its data cache holds what it wrote.
            GSPGPU_FlushDataCache(w->out_, TopScreenGpu::kPictureBytes);
            w->last_us_.store(static_cast<double>(svcGetSystemTick() - start) / (SYSCLOCK_ARM11 / 1'000'000.0),
                              std::memory_order_relaxed);
            LightEvent_Signal(&w->done_);
        }
    }

    Thread thread_ = nullptr;
    LightEvent go_{}, done_{};
    std::atomic<bool> quit_{false};
    int w_ = 0, h_ = 0;
    u8* out_ = nullptr;
    TopScreenGpu::Bgr bgr_{};
    std::vector<std::uint8_t> pixels_;
    std::atomic<double> last_us_{0};
};

}  // namespace crusader::ctr
