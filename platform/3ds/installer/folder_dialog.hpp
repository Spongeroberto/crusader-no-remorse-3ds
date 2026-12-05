#pragma once
// The system's "choose a folder" dialog. Windows: the shell's own dialog.
// Linux: zenity or kdialog, when one is installed. Blocks until closed.

#include <filesystem>
#include <optional>
#include <string>

namespace crusader::installer {

// Whether pick_folder can show a dialog here.
bool folder_dialog_available();

// The folder chosen, none when the dialog was closed or cannot be shown.
std::optional<std::filesystem::path> pick_folder(const std::string& title, const std::filesystem::path& start = {});

}  // namespace crusader::installer
