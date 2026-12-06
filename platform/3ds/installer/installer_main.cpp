// Crusader 3DS installer: makes the 3DS game's CIA from the player's own copy
// of Crusader: No Remorse, then installs it on their console over the local
// network with FBI, or leaves it to copy to the SD card. The game data never
// leaves the player's computer and console.
//
//   crusader-3ds-installer                       the window
//   crusader-3ds-installer --game DIR --out FILE.cia [--no-movies] [--send IP]
//                                                the same without a window
// Common options: --files DIR (the 3ds-files folder, default: next to the
// program), --screenshot FILE.png [--frames N] (the window after N frames).

#include "cia_build.hpp"
#include "fbi_install.hpp"
#include "folder_dialog.hpp"

#include "core/png_writer.hpp"

#define SDL_MAIN_HANDLED
#include <SDL.h>
#include <imgui.h>
#include <imgui_impl_sdl2.h>
#include <imgui_impl_sdlrenderer2.h>
#include <misc/cpp/imgui_stdlib.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace fs = std::filesystem;
using namespace crusader::installer;

namespace {

constexpr const char* kCiaName = "crusader-3ds-personal.cia";

fs::path base_dir() {
    fs::path dir;
    if (char* base = SDL_GetBasePath()) {
        dir = base;
        SDL_free(base);
    }
    return dir;
}

// The 3ds-files folder: next to the program, else the build's (a developer's
// build run from its build folder).
fs::path default_files_dir() {
    const fs::path beside = base_dir() / "3ds-files";
    std::error_code error;
#ifdef CRUSADER_INSTALLER_FILES_DIR
    if (!fs::is_directory(beside, error)) return CRUSADER_INSTALLER_FILES_DIR;
#endif
    return beside;
}

bool writable(const fs::path& dir) {
    const fs::path probe = dir / ".crusader-3ds-write-test";
    { std::ofstream(probe) << "x"; }
    std::error_code error;
    const bool ok = fs::exists(probe, error);
    fs::remove(probe, error);
    return ok;
}

// Where the CIA goes by default: next to the program when it may write
// there, else the home folder.
fs::path default_output_dir() {
    const fs::path beside = base_dir();
    if (!beside.empty() && writable(beside)) return beside;
    if (const char* home = std::getenv(
#ifdef _WIN32
            "USERPROFILE"
#else
            "HOME"
#endif
            )) {
        return home;
    }
    return fs::current_path();
}

std::string mb(std::uint64_t bytes) { return std::to_string((bytes + (1 << 19)) >> 20) + " MB"; }

// The choices of the last run (the game's folder, the 3DS's address).
class Settings {
public:
    Settings() {
        if (char* pref = SDL_GetPrefPath("crusader-no-remorse", "3ds-installer")) {
            file_ = fs::path(pref) / "installer.txt";
            SDL_free(pref);
        }
        std::ifstream in(file_);
        for (std::string line; std::getline(in, line);) {
            if (const auto eq = line.find('='); eq != std::string::npos) values_[line.substr(0, eq)] = line.substr(eq + 1);
        }
    }
    std::string get(const std::string& key) const {
        auto it = values_.find(key);
        return it == values_.end() ? std::string() : it->second;
    }
    void set(const std::string& key, const std::string& value) {
        if (get(key) == value) return;
        values_[key] = value;
        if (file_.empty()) return;
        std::ofstream out(file_);
        for (const auto& [k, v] : values_) out << k << '=' << v << '\n';
    }

private:
    fs::path file_;
    std::map<std::string, std::string> values_;
};

// A build on a thread of its own, its progress read by the window.
class Builder {
public:
    ~Builder() {
        cancel_ = true;
        if (thread_.joinable()) thread_.join();
    }
    void start(BuildOptions options) {
        if (thread_.joinable()) thread_.join();
        cancel_ = false;
        running_ = true;
        {
            std::lock_guard lock(mutex_);
            step_ = "Starting";
            fraction_ = 0;
            error_.clear();
        }
        thread_ = std::thread([this, options] {
            try {
                build_cia(options, [this](const std::string& step, double fraction) {
                    std::lock_guard lock(mutex_);
                    step_ = step;
                    fraction_ = fraction;
                }, &cancel_);
            } catch (const std::exception& e) {
                std::lock_guard lock(mutex_);
                error_ = e.what();
                std::error_code error;
                fs::remove_all(options.work, error);
            }
            running_ = false;
        });
    }
    void cancel() { cancel_ = true; }
    bool running() const { return running_; }
    void progress(std::string& step, double& fraction, std::string& error) const {
        std::lock_guard lock(mutex_);
        step = step_;
        fraction = fraction_;
        error = error_;
    }

private:
    std::thread thread_;
    std::atomic<bool> cancel_{false}, running_{false};
    mutable std::mutex mutex_;
    std::string step_, error_;
    double fraction_ = 0;
};

const ImVec4 kGood(0.45f, 0.85f, 0.45f, 1.0f);
const ImVec4 kBad(0.95f, 0.45f, 0.40f, 1.0f);
const ImVec4 kWarn(0.95f, 0.75f, 0.30f, 1.0f);
const char* const kUnsupported =
    "The 3DS game is made for the French 1.08, US 1.23, English 1.01 (GOG's GAME.GOG) and German 1.07 versions: "
    "this one may not work.";
const ImVec4 kDim(0.65f, 0.65f, 0.70f, 1.0f);

class App {
public:
    App(fs::path files_dir, const fs::path& game) : files_(load_cia_files(files_dir)) {
        game_path_ = game.empty() ? settings_.get("game") : game.string();
        if (game_path_.empty()) game_path_ = find_installed_game().string();
        output_dir_ = settings_.get("output");
        if (output_dir_.empty() || !fs::is_directory(output_dir_)) output_dir_ = default_output_dir().string();
        console_ = settings_.get("console");
        check_game();
    }

