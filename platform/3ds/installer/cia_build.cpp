#include "cia_build.hpp"

#include "core/flex.hpp"
#include "core/iso_image.hpp"
#include "core/shape_reach.hpp"
#include "run_process.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <random>
#include <stdexcept>
#include <vector>

namespace fs = std::filesystem;

namespace crusader::installer {

namespace {

std::string upper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

// What the console needs from the game, at the data folder's top level. The
// rest (DOS programs, the CD's demo browser, saved games, DOSBox) stays out.
bool kept(const std::string& top, bool movies) {
    const std::string name = upper(top);
    return name == "STATIC" || name == "USECODE" || name == "SOUND" || name == "CRUSADER.EXE" ||
           (movies && name == "FLICS");
}

std::string top_of(const std::string& relative) { return relative.substr(0, relative.find('/')); }

// The entry of `dir` named `name` in any case, empty when there is none.
fs::path child(const fs::path& dir, const std::string& name) {
    std::error_code error;
    for (const auto& entry : fs::directory_iterator(dir, error)) {
        if (upper(entry.path().filename().string()) == upper(name)) return entry.path();
    }
    return {};
}

// The files under `folder` the CIA takes, as '/' separated paths relative to it.
std::vector<std::pair<fs::path, std::string>> folder_files(const fs::path& folder, bool movies) {
    std::vector<std::pair<fs::path, std::string>> files;
    std::error_code error;
    for (const auto& top : fs::directory_iterator(folder, error)) {
        const std::string name = top.path().filename().string();
        if (!kept(name, movies)) continue;
        if (top.is_regular_file(error)) {
            files.emplace_back(top.path(), name);
            continue;
        }
        for (const auto& entry : fs::recursive_directory_iterator(top.path(), error)) {
            if (!entry.is_regular_file(error)) continue;
            files.emplace_back(entry.path(), fs::relative(entry.path(), folder).generic_string());
        }
    }
    return files;
}

fs::path unique_temp_dir(const std::string& prefix) {
    std::random_device random;
    return fs::temp_directory_path() / (prefix + std::to_string(random()));
}

// The version and language of the CD image's data, from the two files
// detect_data_info reads.
DataInfo iso_info(const IsoImage& iso) {
    const fs::path dir = unique_temp_dir("crusader-3ds-detect-");
    DataInfo info;
    try {
        for (const char* name : {"CRUSADER.EXE", "USECODE/UNKCOFF.DAT"}) {
            if (const IsoImage::Entry* e = iso.find(name)) {
                const fs::path target = dir / name;
                fs::create_directories(target.parent_path());
                const auto bytes = iso.read_file(*e);
                std::ofstream(target, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()),
                                                              static_cast<std::streamsize>(bytes.size()));
            }
        }
        info = detect_data_info(dir);
    } catch (const std::exception&) {
    }
    std::error_code error;
    fs::remove_all(dir, error);
    return info;
}

// The CD image of a Steam or EA App install: data/Game/GAME.BIN, beside an
// install folder that lacks part of the game (README.md, "Digital versions").
fs::path store_iso(const fs::path& dir) {
    const fs::path data = child(dir, "data");
    const fs::path game = data.empty() ? fs::path() : child(data, "Game");
    return game.empty() ? fs::path() : find_iso(game);
}

// The game directly in `path` (a folder or a CD image), without looking deeper
// than a store's own layout.
std::optional<GameSource> look_at(const fs::path& path) {
    std::error_code error;
    GameSource s;
    fs::path folder;
    if (fs::is_regular_file(path, error)) {
        if (!is_disc_image(path)) return std::nullopt;
        s.iso = path;
    } else if (fs::is_directory(path, error)) {
        if (!child(path, "STATIC").empty()) folder = path;
        s.iso = find_iso(path);
        if (s.iso.empty()) s.iso = store_iso(path);
    }
    if (folder.empty() && s.iso.empty()) return std::nullopt;

    if (!s.iso.empty()) {
        try {
            const IsoImage iso = IsoImage::open(s.iso);
            if (!iso.find("STATIC/SHAPES.FLX")) {
                s.problem = "This CD image does not hold Crusader: No Remorse.";
                return s;
            }
            s.info = iso_info(iso);
            for (const IsoImage::Entry& e : iso.files()) {
                if (upper(top_of(e.path)) == "FLICS" && e.path.find('/') != std::string::npos) s.movie_bytes += e.size;
            }
            s.movies = s.movie_bytes > 0;
            return s;
        } catch (const std::exception& e) {
            if (folder.empty()) {
                s.problem = std::string("Cannot read the CD image: ") + e.what();
                return s;
            }
            s.iso.clear();  // the folder alone may still do
        }
    }
    s.folder = folder;
    if (child(child(folder, "STATIC"), "SHAPES.FLX").empty()) {
        s.problem = "This install is incomplete: the rest of the game is on its CD image, which is not in this folder.";
        return s;
    }
    s.info = detect_data_info(folder);
    if (const fs::path flics = child(folder, "FLICS"); !flics.empty()) {
        for (const auto& entry : fs::recursive_directory_iterator(flics, error)) {
            if (entry.is_regular_file(error)) s.movie_bytes += entry.file_size(error);
        }
    }
    s.movies = s.movie_bytes > 0;
    return s;
}

std::string language_name(const DataInfo& info) {
    if (info.language == "US") return "English";
    if (info.language == "FR") return "French";
    if (info.language == "DE") return "German";
    return "Unknown version";
}

void check_cancel(const std::atomic<bool>* cancel) {
    if (cancel && cancel->load()) throw std::runtime_error("Cancelled.");
}

}  // namespace

