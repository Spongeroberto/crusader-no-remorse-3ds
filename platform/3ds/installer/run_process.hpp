#pragma once
// Runs a program (makerom) and waits for it, its output captured.

#include <filesystem>
#include <string>
#include <vector>

namespace crusader::installer {

struct ProcessResult {
    int exit_code = -1;  // -1: could not start, or ended abnormally
    std::string output;  // stdout and stderr, interleaved
};

// `args` are passed as they are: no shell, so no quoting needed.
ProcessResult run_process(const std::filesystem::path& exe, const std::vector<std::string>& args);

}  // namespace crusader::installer
