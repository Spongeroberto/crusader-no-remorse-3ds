// Quick resume (Game::write_resume, Game::load_resume; docs/3ds/quick-resume.md):
// the game saved at any moment and loaded back. In play, under the in-game
// menu, a keypad's or a computer's screen it is this moment's game, which
// loads back in play at the same place, the screen closed (the keypad usable
// again); during a movie or with a robot taken over it is the last save
// written or loaded; with no game, nothing. The resume file is removed when
// loaded, even when it cannot be.
// Needs the original data (data/, not in the repository) but no saved games:
// runs locally only.
// Usage: resume_tests <data_dir>   (skips with exit code 0 when data is absent)

#include "core/flex.hpp"
#include "engine/world/inventory.hpp"
#include "engine/world/world.hpp"
#include "game/game.hpp"

#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>

using namespace crusader;

namespace {

int failures = 0;
constexpr std::uint32_t kFrameUs = 1'000'000 / 60;

void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

void frames(Game& game, int n) {
    for (int i = 0; i < n; ++i) game.update(kFrameUs);
}

void press(Game& game, std::uint8_t scancode, std::uint8_t ascii) {
    game.key(scancode, false, true, 0, ascii);
    game.update(kFrameUs);
    game.key(scancode, false, false, 0);
    game.update(kFrameUs);
}

// A new game, its movies skipped (Escape held one frame), until the player
// may act in the first mission's map.
void to_play(Game& game) {
    game.new_game(0);
    for (int i = 0; i < 3600 && !(game.mouse_in_play() && game.world().current_map() > 0); ++i) {
        if (i % 30 == 15) game.key(0x01, false, true, 0, 0x1B);
        if (i % 30 == 16) game.key(0x01, false, false, 0);
        game.update(kFrameUs);
    }
    frames(game, 120);
}

struct Spot {
    int map = -1;
    int x = 0, y = 0, z = 0;
    bool operator==(const Spot&) const = default;
};

Spot spot(Game& game) {
    const Item* p = game.world().get(1);
    if (!p) return {};
    return {game.world().current_map(), p->x, p->y, p->z};
}

// The first item on the map, not held, whose usecode class `want` accepts.
ObjId find_item(Game& game, const std::function<bool(const std::string&)>& want) {
    const UsecodeFile& usecode = game.machine().usecode();
    ObjId found = 0;
    game.world().for_each([&](const Item& i) {
        if (found || i.parent || !usecode.has_class(i.shape)) return;
        if (want(usecode.class_name(i.shape))) found = i.id;
    });
    return found;
}

// Used until a screen opens over the game (at most 2 s).
bool opens_screen(Game& game, ObjId item) {
    use_item(game.world(), item);
    for (int f = 0; f < 120 && game.mouse_in_play() && !game.movie(); ++f) game.update(kFrameUs);
    return !game.mouse_in_play() && !game.movie();
}

// Saved for resuming in `game`, loaded in a new game: the same place, in
// play, the file gone.
void round_trip(const std::filesystem::path& data, const std::filesystem::path& saves, Game& game,
                const char* what, const std::function<void(Game&)>& after = {}) {
    const auto resume = saves / "RESUME";
    std::printf("resume: %s\n", what);
    check(game.resume_is_exact(), "the moment itself is saved");
    check(game.write_resume(resume), "the resume file is written");
    check(!std::filesystem::exists(saves / "RESUME.tmp"), "no temporary file left");
    Game again(data, saves);
    again.load_resume(resume);
    check(!std::filesystem::exists(resume), "the resume file is removed once loaded");
    frames(again, 30);
    check(again.mouse_in_play(), "in play once resumed");
    check(spot(again) == spot(game), "at the same place");
    check(again.machine().faults().empty(), "no usecode fault");
    if (after) after(again);
}

void run(const std::filesystem::path& data) {
    const auto saves = std::filesystem::temp_directory_path() / "crusader-resume";
    const auto resume = saves / "RESUME";
    std::filesystem::remove_all(saves);
    std::filesystem::create_directories(saves);

    // No game (the start-up movies and menu): nothing to resume, and an
    // older resume file is removed, not left to come back.
    {
        Game game(data, saves);
        game.start_up();
        frames(game, 10);
        std::ofstream(resume) << "older";
        check(!game.resume_is_exact(), "no game: not exact");
        check(!game.write_resume(resume), "no game: nothing written");
        check(!std::filesystem::exists(resume), "no game: an older resume file removed");
    }

    Game game(data, saves);
    to_play(game);
    check(game.mouse_in_play() && game.world().current_map() > 0, "in play");

    round_trip(data, saves, game, "in play");

    // Under the in-game menu (Escape): closed by the load.
    press(game, 0x01, 0x1B);
    check(!game.mouse_in_play(), "the menu is open");
    round_trip(data, saves, game, "under the in-game menu");
    press(game, 0x01, 0x1B);
    check(game.mouse_in_play(), "the menu is closed");

    // A keypad's screen: its KEYPAD script is dropped by the load, the
    // keypad freed and usable again.
    if (const ObjId keypad = find_item(game, [](const std::string& c) { return c.rfind("KEYPAD", 0) == 0; })) {
        check(opens_screen(game, keypad), "the keypad's screen opens");
        round_trip(data, saves, game, "on a keypad's screen", [&](Game& again) {
            check(!(again.world().get(keypad)->flags & 0x1000), "the keypad is not left busy");
            check(opens_screen(again, keypad), "the keypad's screen opens again");
        });
        press(game, 0x01, 0x1B);
        frames(game, 30);
    } else {
        std::printf("resume: no keypad on map %d, not checked\n", game.world().current_map());
    }

    // A computer's screen (as its intrinsic opens it; map 1's terminals
    // open none from where the player stands): closed by the load.
    game.read_computer("RESUME TEST");
    frames(game, 5);
    check(!game.mouse_in_play() && !game.movie(), "the computer's screen is open");
    round_trip(data, saves, game, "on a computer's screen");
    while (!game.mouse_in_play()) press(game, 0x01, 0x1B);

    // A robot taken over from a camera monitor (controlled_npc), which a
    // load would give back to the player: not this moment.
    game.world().state.controlled_npc = 2;
    check(!game.resume_is_exact(), "a robot taken over: not exact");
    game.world().state.controlled_npc = 1;

    // A movie: the script that plays it would be lost, so the resume is the
    // last save; loaded, it says so.
    check(game.mouse_in_play(), "back in play");
    game.save_game(5);
    const Spot saved = spot(game);
    frames(game, 60);
    game.play_movie("T01", MovieKind::kCutscene);
    frames(game, 5);
    check(game.movie() != nullptr, "the movie plays");
    check(!game.resume_is_exact(), "a movie: not exact");
    check(game.resume_state() == read_file(saves / "SAVEGAME.5"), "a movie: the last save");
    check(game.write_resume(resume), "a movie: the last save written");
    {
        Game again(data, saves);
        again.load_resume(resume);
        frames(again, 30);
        check(spot(again) == saved, "a movie: resumed where the last save was");
        check(!std::filesystem::exists(resume), "a movie: the resume file is removed once loaded");
    }

    // A damaged resume file is removed too, and the game is left as it was.
    std::ofstream(resume) << "damaged";
    {
        Game again(data, saves);
        bool threw = false;
        try {
            again.load_resume(resume);
        } catch (const std::exception&) {
            threw = true;
        }
        check(threw, "a damaged resume file is refused");
        check(!std::filesystem::exists(resume), "a damaged resume file is removed");
    }
    std::filesystem::remove_all(saves);
}

}  // namespace

int main(int argc, char** argv) {
    const std::filesystem::path data = argc > 1 ? argv[1] : "data";
    if (!std::filesystem::exists(data / "STATIC/SHAPES.FLX")) {
        std::printf("resume_tests: no game data at %s, skipped\n", data.string().c_str());
        return 0;
    }
    try {
        run(data);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        ++failures;
    }
    std::printf(failures ? "%d failure(s)\n" : "all checks passed\n", failures);
    return failures ? 1 : 0;
}