bool GameSource::supported() const {
    const std::string& v = info.version;
    return (info.language == "FR" && v == "1.08") || (info.language == "US" && (v == "1.23" || v == "1.01")) ||
           (info.language == "DE" && v == "1.07");
}

std::string GameSource::describe() const {
    std::string text = language_name(info);
    if (!info.version.empty()) text += " " + info.version;
    text += !iso.empty() ? ", from the CD image" : ", from the install folder";
    text += movies ? ", with the cutscenes" : ", without the cutscenes";
    return text;
}

GameSource find_game(const fs::path& picked) {
    if (picked.empty()) {
        GameSource s;
        s.problem = "Pick the folder where Crusader: No Remorse is installed.";
        return s;
    }
    if (auto s = look_at(picked)) return *s;
    // One level down: the folder of the store's games, or of the game's versions.
    std::error_code error;
    for (const auto& entry : fs::directory_iterator(picked, error)) {
        if (!entry.is_directory(error)) continue;
        if (auto s = look_at(entry.path()); s && s->ok()) return *s;
    }
    GameSource s;
    s.problem = "No game here: pick the folder where Crusader: No Remorse is installed, or its CD image "
                "(GAME.GOG in the GOG release).";
    return s;
}

fs::path find_installed_game() {
    std::vector<fs::path> candidates;
    const char* name = "Crusader No Remorse";
#ifdef _WIN32
    std::vector<fs::path> roots;
    for (const char* var : {"ProgramFiles(x86)", "ProgramFiles"}) {
        if (const char* v = std::getenv(var)) roots.emplace_back(v);
    }
    const char* drive = std::getenv("SystemDrive");
    const fs::path system_drive = fs::path(drive ? drive : "C:") / "";
    candidates.push_back(system_drive / "GOG Games" / name);
    for (const fs::path& root : roots) {
        candidates.push_back(root / "GOG Galaxy" / "Games" / name);
        candidates.push_back(root / "GOG.com" / name);
        candidates.push_back(root / "Steam" / "steamapps" / "common" / name);
    }
#else
    if (const char* home = std::getenv("HOME")) {
        const fs::path h = home;
        candidates.push_back(h / "GOG Games" / name);
        candidates.push_back(h / "Games" / "Heroic" / name);
        candidates.push_back(h / ".local" / "share" / "Heroic" / name);
        candidates.push_back(h / ".var" / "app" / "com.heroicgameslauncher.hgl" / "Games" / "Heroic" / name);
        candidates.push_back(h / ".steam" / "steam" / "steamapps" / "common" / name);
        candidates.push_back(h / ".local" / "share" / "Steam" / "steamapps" / "common" / name);
    }
#endif
    for (const fs::path& c : candidates) {
        if (auto s = look_at(c); s && s->ok()) return c;
    }
    return {};
}

fs::path CiaFiles::makerom() const {
#ifdef _WIN32
    return dir / "makerom.exe";
#else
    return dir / "makerom";
#endif
}

std::string CiaFiles::missing() const {
    std::string list;
    std::error_code error;
    for (const fs::path& f : {dir / "crusader-3ds.elf", dir / "icon.smdh", dir / "banner.bnr", dir / "app.rsf",
                              dir / "cia.txt", makerom()}) {
        if (!fs::is_regular_file(f, error)) list += (list.empty() ? "" : ", ") + f.filename().string();
    }
    for (const char* key : {"TITLE", "PRODUCT_CODE", "UNIQUE_ID"}) {
        if (fs::is_regular_file(dir / "cia.txt", error) && !settings.count(key)) {
            list += (list.empty() ? "cia.txt: " : ", cia.txt: ") + std::string(key);
        }
    }
    return list;
}

