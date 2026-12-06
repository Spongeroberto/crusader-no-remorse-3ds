#include "folder_dialog.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shobjidl.h>
#else
#include "run_process.hpp"

#include <cstdlib>
#endif

namespace fs = std::filesystem;

namespace crusader::installer {

#ifdef _WIN32

bool folder_dialog_available() { return true; }

std::optional<fs::path> pick_folder(const std::string& title, const fs::path& start) {
    const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE));
    std::optional<fs::path> result;
    IFileOpenDialog* dialog = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        DWORD options = 0;
        dialog->GetOptions(&options);
        dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        const std::wstring wtitle(title.begin(), title.end());
        dialog->SetTitle(wtitle.c_str());
        if (!start.empty()) {
            IShellItem* folder = nullptr;
            if (SUCCEEDED(SHCreateItemFromParsingName(start.wstring().c_str(), nullptr, IID_PPV_ARGS(&folder)))) {
                dialog->SetFolder(folder);
                folder->Release();
            }
        }
        if (SUCCEEDED(dialog->Show(nullptr))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dialog->GetResult(&item))) {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                    result = fs::path(path);
                    CoTaskMemFree(path);
                }
                item->Release();
            }
        }
        dialog->Release();
    }
    if (com) CoUninitialize();
    return result;
}

#else

namespace {

// The first of `names` found on PATH.
fs::path find_program(std::initializer_list<const char*> names) {
    const char* path = std::getenv("PATH");
    if (!path) return {};
    const std::string dirs = path;
    for (const char* name : names) {
        for (std::size_t i = 0; i <= dirs.size();) {
            const std::size_t j = std::min(dirs.find(':', i), dirs.size());
            const fs::path candidate = fs::path(dirs.substr(i, j - i)) / name;
            std::error_code error;
            if (j > i && fs::is_regular_file(candidate, error)) return candidate;
            i = j + 1;
        }
    }
    return {};
}

}  // namespace

bool folder_dialog_available() { return !find_program({"zenity", "kdialog"}).empty(); }

std::optional<fs::path> pick_folder(const std::string& title, const fs::path& start) {
    const fs::path program = find_program({"zenity", "kdialog"});
    if (program.empty()) return std::nullopt;
    std::string begin = start.empty() ? std::string() : start.string();
    if (begin.empty()) {
        if (const char* home = std::getenv("HOME")) begin = home;
    }
    ProcessResult r;
    if (program.filename() == "zenity") {
        std::vector<std::string> args = {"--file-selection", "--directory", "--title=" + title};
        if (!begin.empty()) args.push_back("--filename=" + begin + "/");
        r = run_process(program, args);
    } else {
        r = run_process(program, {"--getexistingdirectory", begin.empty() ? "." : begin, "--title", title});
    }
    // The path on the last line; zenity and GTK may print warnings before it.
    std::string out = r.output;
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    const auto nl = out.rfind('\n');
    if (nl != std::string::npos) out = out.substr(nl + 1);
    std::error_code error;
    if (r.exit_code != 0 || out.empty() || !fs::is_directory(out, error)) return std::nullopt;
    return fs::path(out);
}

#endif

}  // namespace crusader::installer
