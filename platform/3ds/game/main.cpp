// Crusader: No Remorse on a 3DS: the game's 800 x 480 view drawn at half
// resolution on the top screen, the player's equipment on the bottom one in
// play (engine/ui/inventory_panel.hpp), the controls in menus. Buttons send
// the original's keys, as the PC version's gamepad does (core/pad_config.hpp).
// There is no mouse: the cursor is never drawn and every menu, screen and
// question is answered with keys. In play a tap on the equipment picks a
// weapon or item. Data comes from romfs:/data when the
// CIA bundles it, else from sdmc:/3ds/crusader/data; saves and settings go to
// sdmc:/3ds/crusader. Sound and music go through the DSP (ctr_audio.hpp).

#include "core/pad_config.hpp"
#include "core/flex_file.hpp"
#include "core/language.hpp"
#include "engine/input/keyboard.hpp"
#include "engine/ui/enhancements_screen.hpp"
#include "engine/ui/inventory_panel.hpp"
#include "ctr_audio.hpp"
#include "game/game.hpp"
#include "picture_worker.hpp"
#include "top_screen.hpp"
#include "top_screen_gpu.hpp"

#include <3ds.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <array>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

// The picture is drawn by the CPU and needs only a few MiB the GPU can read
// (the framebuffers, the sound, the top screen's expanded picture); the rest
// of the 64 MiB goes to the ordinary heap.
extern "C" {
u32 __ctru_linear_heap_size = 4u << 20;
u32 __stacksize__ = 0x40000;  // as the CIA asks (app.rsf StackSize)
}

namespace {

using namespace crusader;

constexpr const char* kRoot = "sdmc:/3ds/crusader";

double now_us() { return static_cast<double>(svcGetSystemTick()) / (SYSCLOCK_ARM11 / 1'000'000.0); }

// The top screen's refreshes since start-up, counted by GSP's event thread:
// by citro3d when the picture goes through the GPU (it takes the VBlank0
// event, TopScreenGpu::vblanks), else here.
std::atomic<u32> g_vblanks{0};
void count_vblank(void*) { g_vblanks.fetch_add(1, std::memory_order_relaxed); }
bool g_citro3d_counts = false;
u32 vblanks() { return g_citro3d_counts ? ctr::TopScreenGpu::vblanks() : g_vblanks.load(); }

// A map's shapes are read on threads of their own while the game's thread
// parses them (Game::set_threaded_shape_reads), two readers: see
// docs/3ds/baseline.md, "Map changes". Each reader runs just above the
// game's thread, so that it issues the next read as soon as one ends instead
// of waiting for the parsing.
constexpr int kShapeReaders = 2;
s32 g_main_priority = 0x30;
std::atomic<int> g_reader_core{-1};  // the core the last reader ran on, shown with the map's times
void shape_reader_setup() {
    svcSetThreadPriority(CUR_THREAD_HANDLE, std::max<s32>(0x18, g_main_priority - 1));
    g_reader_core = svcGetProcessorID();
}

// Where the top screen's palette is expanded: on the second core
// (PictureWorker), one frame behind, when it can be; on the game's core in 3D
// or without the second core. A tap at the bottom of the touch screen (under
// the equipment) switches between the two, to compare them. The share of the
// second core stays at the sound's 30%: at 80% the system's services there
// (GSP among them) slowed the game's thread more than the expansion gained
// (docs/3ds/display.md, "On the second core").
enum PictureMode : int { kPictureCore0, kPictureCore1, kPictureModes };
constexpr u32 kCore1Percent = 30;
constexpr int kModeTapTop = 222;  // touch screen rows from here down: below the equipment and the help


// A steady 30 fps: a picture is shown for two refreshes, never one, and the
// game advances by the refreshes that passed. The kernel ticks at 60 Hz, so
// every frame then moves the world by exactly two ticks; at a frame rate
// between 30 and 60 frames alternate between one tick and two, which judders.
// A frame slower than two refreshes stays up for three (20 fps), still whole
// ticks. A long stall (loading, the system menu) is not played as game time.
constexpr u32 kRefreshesPerFrame = 2;
constexpr u32 kMaxRefreshesPlayed = 6;
constexpr double kRefreshUs = 1'000'000.0 / 60;  // the kernel's tick, not the screen's 59.83 Hz

// The 3DS controls, each sending one of the original's keys as the PC
// version's gamepad does: the modifier key first, released last.
enum Control : int {
    kA, kB, kX, kY, kL, kR, kStart, kSelect,
    kPadUp, kPadDown, kPadLeft, kPadRight,  // the D-pad
    kControlCount,
};

const PadAction* action(int id) { return &kPadActions[static_cast<std::size_t>(id)]; }

// "Yes" to the questions: O, which the yes/no dialogs (ShapeDialog) and
// Weasel's shop take as "oui" / yes, and which is O on QWERTY, QWERTZ and
// AZERTY alike (unlike Y and J).
constexpr PadAction kYes = {"YES", 0x18, false, 'o'};

// Original keys with no PadAction (player_commands.hpp): E uses an energy
// cube, G picks up everything near, B sets off the detpacs.
constexpr PadAction kEnergyCube = {"ENERGY CUBE", 0x12, false, 'e'};
constexpr PadAction kPickUpAll = {"PICK UP ALL", 0x22, false, 'g'};
constexpr PadAction kDetonate = {"DETONATE", 0x30, false, 'b'};

// In play. The circle pad moves, and runs when pushed far out (see
// Controls::move and Controls::run). R held aims (Controls::aim); D-pad left /
// right step aside, or roll when held (Controls::side_button). Y uses
// (Controls::play_action) and SELECT picks up everything or, held, sets off
// the detpacs (Controls::select_button). Weapons and items are picked on the
// touch screen (Controls::touch).
const std::array<const PadAction*, kControlCount> kPlay = {
    action(kPadFire), action(kPadJump), action(kPadSelect), action(kPadUseItem),
    action(kPadCrouch), nullptr, action(kPadMenu), nullptr,
    &kEnergyCube, action(kPadMedkit), nullptr, nullptr,
};
// In menus and screens: the D-pad (or the circle pad) is the arrows, A is
// Enter, B and START are Escape (back, or "no"), X is "yes" and Y is Tab
// (Weasel's shop: weapons or ammunition).
const std::array<const PadAction*, kControlCount> kMenu = {
    action(kPadConfirm), action(kPadMenu), &kYes, action(kPadJump),
    nullptr, nullptr, action(kPadMenu), nullptr,
    action(kPadForward), action(kPadBackward), action(kPadTurnLeft), action(kPadTurnRight),
};
// The arrows the circle pad sends in menus, by 90 degree sector
// counter-clockwise from east.
const std::array<const PadAction*, 4> kMenuArrows = {
    action(kPadTurnRight), action(kPadForward), action(kPadTurnLeft), action(kPadBackward),
};

// Keypad keys (not extended) by 45 degree sector counter-clockwise from east,
// as the PC gamepad sends them: right, up-right (PgUp), up, up-left (Home),
// left, down-left (End), down, down-right (PgDn). With the game's
// directional_move, AvatarMover reads them as screen directions.
constexpr std::array<std::uint8_t, 8> kMoveKeys = {0x4D, 0x49, 0x48, 0x47, 0x4B, 0x4F, 0x50, 0x51};

class Controls {
public:
    explicit Controls(Game& game) : game_(game) {}