    void drop(const char* path) {
        game_path_ = path;
        check_game();
    }

    void frame() {
        const ImGuiViewport* view = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(view->WorkPos);
        ImGui::SetNextWindowSize(view->WorkSize);
        ImGui::Begin("installer", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
        ImGui::TextWrapped("Makes Crusader: No Remorse for your 3DS from your own copy of the game (GOG or CD). "
                           "The game's files only go from this computer to your console.");
        if (const std::string missing = files_.missing(); !missing.empty()) {
            ImGui::Spacing();
            ImGui::PushStyleColor(ImGuiCol_Text, kBad);
            ImGui::TextWrapped("The installer is incomplete: its 3ds-files folder (%s) lacks %s. Download it again.",
                               files_.dir.string().c_str(), missing.c_str());
            ImGui::PopStyleColor();
        }
        game_section();
        build_section();
        install_section();
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::PushStyleColor(ImGuiCol_Text, kDim);
        ImGui::TextWrapped("Needs a 3DS with custom firmware (Luma3DS) and FBI. For sound, the 3DS also needs "
                           "sd:/3ds/dspfirm.cdc, which DSP1 makes once.");
        ImGui::PopStyleColor();
        ImGui::End();
    }

private:
    void heading(const char* text) {
        ImGui::Spacing();
        ImGui::Spacing();
        ImGui::SeparatorText(text);
    }

    void check_game() {
        source_ = find_game(game_path_);
        if (source_.ok()) settings_.set("game", game_path_);
        if (!source_.movies) movies_ = false;
        else movies_ = settings_.get("movies") != "0";
    }

    fs::path cia() const { return fs::path(output_dir_) / kCiaName; }

    void game_section() {
        heading("1. Your copy of the game");
        const bool busy = builder_.running();
        ImGui::BeginDisabled(busy);
        ImGui::SetNextItemWidth(-ImGui::CalcTextSize("Browse...").x - ImGui::GetStyle().ItemSpacing.x * 3);
        if (ImGui::InputText("##game", &game_path_, ImGuiInputTextFlags_EnterReturnsTrue) ||
            ImGui::IsItemDeactivatedAfterEdit()) {
            check_game();
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(!folder_dialog_available());
        if (ImGui::Button("Browse...##game")) {
            if (auto picked = pick_folder("The folder of Crusader: No Remorse", game_path_)) {
                game_path_ = picked->string();
                check_game();
            }
        }
        ImGui::EndDisabled();
        ImGui::EndDisabled();
        ImGui::PushStyleColor(ImGuiCol_Text, kDim);
        ImGui::TextWrapped("The folder where the game is installed, or drop that folder or its CD image "
                           "(GAME.GOG) on this window.");
        ImGui::PopStyleColor();
        ImGui::PushStyleColor(ImGuiCol_Text, !source_.ok() ? kBad : source_.supported() ? kGood : kWarn);
        ImGui::TextWrapped("%s", source_.ok() ? source_.describe().c_str() : source_.problem.c_str());
        if (source_.ok() && !source_.supported()) ImGui::TextWrapped("%s", kUnsupported);
        ImGui::PopStyleColor();
    }

    void build_section() {
        heading("2. Make the game for the 3DS");
        const bool busy = builder_.running();
        ImGui::BeginDisabled(busy || !source_.movies);
        if (ImGui::Checkbox("Include the cutscenes", &movies_)) settings_.set("movies", movies_ ? "1" : "0");
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, kDim);
        if (source_.movies) {
            ImGui::TextWrapped("(%s more: the install over Wi-Fi takes about 25 minutes instead of 5)",
                               mb(source_.movie_bytes).c_str());
        } else {
            ImGui::TextUnformatted("(not in this copy of the game)");
        }
        ImGui::PopStyleColor();

        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Save it in");
        ImGui::SameLine();
        ImGui::BeginDisabled(busy);
        ImGui::SetNextItemWidth(-ImGui::CalcTextSize("Browse...").x - ImGui::GetStyle().ItemSpacing.x * 3);
        if (ImGui::InputText("##output", &output_dir_, ImGuiInputTextFlags_EnterReturnsTrue) ||
            ImGui::IsItemDeactivatedAfterEdit()) {
            settings_.set("output", output_dir_);
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(!folder_dialog_available());
        if (ImGui::Button("Browse...##output")) {
            if (auto picked = pick_folder("Where to save the CIA", output_dir_)) {
                output_dir_ = picked->string();
                settings_.set("output", output_dir_);
            }
        }
        ImGui::EndDisabled();
        ImGui::EndDisabled();

        std::string step, error;
        double fraction = 0;
        builder_.progress(step, fraction, error);
        const bool can_build = source_.ok() && files_.missing().empty() && !busy && !fbi_.running();
        if (busy) {
            ImGui::ProgressBar(static_cast<float>(fraction), ImVec2(-ImGui::CalcTextSize("Cancel").x - 30, 0),
                               step.c_str());
            ImGui::SameLine();
            if (ImGui::Button("Cancel##build")) builder_.cancel();
            return;
        }
        ImGui::BeginDisabled(!can_build);
        if (ImGui::Button("Make the CIA", ImVec2(200, 0))) start_build();
        ImGui::EndDisabled();
        ImGui::SameLine();
        std::error_code ec;
        if (!error.empty() && !built_once_) {
            ImGui::PushStyleColor(ImGuiCol_Text, kBad);
            ImGui::TextWrapped("%s", error.c_str());
            ImGui::PopStyleColor();
        } else if (fs::is_regular_file(cia(), ec)) {
            ImGui::PushStyleColor(ImGuiCol_Text, built_once_ ? kGood : kDim);
            ImGui::TextWrapped("%s %s (%s). It holds your copy of the game: keep it to yourself.",
                               built_once_ ? "Made" : "Made earlier:", kCiaName, mb(fs::file_size(cia(), ec)).c_str());
            ImGui::PopStyleColor();
        }
        if (!error.empty()) built_once_ = false;
    }

    void start_build() {
        BuildOptions o;
        o.source = source_;
        o.movies = movies_;
        o.files = files_;
        o.output = cia();
        o.work = fs::path(output_dir_) / ".crusader-3ds-build";
        // The staged data and the CIA both need room.
        std::error_code ec;
        const auto space = fs::space(output_dir_, ec);
        const std::uint64_t needed = 2 * (100ull << 20) + 2 * (movies_ ? source_.movie_bytes : 0);
        if (!ec && space.available < needed) {
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, "Crusader 3DS installer",
                                     ("Not enough free space in that folder: making the CIA needs about " + mb(needed) +
                                      ".").c_str(),
                                     nullptr);
            return;
        }
        built_once_ = true;
        builder_.start(o);
    }

    void install_section() {
        heading("3. Install it on the 3DS");
        std::error_code ec;
        const bool have_cia = fs::is_regular_file(cia(), ec) && !builder_.running();
        ImGui::BeginDisabled(!have_cia);
        ImGui::TextWrapped("On the 3DS, open FBI, then Remote Install > Receive URLs over the network. "
                           "Type the address FBI shows (the part before the colon):");
        const FbiInstall::Status s = fbi_.status();
        const bool sending = fbi_.running();
        ImGui::BeginDisabled(sending);
        ImGui::SetNextItemWidth(220);
        if (ImGui::InputTextWithHint("##console", "192.168.0.10", &console_, ImGuiInputTextFlags_CharsDecimal)) {}
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (sending) {
            if (ImGui::Button("Stop")) fbi_.cancel();
        } else {
            ImGui::BeginDisabled(!is_ipv4(console_));
            if (ImGui::Button("Send to the 3DS")) {
                settings_.set("console", console_);
                fbi_.start(cia(), console_);
            }
            ImGui::EndDisabled();
        }
        if (s.state == FbiInstall::State::Sending && s.total > 0) {
            const std::string label = mb(s.sent) + " / " + mb(s.total);
            ImGui::ProgressBar(static_cast<float>(static_cast<double>(s.sent) / static_cast<double>(s.total)),
                               ImVec2(-1, 0), label.c_str());
        }
        if (s.state != FbiInstall::State::Idle) {
            ImGui::PushStyleColor(ImGuiCol_Text, s.state == FbiInstall::State::Done     ? kGood
                                                 : s.state == FbiInstall::State::Failed ? kBad
                                                                                         : ImGui::GetStyleColorVec4(ImGuiCol_Text));
            ImGui::TextWrapped("%s", s.message.c_str());
            ImGui::PopStyleColor();
        }
        ImGui::Spacing();
        ImGui::TextWrapped("Or copy %s to the SD card and install it with FBI.", kCiaName);
        if (ImGui::Button("Show the CIA's folder")) {
            // file:///C:/... on Windows, file:///home/... elsewhere.
            const std::string dir = fs::path(output_dir_).generic_string();
            const std::string url = "file://" + std::string(dir.rfind('/', 0) == 0 ? "" : "/") + dir;
            SDL_OpenURL(url.c_str());
        }
        ImGui::EndDisabled();
    }

    Settings settings_;
    CiaFiles files_;
    std::string game_path_, output_dir_, console_;
    GameSource source_;
    bool movies_ = true, built_once_ = false;
    Builder builder_;
    FbiInstall fbi_;
};

void load_font() {
    ImGuiIO& io = ImGui::GetIO();
    const char* candidates[] = {
        "C:/Windows/Fonts/segoeui.ttf",
        "C:/Windows/Fonts/arial.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
    };
    for (const char* path : candidates) {
        if (std::filesystem::exists(path) && io.Fonts->AddFontFromFileTTF(path, 18.0f)) return;
    }
    io.Fonts->AddFontDefault();
}

// The same as the window's buttons, on the command line: makes `out` from
// `game` when given, then sends `out` to `console` when given.
int run_headless(const fs::path& files_dir, const fs::path& game, const fs::path& out, bool movies,
                 const std::string& console) {
    if (!game.empty()) {
        const GameSource source = find_game(game);
        if (!source.ok()) {
            std::fprintf(stderr, "%s\n", source.problem.c_str());
            return 1;
        }
        std::printf("Game: %s\n", source.describe().c_str());
        if (!source.supported()) std::printf("Warning: %s\n", kUnsupported);
        BuildOptions o;
        o.source = source;
        o.movies = movies;
        o.files = load_cia_files(files_dir);
        o.output = out;
        o.work = (out.has_parent_path() ? out.parent_path() : fs::path(".")) / ".crusader-3ds-build";
        std::string last;
        int last_percent = -1;
        const auto start = std::chrono::steady_clock::now();
        try {
            build_cia(o, [&](const std::string& step, double fraction) {
                const int percent = static_cast<int>(fraction * 100);
                if (step != last || percent / 10 != last_percent / 10) {
                    std::printf("  %3d%% %s\n", percent, step.c_str());
                    std::fflush(stdout);
                }
                last = step;
                last_percent = percent;
            });
        } catch (const std::exception& e) {
            std::fprintf(stderr, "%s\n", e.what());
            return 1;
        }
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        std::printf("Made %s (%s) in %.0f s\n", out.string().c_str(), mb(fs::file_size(out)).c_str(), seconds);
    }
    if (!console.empty()) {
        if (!is_ipv4(console)) {
            std::fprintf(stderr, "not an IPv4 address: %s\n", console.c_str());
            return 1;
        }
        FbiInstall fbi;
        fbi.start(out, console);
        std::string last;
        std::uint64_t last_mb = ~0ull;
        while (fbi.running()) {
            const auto s = fbi.status();
            if (s.message != last) std::printf("%s\n", s.message.c_str());
            if (s.state == FbiInstall::State::Sending && (s.sent >> 20) / 25 != last_mb) {
                last_mb = (s.sent >> 20) / 25;
                std::printf("  %s / %s\n", mb(s.sent).c_str(), mb(s.total).c_str());
            }
            std::fflush(stdout);
            last = s.message;
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        const auto s = fbi.status();
        std::printf("%s\n", s.message.c_str());
        return s.state == FbiInstall::State::Done ? 0 : 1;
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    SDL_SetMainReady();
#ifdef _WIN32
    // A window program has no console: the command line's, when started from one.
    if (argc > 1 && AttachConsole(ATTACH_PARENT_PROCESS)) {
        std::freopen("CONOUT$", "w", stdout);
        std::freopen("CONOUT$", "w", stderr);
    }
#endif
    fs::path files_dir, game, out, screenshot;
    std::string console;
    bool movies = true;
    int frames = 3;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const bool more = i + 1 < argc;
        if (a == "--files" && more) files_dir = argv[++i];
        else if (a == "--game" && more) game = argv[++i];
        else if (a == "--out" && more) out = argv[++i];
        else if (a == "--send" && more) console = argv[++i];
        else if (a == "--no-movies") movies = false;
        else if (a == "--screenshot" && more) screenshot = argv[++i];
        else if (a == "--frames" && more) frames = std::stoi(argv[++i]);
        else {
            std::fprintf(stderr,
                         "usage: crusader-3ds-installer [--game DIR] [--out FILE.cia [--no-movies]] [--send IP] "
                         "[--files DIR] [--screenshot FILE.png [--frames N]]\n");
            return 2;
        }
    }
    if (files_dir.empty()) files_dir = default_files_dir();
    if (!console.empty() && out.empty()) {
        std::fprintf(stderr, "--send needs --out: the CIA to send (made first when --game is given)\n");
        return 2;
    }
    if (!out.empty() || !console.empty()) {
        if (!out.empty() && game.empty() && console.empty()) {
            std::fprintf(stderr, "--out needs --game\n");
            return 2;
        }
        return run_headless(files_dir, game, out, movies, console);
    }

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) != 0) {
        std::fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Window* window = SDL_CreateWindow("Crusader 3DS installer " CRUSADER_INSTALLER_VERSION, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                          820, 640, SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    SDL_Renderer* renderer =
        window ? SDL_CreateRenderer(window, -1, SDL_RENDERER_PRESENTVSYNC | SDL_RENDERER_ACCELERATED) : nullptr;
    if (!renderer) {
        std::fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return 1;
    }
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    ImGui::StyleColorsDark();
    ImGui::GetStyle().FramePadding = ImVec2(8, 5);
    ImGui::GetStyle().ItemSpacing = ImVec2(8, 7);
    load_font();
    ImGui_ImplSDL2_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer2_Init(renderer);

    {
        App app(files_dir, game);
        bool running = true;
        while (running) {
            SDL_Event e;
            while (SDL_PollEvent(&e)) {
                ImGui_ImplSDL2_ProcessEvent(&e);
                if (e.type == SDL_QUIT) running = false;
                if (e.type == SDL_DROPFILE) {
                    app.drop(e.drop.file);
                    SDL_free(e.drop.file);
                }
            }
            ImGui_ImplSDLRenderer2_NewFrame();
            ImGui_ImplSDL2_NewFrame();
            ImGui::NewFrame();
            app.frame();
            ImGui::Render();
            SDL_SetRenderDrawColor(renderer, 20, 20, 24, 255);
            SDL_RenderClear(renderer);
            ImGui_ImplSDLRenderer2_RenderDrawData(ImGui::GetDrawData(), renderer);
            if (!screenshot.empty() && --frames <= 0) {
                int w = 0, h = 0;
                SDL_GetRendererOutputSize(renderer, &w, &h);
                std::vector<std::uint8_t> rgb(static_cast<std::size_t>(w) * h * 3);
                SDL_RenderReadPixels(renderer, nullptr, SDL_PIXELFORMAT_RGB24, rgb.data(), w * 3);
                crusader::write_png_rgb(screenshot, w, h, rgb.data());
                running = false;
            }
            SDL_RenderPresent(renderer);
        }
    }

    ImGui_ImplSDLRenderer2_Shutdown();
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
