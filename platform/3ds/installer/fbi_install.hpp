#pragma once
// Installs a CIA on a 3DS over the local network with FBI's "Remote Install >
// Receive URLs over the network": FBI listens on port 5000 for a 4-byte
// big-endian length and that many bytes of URLs (one per line), downloads
// each one over HTTP and installs it, then answers with one byte.
//
// The computer serves the CIA over HTTP itself and sends FBI its URL. There
// is no timeout on the transfer: a CIA with the cutscenes takes about 25
// minutes, and cutting it short leaves FBI with an error. FBI's first
// download sometimes breaks after a few seconds and FBI then retries on its
// own, so a broken download is not a failure: the server keeps waiting.

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>

namespace crusader::installer {

class FbiInstall {
public:
    enum class State { Idle, Connecting, Waiting, Sending, Done, Failed };
    struct Status {
        State state = State::Idle;
        std::uint64_t sent = 0, total = 0;  // of the current download
        int downloads = 0;                  // downloads FBI started
        std::string message;
    };

    FbiInstall() = default;
    FbiInstall(const FbiInstall&) = delete;
    FbiInstall& operator=(const FbiInstall&) = delete;
    ~FbiInstall();

    // Starts sending `cia` to the 3DS at `console` (an IPv4 address), on a
    // thread of its own; status() tells how it goes.
    void start(const std::filesystem::path& cia, const std::string& console);
    void cancel();
    Status status() const;
    bool running() const;

private:
    void run(std::filesystem::path cia, std::string console);
    void set(State state, const std::string& message);
    void serve(std::intptr_t client, const std::filesystem::path& cia);

    mutable std::mutex mutex_;
    Status status_;
    std::thread thread_;
    std::atomic<bool> cancel_{false};
    std::atomic<std::intptr_t> listener_{-1}, fbi_{-1};
};

// Whether `text` is an IPv4 address (four numbers 0-255 with dots).
bool is_ipv4(const std::string& text);

}  // namespace crusader::installer