    void update() {
        const u32 held = hidKeysHeld();
        const bool menu = !game_.mouse_in_play();
        circlePosition pad;
        hidCircleRead(&pad);
        const std::array<bool, kControlCount> now = {
            (held & KEY_A) != 0, (held & KEY_B) != 0, (held & KEY_X) != 0, (held & KEY_Y) != 0,
            (held & KEY_L) != 0, (held & KEY_R) != 0, (held & KEY_START) != 0, (held & KEY_SELECT) != 0,
            (held & KEY_DUP) != 0, (held & KEY_DDOWN) != 0, (held & KEY_DLEFT) != 0, (held & KEY_DRIGHT) != 0,
        };
        // Last frame's step or roll comes up first.
        if (pulsed_) {
            key(pulsed_->scancode, pulsed_->extended, false);
            if (pulsed_->modifier) key(pulsed_->modifier, false, false);
            pulsed_ = nullptr;
        }
        const double t = now_us();
        for (int c = 0; c < kControlCount; ++c) {
            if (now[c] && !held_[c]) {
                press(c, menu ? kMenu[c] : play_action(c));
            }
            if (!now[c] && held_[c]) release(c);
            held_[c] = now[c];
        }
        if (menu) select_down_ = false;  // a menu drops the press: no G into it
        else select_button(now[kSelect], t);
        if (menu) side_ = -1;  // a menu drops the press: no step into it
        else side_button(now[kPadLeft] ? 0 : now[kPadRight] ? 1 : -1, t);
        aim(!menu && now[kR], pad);
        if (menu) {
            move(-1);  // no move key held under a menu
            run(false);
            arrow(direction(pad, 4, arrow_dir_));
        } else if (aiming_) {
            arrow(-1);
            move(-1);  // the circle pad aims instead
            run(false);
        } else {
            arrow(-1);
            const int dir = direction(pad, 8, move_dir_);
            // Shift goes down before the move key, so the first step is already a run.
            run(dir >= 0 && far_out(pad, running_));
            move(dir);
        }
    }

    // A tap on the equipment (`shown`, as drawn) makes that weapon or item
    // active at once (Game::select_equipment), not by turning through the
    // others with the game's keys.
    void touch(const InventoryPanel::State& shown) {
        if (!shown.shown || !(hidKeysDown() & KEY_TOUCH)) return;
        touchPosition t;
        hidTouchRead(&t);
        const InventoryPanel::Hit hit = InventoryPanel::hit(t.px, t.py);
        switch (hit.target) {
        case InventoryPanel::Target::Weapon:
            if (shown.weapons[hit.slot - InventoryPanel::kFirstWeapon].id) game_.select_equipment(true, hit.slot);
            break;
        case InventoryPanel::Target::Item:
            if (shown.items[hit.slot - InventoryPanel::kFirstItem].id) game_.select_equipment(false, hit.slot);
            break;
        case InventoryPanel::Target::None: break;
        }
    }

private:
    // How long D-pad left / right is held to roll instead of stepping aside.
    // The step goes at the release, not the press: the game drops a key
    // pressed while the player is busy (AvatarMover), so a step sent at once
    // would swallow the roll.
    static constexpr double kRollHoldUs = 200'000;

    // How long SELECT is held to set off the detpacs instead of picking up.
    static constexpr double kHoldUs = 400'000;

    // Y uses: the active item (U), or in the selection mode the selected
    // item, which Enter uses or picks up (U would leave an item on the floor).
    const PadAction* play_action(int control) const {
        if (control == kY && game_.selecting()) return action(kPadConfirm);
        return kPlay[control];
    }

    // SELECT, `down` at `t`: a short press picks up everything at its
    // release; held past kHoldUs it sets off the detpacs, once.
    void select_button(bool down, double t) {
        if (down && !select_down_) {
            select_since_ = t;
            select_held_ = false;
        } else if (down && !select_held_ && t - select_since_ >= kHoldUs) {
            pulse(&kDetonate);
            select_held_ = true;
        } else if (!down && select_down_ && !select_held_) {
            pulse(&kPickUpAll);
        }
        select_down_ = down;
    }

