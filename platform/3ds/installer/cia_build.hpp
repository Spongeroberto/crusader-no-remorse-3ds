#pragma once
// The CIA for the player's own console, built from their copy of the game:
// the same CIA as platform/3ds/cmake/cia.cmake's personal one (the game data
// in RomFS as romfs:/data), without devkitPro or CMake. The parts that do not
// come from the game (the console executable, the icon, the banner, makerom's
// settings and makerom itself) ship with the installer in its "3ds-files"
// folder (crusader_installer_files in cia.cmake).

#include "core/data_info.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <string>

namespace crusader::installer {

// Where the game data is read from: a CD image when there is one, else an
// install folder. A GOG install has both, and only its CD image (GAME.GOG)
// holds the version the port plays: the folder next to it holds part of the
// game (no movies), patched to 1.21 (other scripts, maps and damage tables).
// Steam and the EA App keep theirs in data/Game/GAME.BIN.
struct GameSource {
    std::filesystem::path folder;  // with STATIC/ in it; empty when the CD image is used
    std::filesystem::path iso;     // a CD image (.iso, .bin/.cue, GAME.GOG); empty when none
    DataInfo info;                 // from its CRUSADER.EXE
    bool movies = false;           // the cutscenes (FLICS) are there
    std::uint64_t movie_bytes = 0;
    std::string problem;           // why nothing usable was found, when !ok()

    bool ok() const { return problem.empty(); }
    // One of the versions the port plays (README.md): French 1.08, US 1.23,
    // English 1.01, German 1.07.
    bool supported() const;
    // "English 1.01, from the CD image, with the cutscenes", for the window.
    std::string describe() const;
};

// The game at `picked`: an install folder, a CD image, or a folder holding
// either one level down (the folder the player picked one too high).
GameSource find_game(const std::filesystem::path& picked);

// Folders where stores install the game (GOG, GOG Galaxy, Heroic, Steam),
// the first that has it; empty when none does.
std::filesystem::path find_installed_game();

// The installer's "3ds-files" folder: the files of the CIA that do not come
// from the game.
struct CiaFiles {
    std::filesystem::path dir;
    std::map<std::string, std::string> settings;  // cia.txt: TITLE, PRODUCT_CODE, UNIQUE_ID, SYSTEM_MODE

    std::filesystem::path makerom() const;
    // Empty when all is there, else what is missing.
    std::string missing() const;
};
CiaFiles load_cia_files(const std::filesystem::path& dir);

struct BuildOptions {
    GameSource source;
    bool movies = true;
    CiaFiles files;
    std::filesystem::path work;    // a folder for the staged data, removed after
    std::filesystem::path output;  // the .cia written
};

// `step` names what is being done, `fraction` the whole build's progress
// (0 to 1). Throws std::runtime_error on failure, or when `cancel` was set.
using BuildProgress = std::function<void(const std::string& step, double fraction)>;
void build_cia(const BuildOptions& options, const BuildProgress& progress, const std::atomic<bool>* cancel = nullptr);

}  // namespace crusader::installer
