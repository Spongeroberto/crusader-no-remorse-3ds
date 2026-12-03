#pragma once
// The top screen's palette expansion (TopScreenGpu::expand) on the second
// core, overlapping the game's next frame (docs/3ds/display.md, "On the
// second core"). The game hands over a copy of the frame's picture and its
// palette after drawing it; the second core expands it into the GPU's
// picture and flushes it from the data cache while the first core updates
// and draws the next frame, which then shows it. The picture so appears one
// frame (33 ms) later than when the first core expands it itself.
//
// A classic 3DS lets an application have one thread on the second core, the
// sound's (ctr_audio.hpp): the expansion runs there, in slices of rows
// between the sound's refills (attach). Without that thread it gets one of
// its own (start). The second core runs the application's threads only for
// the share of its time the system lends (APT_SetAppCpuTimeLimit); the
// expansion, about 6 ms of work, then takes longer, but only has to end
// within the next frame.

#include "top_screen_gpu.hpp"

#include <3ds.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

namespace crusader::ctr {

class PictureWorker {
public:
    PictureWorker() {
        LightEvent_Init(&go_, RESET_ONESHOT);
        LightEvent_Init(&done_, RESET_STICKY);
        LightEvent_Signal(&done_);  // nothing pending
    }
    PictureWorker(const PictureWorker&) = delete;
    PictureWorker& operator=(const PictureWorker&) = delete;
    ~PictureWorker() { stop(); }

    // Run by another thread that calls step() (the sound's: Audio's side
    // work), woken by `wake(arg)` when a picture is submitted.
    void attach(void (*wake)(void*), void* arg) {
        wake_ = wake;
        wake_arg_ = arg;
    }

    // A thread of its own on the second core at `priority`; false when the
    // system refuses it (the caller then expands on its own core).
    bool start(s32 priority) {
        if (thread_) return true;
        thread_ = threadCreate(&PictureWorker::run, this, kStackSize, priority, 1, false);
        return thread_ != nullptr;
    }

    // Ends the thread of its own. An attached one is not waited for: its
    // thread may be gone already (the sound's ends before this is destroyed).
    void stop() {
        if (!thread_) return;
        wait();
        quit_ = true;
        LightEvent_Signal(&go_);
        threadJoin(thread_, U64_MAX);
        threadFree(thread_);
        thread_ = nullptr;
    }

    bool running() const { return thread_ != nullptr || wake_ != nullptr; }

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
        next_row_ = 0;
        LightEvent_Clear(&done_);
        pending_.store(true, std::memory_order_release);
        if (wake_) wake_(wake_arg_);
        else LightEvent_Signal(&go_);
    }

    // Returns once the last picture submitted is expanded and flushed.
    void wait() {
        if (running()) LightEvent_Wait(&done_);
    }

    // The last expansion's time on the second core, from its start to its
    // end (the time lent by the system included, and not lent excluded).
    double last_us() const { return last_us_.load(std::memory_order_relaxed); }

    // On the second core: expands the next slice of rows of the picture
    // submitted; true while more is left.
    bool step() {
        if (!pending_.load(std::memory_order_acquire)) return false;
        if (next_row_ == 0) start_tick_ = svcGetSystemTick();
        const int width = w_;
        const int first = next_row_, last = std::min(h_, first + kSliceRows);
        const std::uint8_t* pixels = pixels_.data();
        TopScreenGpu::expand(out_ + std::size_t(first) * kRowBytes, width, last - first, 1, bgr_,
                             [&](int y) { return pixels + std::size_t(first + y) * width; });
        next_row_ = last;
        if (last < h_) return true;
        // From this core: its data cache holds what it wrote.
        GSPGPU_FlushDataCache(out_, TopScreenGpu::kPictureBytes);
        last_us_.store(static_cast<double>(svcGetSystemTick() - start_tick_) / (SYSCLOCK_ARM11 / 1'000'000.0),
                       std::memory_order_relaxed);
        pending_.store(false, std::memory_order_release);
        LightEvent_Signal(&done_);
        return false;
    }
    // step() for Audio::set_side_work.
    static bool step_of(void* self) { return static_cast<PictureWorker*>(self)->step(); }

private:
    static constexpr std::size_t kStackSize = 16 * 1024;
    // About 0.5 ms of work a slice on a classic 3DS: the sound's refills
    // (every 5 ms or so) wait at most that long.
    static constexpr int kSliceRows = 16;
    static constexpr std::size_t kRowBytes = 512 * 3;  // TopScreenGpu's picture row

    static void run(void* self) {
        auto* w = static_cast<PictureWorker*>(self);
        for (;;) {
            LightEvent_Wait(&w->go_);
            if (w->quit_) break;
            while (w->step()) {
            }
        }
    }

    Thread thread_ = nullptr;
    void (*wake_)(void*) = nullptr;
    void* wake_arg_ = nullptr;
    LightEvent go_{}, done_{};
    std::atomic<bool> quit_{false};
    std::atomic<bool> pending_{false};
    int w_ = 0, h_ = 0, next_row_ = 0;
    u8* out_ = nullptr;
    u64 start_tick_ = 0;
    TopScreenGpu::Bgr bgr_{};
    std::vector<std::uint8_t> pixels_;
    std::atomic<double> last_us_{0};
};

}  // namespace crusader::ctr