    // D-pad left (0), right (1) or neither (-1) held at `t`: a short press
    // steps aside at its release; held past kRollHoldUs it rolls, once.
    // Switching sides ends the press of the first.
    void side_button(int side, double t) {
        if (side == side_) {
            if (side_ >= 0 && !side_rolled_ && t - side_since_ >= kRollHoldUs) {
                pulse(action(side_ == 0 ? kPadRollLeft : kPadRollRight));
                side_rolled_ = true;
            }
            return;
        }
        if (side_ >= 0 && !side_rolled_) pulse(action(side_ == 0 ? kPadStepLeft : kPadStepRight));
        side_ = side;
        side_since_ = t;
        side_rolled_ = false;
    }

    // Pressed now (the modifier first), released at the next update(): the
    // modifier is held for one frame only, so that it does not reach the
    // repeats of a move key held meanwhile (Ctrl or Alt with a keypad key is
    // another move).
    void pulse(const PadAction* a) {
        if (pulsed_) {
            key(pulsed_->scancode, pulsed_->extended, false);
            if (pulsed_->modifier) key(pulsed_->modifier, false, false);
        }
        if (a->modifier) key(a->modifier, false, true);
        key(a->scancode, a->extended, true, a->ascii);
        pulsed_ = a;
    }

    // R held: the circle pad points the weapon (Game::set_aim_stick, which
    // draws it and enters the aiming mode) and the player stays put; with
    // the pad near the centre the aim keeps its angle, straight ahead at
    // first. Letting go ends the aiming mode at once.
    void aim(bool on, const circlePosition& pad) {
        if (on && !aiming_) aim_deg_ = game_.facing_screen_deg();
        if (!on) {
            if (aiming_) game_.leave_aim();
            aiming_ = false;
            return;
        }
        aiming_ = true;
        const double len = std::hypot(static_cast<double>(pad.dx), static_cast<double>(pad.dy));
        if (len > 40.0) {
            aim_deg_ = std::atan2(static_cast<double>(pad.dy), static_cast<double>(pad.dx)) * 180.0 / 3.14159265358979;
        }
        game_.set_aim_stick(true, aim_deg_);
    }

    void key(std::uint8_t scancode, bool extended, bool pressed, std::uint8_t ascii = 0) {
        // The BIOS shift flags follow the modifier keys, as the keyboard ISR keeps them.
        std::uint16_t mod = 0;
        if (!extended) {
            if (scancode == kScCtrl) mod = kLeftCtrl | kCtrl;
            else if (scancode == kScAlt) mod = kLeftAlt | kAlt;
            else if (scancode == kScShift) mod = kLeftShift;
        }
        if (pressed) flags_ |= mod;
        else flags_ = static_cast<std::uint16_t>(flags_ & ~mod);
        game_.key(scancode, extended, pressed, flags_, pressed ? ascii : 0);
    }

    void press(int control, const PadAction* a) {
        if (!a || a->scancode == 0) return;
        sent_[control] = a;
        if (a->modifier) key(a->modifier, false, true);
        key(a->scancode, a->extended, true, a->ascii);
    }

    // The key sent at the press is the one released, even if a menu opened meanwhile.
    void release(int control) {
        const PadAction* a = sent_[control];
        if (!a) return;
        key(a->scancode, a->extended, false);
        if (a->modifier) key(a->modifier, false, false);
        sent_[control] = nullptr;
    }

    // The circle pad's screen direction, as one of `sectors` sectors
    // counter-clockwise from east, or -1 near the centre. The `held` sector is
    // kept until the pad leaves it by a third of a sector more, so that a push
    // between two does not flicker; the pad has to go further out to start
    // than to keep one.
    static int direction(const circlePosition& pad, int sectors, int held) {
        const double len = std::hypot(static_cast<double>(pad.dx), static_cast<double>(pad.dy));
        if (len <= (held >= 0 ? 40.0 : 60.0)) return -1;
        const double width = 360.0 / sectors;
        const double angle = std::atan2(static_cast<double>(pad.dy), static_cast<double>(pad.dx)) * 180.0 / 3.14159265358979;
        int want = ((static_cast<int>(std::lround(angle / width)) % sectors) + sectors) % sectors;
        if (held >= 0) {
            double off = std::fmod(std::fabs(angle - held * width), 360.0);
            if (off > 180.0) off = 360.0 - off;
            if (off < width * 2.0 / 3.0) want = held;
        }
        return want;
    }

    // Whether the circle pad is pushed far enough to run (it reads about 150
    // at the rim). As in direction(), a run is kept further in than it starts.
    static bool far_out(const circlePosition& pad, bool running) {
        const double len = std::hypot(static_cast<double>(pad.dx), static_cast<double>(pad.dy));
        return len > (running ? 105.0 : 120.0);
    }

    // Running is the original's Shift held while moving (AvatarMover); the
    // key repeat carries the current shift state, so a walk becomes a run (and
    // back) at the next step without releasing the move key.
    void run(bool on) {
        if (on == running_) return;
        key(kScShift, false, on);
        running_ = on;
    }

    // In menus the circle pad is one arrow key, pressed once per push.
    void arrow(int dir) {
        if (dir == arrow_dir_) return;
        const PadAction* old = arrow_dir_ >= 0 ? kMenuArrows[static_cast<std::size_t>(arrow_dir_)] : nullptr;
        if (old) key(old->scancode, old->extended, false);
        if (dir >= 0) {
            const PadAction* a = kMenuArrows[static_cast<std::size_t>(dir)];
            key(a->scancode, a->extended, true, a->ascii);
        }
        arrow_dir_ = dir;
    }