CiaFiles load_cia_files(const fs::path& dir) {
    CiaFiles files;
    files.dir = dir;
    std::ifstream in(dir / "cia.txt");
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto eq = line.find('=');
        if (eq != std::string::npos && line[0] != '#') files.settings[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return files;
}

void build_cia(const BuildOptions& o, const BuildProgress& progress, const std::atomic<bool>* cancel) {
    if (!o.source.ok()) throw std::runtime_error(o.source.problem);
    if (const std::string missing = o.files.missing(); !missing.empty()) {
        throw std::runtime_error("The installer's 3ds-files folder (" + o.files.dir.string() + ") lacks " + missing +
                                 ".");
    }
    const bool movies = o.movies && o.source.movies;
    const fs::path romfs = o.work / "romfs";
    const fs::path data = romfs / "data";
    fs::remove_all(o.work);
    fs::create_directories(data);

    // What is copied: the CD's files, else the install folder's. Paths are
    // written in capitals, as on the CD.
    std::optional<IsoImage> iso;
    std::vector<const IsoImage::Entry*> iso_entries;
    std::vector<std::pair<fs::path, std::string>> files;
    std::uint64_t total = 0;
    if (!o.source.iso.empty()) {
        iso = IsoImage::open(o.source.iso);
        for (const IsoImage::Entry& e : iso->files()) {
            if (kept(top_of(e.path), movies)) {
                iso_entries.push_back(&e);
                total += e.size;
            }
        }
    }
    else if (!o.source.folder.empty()) {
        files = folder_files(o.source.folder, movies);
        std::error_code error;
        for (const auto& f : files) total += fs::file_size(f.first, error);
    }

    constexpr double kStaging = 0.75, kReach = 0.80;
    std::uint64_t done = 0;
    std::vector<std::uint8_t> buffer;
    auto report = [&] { progress("Copying the game data", total ? kStaging * static_cast<double>(done) / static_cast<double>(total) : kStaging); };
    auto open_target = [&](const std::string& relative) {
        const fs::path target = data / upper(relative);
        fs::create_directories(target.parent_path());
        std::ofstream out(target, std::ios::binary | std::ios::trunc);
        if (!out) throw std::runtime_error("Cannot write " + target.string());
        return out;
    };
    constexpr std::uint64_t kChunk = 4u << 20;
    for (const IsoImage::Entry* e : iso_entries) {
        std::ofstream out = open_target(e->path);
        for (std::uint64_t offset = 0; offset < e->size; offset += kChunk) {
            check_cancel(cancel);
            buffer = iso->read_file(*e, offset, kChunk);
            out.write(reinterpret_cast<const char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
            done += buffer.size();
            report();
        }
        if (!out) throw std::runtime_error("Cannot write " + (data / upper(e->path)).string() + " (disk full?)");
    }
    buffer.resize(kChunk);
    for (const auto& [source, relative] : files) {
        std::ifstream in(source, std::ios::binary);
        if (!in) throw std::runtime_error("Cannot read " + source.string());
        std::ofstream out = open_target(relative);
        while (in) {
            check_cancel(cancel);
            in.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
            out.write(reinterpret_cast<const char*>(buffer.data()), in.gcount());
            done += static_cast<std::uint64_t>(in.gcount());
            report();
        }
        if (!out) throw std::runtime_error("Cannot write " + (data / upper(relative)).string() + " (disk full?)");
    }

    // The display list's bound for these shapes (core/shape_reach.hpp), as
    // cia.cmake makes it with the shape_reach tool.
    check_cancel(cancel);
    progress("Measuring the shapes", kStaging);
    const fs::path shapes = data / "STATIC" / "SHAPES.FLX";
    if (!fs::exists(shapes)) throw std::runtime_error("The game data has no STATIC/SHAPES.FLX.");
    {
        const auto archive = FlexArchive::open(shapes);
        write_reach_file(data / "STATIC" / "SHAPES.REACH", archive_reach(archive, ShapeLayout::World),
                         fs::file_size(shapes));
    }

    check_cancel(cancel);
    progress("Packing the CIA (a minute or two)", kReach);
    auto setting = [&](const char* key, const char* fallback) {
        auto it = o.files.settings.find(key);
        return it != o.files.settings.end() ? it->second : std::string(fallback);
    };
    fs::create_directories(o.output.parent_path().empty() ? fs::path(".") : o.output.parent_path());
    fs::path part = o.output;
    part += ".part";
    std::error_code error;
    fs::remove(part, error);
    const ProcessResult r = run_process(o.files.makerom(), {
        "-f", "cia", "-o", part.string(), "-target", "t", "-exefslogo",
        "-elf", (o.files.dir / "crusader-3ds.elf").string(),
        "-rsf", (o.files.dir / "app.rsf").string(),
        "-icon", (o.files.dir / "icon.smdh").string(),
        "-banner", (o.files.dir / "banner.bnr").string(),
        "-DAPP_TITLE=" + setting("TITLE", ""),
        "-DAPP_PRODUCT_CODE=" + setting("PRODUCT_CODE", ""),
        "-DAPP_UNIQUE_ID=" + setting("UNIQUE_ID", ""),
        "-DAPP_SYSTEM_MODE=" + setting("SYSTEM_MODE", "64MB"),
        "-DAPP_ROMFS=" + romfs.string(),
    });
    if (r.exit_code != 0 || !fs::is_regular_file(part, error)) {
        fs::remove(part, error);
        std::string tail = r.output.size() > 600 ? r.output.substr(r.output.size() - 600) : r.output;
        throw std::runtime_error(r.exit_code < 0 ? "Cannot start makerom (" + o.files.makerom().string() + ")."
                                                 : "makerom failed:\n" + tail);
    }
    fs::remove(o.output, error);
    fs::rename(part, o.output);
    fs::remove_all(o.work, error);
    progress("Done", 1.0);
}

}  // namespace crusader::installer