    // The new move key goes down before the old one comes up, so that the
    // player does not stop between two directions.
    void move(int dir) {
        if (dir == move_dir_) return;
        if (dir >= 0) key(kMoveKeys[dir], false, true);
        if (move_dir_ >= 0) key(kMoveKeys[move_dir_], false, false);
        move_dir_ = dir;
    }

    Game& game_;
    std::array<bool, kControlCount> held_{};
    std::array<const PadAction*, kControlCount> sent_{};
    std::uint16_t flags_ = 0;
    int move_dir_ = -1;
    int arrow_dir_ = -1;
    bool running_ = false;
    bool aiming_ = false;
    double aim_deg_ = 0;
    bool select_down_ = false;
    bool select_held_ = false;  // the hold has set off the detpacs
    double select_since_ = 0;
    int side_ = -1;  // D-pad left (0) or right (1) held
    double side_since_ = 0;
    bool side_rolled_ = false;  // the hold has rolled
    const PadAction* pulsed_ = nullptr;
};

// The controls in menus, in the font of the movie subtitles (light, for a
// dark background).
// At most 13 lines, and the notice under them: the 15th would reach the frame
// times at the bottom.
constexpr std::array<const char*, 13> kHelp = {
    "Crusader: No Remorse (3DS port)",
    "Circle pad  move, far: run",
    "A fire  B jump  X select  Y use",
    "L kneel / stand  R aim (hold)",
    "D-pad L / R  step, hold: roll",
    "D-pad up energy  down medkit",
    "SELECT  pick up all,",
    "  hold: detonate",
    "START  menu",
    "Touch  pick weapon / item",
    "Menus: D-pad or circle pad,",
    "  A enter, B back / no, X yes,",
    "  Y weapons / ammo (shop)",
};
static_assert(kHelp.size() <= 13);
constexpr int kHelpFont = 4;

// The bottom screen: the equipment in play, the controls otherwise, and the
// frame times. Single-buffered, written only when what it shows changes.
class BottomScreen {
public:
    explicit BottomScreen(Game& game)
        : game_(game), panel_(game.gumps(), game.fonts(), game.xform()),
          surface_(InventoryPanel::kWidth, InventoryPanel::kHeight) {}

    const InventoryPanel::State& state() const { return state_; }
    // A line under the controls, shown with them.
    void set_notice(std::string notice) { notice_ = std::move(notice); }

    void update(const std::string& stats) {
        const InventoryPanel::State state =
            game_.mouse_in_play() ? InventoryPanel::read(game_.world(), game_.status_bar()) : InventoryPanel::State{};
        if (drawn_ && state == state_ && stats == stats_ && same_colours(game_.palette(), palette_)) return;
        state_ = state;
        stats_ = stats;
        palette_ = game_.palette();
        drawn_ = true;
        panel_.draw(surface_, game_.world(), state_, palette_);
        if (!state_.shown) {
            for (std::size_t i = 0; i < kHelp.size(); ++i) print(6, 6 + 15 * static_cast<int>(i), kHelp[i]);
            if (!notice_.empty()) print(6, 6 + 15 * static_cast<int>(kHelp.size()), notice_);
        }
        print(4, InventoryPanel::kHeight - 12, stats_);
        ctr::draw_to_bottom_screen(surface_, palette_);
    }

private:
    // The glyphs' colours are palette entries, black under some palettes:
    // the text is drawn in the light grey nearest in the current palette.
    void print(int x, int y, const std::string& text) {
        // (x, y) is the pen, as TextWriter::print takes it; glyphs reach above
        // and below it.
        line_.clear(kNoInk);
        TextWriter(game_.fonts(), kHelpFont).print(line_, 0, kLinePen, text);
        const std::uint8_t ink = InventoryPanel::nearest(palette_, {216, 216, 216});
        for (int r = 0; r < line_.height; ++r) {
            const int to = y - kLinePen + r;
            if (to < 0 || to >= surface_.height) continue;
            const std::uint8_t* src = line_.row(r);
            std::uint8_t* dst = surface_.row(to);
            for (int c = 0; c < line_.width && x + c < surface_.width; ++c) {
                if (src[c] != kNoInk) dst[x + c] = ink;
            }
        }
    }

    static constexpr std::uint8_t kNoInk = 0xFF;
    static constexpr int kLinePen = 12;

    // The palette, cycled entries aside: their colours change every few frames
    // and the panel is not redrawn for them (they would pulse anyway).
    static bool same_colours(const Palette& a, const Palette& b) {
        for (int i = 0; i < 256; ++i) {
            if (i >= InventoryPanel::kFirstCycled && i <= InventoryPanel::kLastCycled) continue;
            const Rgb &x = a.colors[i], &y = b.colors[i];
            if (x.r != y.r || x.g != y.g || x.b != y.b) return false;
        }
        return true;
    }

    Game& game_;
    Surface8 line_{InventoryPanel::kWidth, 2 * kLinePen};
    InventoryPanel panel_;
    Surface8 surface_;
    InventoryPanel::State state_;
    Palette palette_;
    std::string stats_;
    std::string notice_;
    bool drawn_ = false;
};

// A map's shapes are read from the card when it loads (Game's
// stream_shapes), about two seconds in which no frame is drawn: the top
// screen says so, in light grey on black, twice the help text's size. The
// next frame drawn replaces it.
void show_loading(const Game& game) {
    constexpr std::uint8_t kInk = 1, kNoInk = 0xFF;
    constexpr int kPen = 12, kScale = 2;
    const std::string text = tr("LOADING");
    TextWriter writer(game.fonts(), kHelpFont);
    Surface8 line(200, 2 * kPen, kNoInk);
    writer.print(line, 0, kPen, text);
    const int width = std::min(writer.measure(text).width, line.width);

    Surface8 screen = Surface8::half(800, 480);  // stored at the top screen's 400 x 240
    const int x0 = (screen.stored_width() - kScale * width) / 2;
    const int y0 = (screen.stored_height() - kScale * line.height) / 2;
    for (int r = 0; r < line.height; ++r) {
        for (int c = 0; c < width; ++c) {
            if (line.row(r)[c] == kNoInk) continue;
            for (int dy = 0; dy < kScale; ++dy) {
                std::fill_n(screen.row(y0 + kScale * r + dy) + x0 + kScale * c, kScale, kInk);
            }
        }
    }
    Palette palette;  // black
    palette.colors[kInk] = {216, 216, 216};
    ctr::draw_to_top_screen(screen, palette);
    // In stereoscopic 3D both eyes show it, flat.
    if (gfxIs3D()) {
        ctr::detail::draw_top_eye(GFX_RIGHT, screen.stored_width(), screen.stored_height(), palette,
                                  [&](int x, int y) { return screen.row(y)[x]; });
    }
    gfxFlushBuffers();
    gfxSwapBuffers();
    gspWaitForVBlank();
}

// Quick resume (docs/3ds/quick-resume.md): the game is saved for resuming
// when it stops running (the lid closed, the HOME Menu, which the POWER
// button opens too, or the end of the program) and the next start continues
// from there. Every APT hook runs on this thread, inside aptMainLoop, between
// two frames, and the system waits for it: the console sleeps only once
// ONSLEEP returned, the HOME Menu shows only once ONSUSPEND did. Back in the
// game (ONWAKEUP, ONRESTORE) the file is removed: it only ever holds the
// moment the game stopped, never one played past.
class QuickResume {
public:
    QuickResume(Game& game, std::filesystem::path path, std::filesystem::path log)
        : game_(game), path_(std::move(path)), log_(std::move(log)) {
        aptHook(&cookie_, on_apt, this);
    }
    ~QuickResume() { aptUnhook(&cookie_); }
    QuickResume(const QuickResume&) = delete;
    QuickResume& operator=(const QuickResume&) = delete;

    // Saved for resuming, unless the file already holds this moment (the
    // HOME Menu, then "close"). `why` goes to the log with the time taken.
    void save(const char* why) {
        if (saved_) return;
        saved_ = true;
        const double t = now_us();
        const char* kind = game_.resume_is_exact() ? "this moment" : "the last save";
        try {
            if (!game_.write_resume(path_)) kind = "nothing";
        } catch (const std::exception&) {
            kind = "failed";
        }
        // One line, read at the next start (resumed_line): what was saved
        // and how long it took.
        if (FILE* f = std::fopen(log_.c_str(), "w")) {
            std::fprintf(f, "%s: %s in %.0f ms", why, kind, (now_us() - t) / 1000.0);
            std::fclose(f);
        }
    }
    // Back in the game: the file is played past.
    void drop() {
        if (!saved_) return;
        saved_ = false;
        std::error_code error;
        std::filesystem::remove(path_, error);
    }

    // The line save() wrote when the resumed game stopped.
    static std::string resumed_line(const std::filesystem::path& log) {
        std::string line;
        if (FILE* f = std::fopen(log.c_str(), "r")) {
            char buffer[96] = {};
            if (std::fgets(buffer, sizeof buffer, f)) line = buffer;
            std::fclose(f);
        }
        return line;
    }

private:
    static void on_apt(APT_HookType hook, void* param) {
        auto* self = static_cast<QuickResume*>(param);
        switch (hook) {
        case APTHOOK_ONSLEEP: self->save("lid"); break;
        case APTHOOK_ONSUSPEND: self->save("HOME"); break;
        case APTHOOK_ONWAKEUP:
        case APTHOOK_ONRESTORE: self->drop(); break;
        default: break;  // ONEXIT comes after main returns: the end of the loop saves
        }
    }

    Game& game_;
    std::filesystem::path path_, log_;
    aptHookCookie cookie_{};
    bool saved_ = false;  // the file holds the game as it is now
};

void wait_for_start();

// A thread that ends at once, made on the second core at `priority`: the
// system's answer (0 when it runs there), for the notice when the picture
// worker cannot start.
alignas(8) std::uint8_t g_probe_stack[4096];
void probe_entry(void*) { svcExitThread(); }
Result probe_core1_thread(s32 priority) {
    Handle thread = 0;
    const Result rc = svcCreateThread(&thread, probe_entry, 0, reinterpret_cast<u32*>(g_probe_stack + sizeof g_probe_stack),
                                      priority, 1);
    if (R_SUCCEEDED(rc)) {
        svcWaitSynchronization(thread, U64_MAX);
        svcCloseHandle(thread);
    }
    return rc;
}

struct BenchOver {};  // thrown past the game's loop once the bench is done

// L held at start-up: the map-change bench. Each map's shapes (Game::map_shapes)
// are read with nothing held, once with each number of reader threads (the
// order turned from map to map), and the times printed on the bottom screen.
void bench_map_loads(Game& game, const std::filesystem::path& data) {
    consoleInit(GFX_BOTTOM, nullptr);
    constexpr int kMaps[] = {1, 3, 5, 7, 9, 13, 15, 19};
    // r0..r2: ShapeCache::load with 0 to 2 reader threads; f: the same
    // requests (FlexFile::plan) through an unbuffered C file, read only,
    // as the probe read (docs/3ds/baseline.md).
    constexpr int kReaders[] = {0, 1, 2, -1};
    constexpr int kWays = 4;
    std::printf("Map loads, ms\n map   KiB reqs    r0    r1    r2     f\n");
    FlexFile index = FlexFile::open(data / "STATIC/SHAPES.FLX");
    std::vector<std::uint8_t> block;
    double total[kWays] = {}, parse[kWays] = {}, wait[kWays] = {};
    ShapeCache& shapes = game.shapes();
    for (std::size_t m = 0; m < std::size(kMaps); ++m) {
        const std::vector<std::uint16_t> wanted = game.map_shapes(kMaps[m]);
        double ms[kWays] = {};
        std::size_t kib = 0, requests = 0;
        for (int k = 0; k < kWays; ++k) {
            const int way = (k + static_cast<int>(m)) % kWays;
            if (kReaders[way] < 0) {
                const double t0 = now_us();
                std::vector<std::size_t> entries(wanted.begin(), wanted.end());
                std::FILE* in = std::fopen((data / "STATIC/SHAPES.FLX").c_str(), "rb");
                if (in) {
                    std::setvbuf(in, nullptr, _IONBF, 0);
                    for (const FlexFile::Span& span : index.plan(entries)) {
                        block.resize(span.size);
                        std::fseek(in, static_cast<long>(span.offset), SEEK_SET);
                        if (std::fread(block.data(), 1, block.size(), in) != block.size()) break;
                    }
                    std::fclose(in);
                }
                ms[way] = (now_us() - t0) / 1000;
                total[way] += ms[way];
                continue;
            }
            shapes.keep_only({});
            shapes.set_threaded_reads(kReaders[way], shape_reader_setup);
            shapes.load(wanted);
            const ShapeCache::LoadStats& l = shapes.last_load();
            ms[way] = l.total_us / 1000;
            total[way] += l.total_us / 1000;
            parse[way] += l.parse_us / 1000;
            wait[way] += l.wait_us / 1000;
            if (kReaders[way] == 0) kib = l.bytes / 1024, requests = l.requests;
        }
        std::printf("%4d %5zu %4zu %5.0f %5.0f %5.0f %5.0f\n", kMaps[m], kib, requests, ms[0], ms[1], ms[2], ms[3]);
    }
    std::printf("total          %5.0f %5.0f %5.0f %5.0f\n", total[0], total[1], total[2], total[3]);
    std::printf("parse          %5.0f %5.0f %5.0f %5.0f\n", parse[0], parse[1], parse[2], parse[3]);
    std::printf("wait           %5.0f %5.0f %5.0f %5.0f\n", wait[0], wait[1], wait[2], wait[3]);
    std::printf("reader core %d\n", g_reader_core.load());
    shapes.keep_only({});
    shapes.set_threaded_reads(0);
    wait_for_start();
}

void wait_for_start() {
    std::printf("\nPress START to exit.\n");
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) break;
        gspWaitForVBlank();
    }
}

}  // namespace

int main() {
    gfxInitDefault();
    // The top screen's picture through the GPU; without citro3d or its
    // memory, the CPU converts it as before.
    ctr::TopScreenGpu gpu;
    g_citro3d_counts = gpu.init();
    if (!g_citro3d_counts) gspSetEventCallback(GSPGPU_EVENT_VBlank0, count_vblank, nullptr, false);
    // New 3DS: 804 MHz and the L2 cache. The CIA asks for both in its
    // exheader (app.rsf); a .3dsx started from the Homebrew Launcher gets
    // them only from this call. A classic 3DS ignores it.
    osSetSpeedupEnable(true);
    gfxSetDoubleBuffering(GFX_BOTTOM, false);

    namespace fs = std::filesystem;
    const bool romfs = R_SUCCEEDED(romfsInit());
    std::error_code error;
    const fs::path data =
        romfs && fs::is_directory("romfs:/data", error) ? fs::path("romfs:/data") : fs::path(kRoot) / "data";
    fs::create_directories(fs::path(kRoot) / "SAVEGAME", error);

    svcGetThreadPriority(&g_main_priority, CUR_THREAD_HANDLE);
    hidScanInput();
    const bool bench = (hidKeysHeld() & KEY_L) != 0;

    try {
        // SHAPES.FLX (40 MiB) does not fit beside the rest: read per map.
        Game game(data, fs::path(kRoot) / "SAVEGAME", {}, true);
        game.set_profile_clock(now_us);
        if (bench) {
            bench_map_loads(game, data);
            throw BenchOver{};
        }
        game.set_threaded_shape_reads(kShapeReaders, shape_reader_setup);
        game.set_config_file(fs::path(kRoot) / "CRUSADER.CFG");
        // Cutscenes fill the top screen's width, the top and bottom cut off.
        game.set_movies_fill_screen(true);
        // Writing a save to the SD card takes about 150 ms: the autosave's is
        // written on a thread so play does not stop for it.
        game.set_background_saves(true);
        // The camera follows the player smoothly instead of jumping when he
        // nears the edge of the view, and the circle pad moves in screen
        // directions (keypad keys, AvatarMover's directional mode).
        game.config().follow_player = true;
        game.config().directional_move = true;
        game.config().draw_on_aim = true;  // R draws the weapon to aim
        // No 3D lighting: its picture is only shaded on a PC's GPU, so here
        // it would capture each frame for nothing (a config without the
        // enhancements' keys turns it on, GameConfig::set_fresh_install_defaults).
        game.config().lighting = false;
        // No toggle run (the fresh install's defaults turn it on): the circle
        // pad holds Shift exactly while pushed far out (Controls::run), and a
        // toggle would flip running at each push instead.
        game.config().toggle_run = false;
        // No voxel Silencer (the 3DS does not make its model) nor analogue
        // movement (the circle pad moves in screen directions, above): both
        // off whatever the config says, and not offered in the enhancements.
        game.config().voxel_silencer = false;
        game.config().analogue_movement = false;
        EnhancementsScreen::set_voxel_options(false);
        game.set_hold_to_aim(true);        // only R aims: a stopped run does not
        game.set_menu_quit_shown(false);   // HOME closes the game; before the start-up menu
        // A game stopped by the lid, the HOME Menu or the end of the program
        // continues where it was, without the movies and menus
        // (QuickResume); else the start-up.
        const fs::path resume_file = fs::path(kRoot) / "SAVEGAME" / "RESUME";
        const fs::path resume_log = fs::path(kRoot) / "resume.txt";
        const bool resume_found = fs::exists(resume_file, error);
        if (!resume_found) game.start_up();
        game.set_cursor_drawn(false);  // no pointer: menus are played with keys
        game.set_status_bar_drawn(false);  // the bottom screen shows it
        game.set_overlay_zoom(true);  // computers, keypads, dialogs and the save screens at full size, readable
        // No keyboard: choosing a save slot proposes the date and time as its
        // name, which A gives (B leaves the slot as it was).
        game.set_auto_save_names(true);
        // Six save slots (and the autosave): the load and save screens then
        // fit the top screen at full size, with no scrolling.
        game.set_save_slots(6);
        // The top screen's palette expansion on the second core, in the
        // sound's thread there when it has one (the only thread a classic 3DS
        // lets the game have on that core): declared first, so that it
        // outlives that thread.
        ctr::PictureWorker worker;
        // Destroyed before the game: its thread reads the game's mixer.
        std::unique_ptr<ctr::Audio> audio;
        if (game.audio()) {
            audio = std::make_unique<ctr::Audio>(game.audio()->mixer);
            game.set_audio_device(audio->ok());
        }
        Controls controls(game);
        BottomScreen bottom(game);
        game.set_loading_notice([&game] { show_loading(game); });
        if (audio && !audio->dsp_ok()) bottom.set_notice("No sound: run DSP1 once");
        // The palette expansion on the second core, below the sound's thread
        // there. Its share of that core is the sound's, asked for here when
        // the sound did not.
        Result core1_limit = 0;
        if (gpu.ok()) {
            if (audio && audio->on_core1()) {
                worker.attach([](void* a) { static_cast<ctr::Audio*>(a)->wake(); }, audio.get());
                audio->set_side_work(&ctr::PictureWorker::step_of, &worker);
            } else if (R_SUCCEEDED(core1_limit = APT_SetAppCpuTimeLimit(kCore1Percent))) {
                worker.start(std::min<s32>(0x3F, g_main_priority + 1));
            }
        }
        if (!worker.running()) {
            // Shown under the help, in menus: why the second core is not used,
            // with the system's answer to a thread made there.
            char why[64];
            std::snprintf(why, sizeof why, "C1 g%d l%08lX s%d t%08lX", gpu.ok() ? 1 : 0,
                          static_cast<unsigned long>(core1_limit), audio && audio->on_core1() ? 1 : 0,
                          static_cast<unsigned long>(probe_core1_thread(g_main_priority + 1)));
            bottom.set_notice(why);
        }
        int picture_mode = worker.running() ? kPictureCore1 : kPictureCore0;
        bool picture_pending = false;  // the worker holds the last frame's picture, to show in this one
        std::string stats;
        // For the first seconds after a resume, the stats line says how the
        // game was saved when it stopped (QuickResume::save).
        std::string resumed;
        if (resume_found) {
            try {
                game.load_resume(resume_file);
                resumed = "resumed, " + QuickResume::resumed_line(resume_log);
            } catch (const std::exception& e) {
                // Damaged or unreadable (load_resume removed it): the start-up.
                game.start_up();
                resumed = std::string("resume failed: ") + e.what();
            }
            stats = resumed.substr(0, 52);
        }
        QuickResume quick_resume(game, resume_file, resume_log);
        int resumed_seconds = resumed.empty() ? 0 : 10;
        Surface8 screen = Surface8::half(800, 480);
        // Stereoscopic 3D, on while the 3D slider is up only, so 2D costs
        // nothing: the depth of each pixel is written as the scene is drawn,
        // and the right eye is made from the picture and its depth.
        std::vector<std::uint8_t> depth, right_eye;

        u32 last_frame = vblanks(), last_swap = last_frame;
        double fps_since = now_us();
        int frames = 0;
        double update_us = 0, render_us = 0, present_us = 0, slowest_us = 0, expand_us = 0;
        int expanded = 0;
        bool gpu_stall_shown = false;
        // The last map change: its frame's update and its shapes' reading,
        // shown instead of the frame times for a while.
        std::size_t map_loads_seen = 0;
        std::string map_line;
        double map_line_until = 0;
        while (aptMainLoop()) {
            hidScanInput();
            const double t = now_us();
            const u32 vblank = vblanks();
            const u32 played = std::min(vblank - last_frame, kMaxRefreshesPlayed);
            last_frame = vblank;
            const double frame_us = played * kRefreshUs;
            controls.update();
            controls.touch(bottom.state());
            if (hidKeysDown() & KEY_TOUCH) {
                touchPosition touch;
                hidTouchRead(&touch);
                if (touch.py >= kModeTapTop && worker.running()) {
                    picture_mode = (picture_mode + 1) % kPictureModes;
                }
            }
            game.update(static_cast<std::uint32_t>(frame_us));
            const double t_updated = now_us();
            if (game.quit_requested()) break;
            const Game::MapLoad& map_load = game.last_map_load();
            if (map_load.count != map_loads_seen) {
                map_loads_seen = map_load.count;
                if (map_load.read.shapes > 0) {
                    char line[128];
                    std::snprintf(line, sizeof line, "map%d %.2fs r%.2f p%.2f w%.2f %zuK n%zu c%d", map_load.map,
                                  (t_updated - t) / 1e6, map_load.read.total_us / 1e6, map_load.read.parse_us / 1e6,
                                  map_load.read.wait_us / 1e6, map_load.read.bytes / 1024, map_load.read.requests,
                                  g_reader_core.load());
                    map_line = line;
                    map_line_until = t_updated + 20e6;
                }
            }
            // A long update (a map change) leaves the picture held by the
            // worker stale: this frame's is shown instead.
            const bool long_update = t_updated - t > 100'000;
            const float slider = osGet3DSliderState();
            if ((slider > 0) != screen.has_depth()) {
                if (slider > 0) screen.attach_depth(depth);
                else screen.detach_depth();
                gfxSet3D(slider > 0);
            }
            game.render(screen);
            const double t_rendered = now_us();
            // The picture: the left eye, and the right made from it in 3D,
            // through the GPU; by the CPU (top_screen.hpp) only without
            // citro3d or after the GPU stalled (docs/3ds/display.md).
            // On the second core (PictureWorker), in 2D only, each frame shows
            // the last frame's picture, expanded there meanwhile.
            const bool cpu_picture = !gpu.ok();
            const bool on_core1 = !cpu_picture && picture_mode != kPictureCore0 && slider == 0;
            const Palette& palette = game.palette();
            const int w = screen.stored_width(), h = screen.stored_height();
            const auto rows = [&](int y) { return screen.row(y); };
            worker.wait();  // it writes the GPU's picture
            if (picture_pending) {
                expand_us += worker.last_us();
                ++expanded;
            }
            if (cpu_picture) ctr::draw_to_top_screen(screen, palette);
            else if (on_core1 && picture_pending && !long_update) gpu.show(GFX_LEFT, w, h);
            else gpu.draw(GFX_LEFT, w, h, 1, palette, rows);
            picture_pending = false;
            if (slider > 0) {
                // The shift is made on the CPU either way; only the right eye's
                // conversion goes through the GPU.
                ctr::make_right_eye(screen, slider, right_eye);
                if (cpu_picture) {
                    ctr::detail::draw_top_eye(GFX_RIGHT, w, h, palette,
                                              [&](int x, int y) { return right_eye[std::size_t(y) * w + x]; });
                } else {
                    gpu.draw(GFX_RIGHT, w, h, 1, palette,
                             [&](int y) { return right_eye.data() + std::size_t(y) * w; });
                }
            }
            bottom.update(stats);
            if (cpu_picture) {
                gfxFlushBuffers();
            } else {
                // The GPU wrote the top screen: only the bottom one was written
                // through the CPU's cache.
                gpu.finish();
                GSPGPU_FlushDataCache(gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, nullptr, nullptr), 320 * 240 * 3);
                // The GPU is done with its picture: this frame's goes to the
                // worker, for the next frame.
                if (on_core1 && gpu.ok()) {
                    worker.submit(gpu.picture(), w, h, palette, rows);
                    picture_pending = true;
                }
            }
            if (gpu.stalled() && !gpu_stall_shown) {
                // The GPU never finished this frame's picture: CPU from now on.
                bottom.set_notice("Top screen: GPU stalled, CPU used");
                gpu_stall_shown = true;
            }
            const double t_presented = now_us();
            // A swap shows at the refresh after it is asked for. The previous
            // one was asked for at refresh `last_swap` and shown at the next:
            // asking from refresh last_swap + 2 on keeps it up for two.
            while (vblanks() - last_swap < kRefreshesPerFrame) gspWaitForVBlank();
            gfxSwapBuffers();
            last_swap = vblanks();
            // The buffer just shown is drawn into next: wait until it is off screen.
            gspWaitForVBlank();
            update_us += t_updated - t;
            render_us += t_rendered - t_updated;
            present_us += t_presented - t_rendered;
            slowest_us = std::max(slowest_us, frame_us);
            ++frames;
            // Once a second: the frame rate and the average time of each part
            // (without the wait for the screen): update, render (draw), the
            // pictures (both screens, p), the expansion on the second core
            // (e, from its start to its end) and where it is made (m0: the
            // game's core, m1: the second). After a map
            // change, its times instead (map_line). Short labels: the line
            // must fit 320 pixels.
            if (t - fps_since >= 1'000'000.0) {
                const auto ms = [](double us, int n) { return n ? us / n / 1000.0 : 0.0; };
                char line[128];
                const Game::Profile& pr = game.profile();
                std::snprintf(line, sizeof line, "%.1f u%.1f d%.1f p%.1f e%.1f m%d L%.1f D%.1f",
                              frames * 1'000'000.0 / (t - fps_since), ms(update_us, frames), ms(render_us, frames),
                              ms(present_us, frames), ms(expand_us, expanded), picture_mode, ms(pr.list_us, frames),
                              ms(pr.draw_us, frames));
                game.reset_profile();
                stats = resumed_seconds > 0 ? resumed.substr(0, 52) : t < map_line_until ? map_line : std::string(line);
                if (resumed_seconds > 0) --resumed_seconds;
                frames = expanded = 0;
                fps_since = t;
                update_us = render_us = present_us = slowest_us = expand_us = 0;
            }
        }
        // Closed from the HOME Menu (already saved there), or the program's
        // own end.
        quick_resume.save("exit");
    } catch (const BenchOver&) {
    } catch (const std::exception& e) {
        consoleInit(GFX_BOTTOM, nullptr);
        std::printf("\nerror: %s\n", e.what());
        wait_for_start();
    }

    if (romfs) romfsExit();
    gpu.fini();
    gfxExit();
    return 0;
}
