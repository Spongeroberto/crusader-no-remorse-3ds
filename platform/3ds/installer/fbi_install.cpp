#include "fbi_install.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
using socklen_t = int;
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace fs = std::filesystem;

namespace crusader::installer {

namespace {

using Sock = std::intptr_t;
constexpr Sock kNone = -1;
constexpr int kFbiPort = 5000;
constexpr const char* kPath = "/crusader-3ds.cia";

#ifdef _WIN32
SOCKET native(Sock s) { return static_cast<SOCKET>(s); }
#else
int native(Sock s) { return static_cast<int>(s); }
#endif

void close_socket(Sock s) {
    if (s == kNone) return;
#ifdef _WIN32
    closesocket(static_cast<SOCKET>(s));
#else
    close(static_cast<int>(s));
#endif
}

void shutdown_socket(Sock s) {
    if (s == kNone) return;
#ifdef _WIN32
    shutdown(static_cast<SOCKET>(s), SD_BOTH);
#else
    shutdown(static_cast<int>(s), SHUT_RDWR);
#endif
}

Sock make_socket(int type) {
#ifdef _WIN32
    static const bool started = [] {
        WSADATA wsa;
        return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    }();
    if (!started) return kNone;
    const SOCKET s = socket(AF_INET, type, 0);
    return s == INVALID_SOCKET ? kNone : static_cast<Sock>(s);
#else
    const int s = socket(AF_INET, type, 0);
    return s < 0 ? kNone : s;
#endif
}

sockaddr_in address(const std::string& ip, int port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<std::uint16_t>(port));
    inet_pton(AF_INET, ip.c_str(), &a.sin_addr);
    return a;
}

// Readable within `ms` milliseconds.
bool readable(Sock s, int ms) {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(native(s), &set);
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    return select(static_cast<int>(s + 1), &set, nullptr, nullptr, &tv) > 0;
}

bool send_all(Sock s, const char* data, std::size_t size) {
    while (size > 0) {
        const int chunk = static_cast<int>(std::min<std::size_t>(size, 1 << 20));
#ifdef _WIN32
        const int n = send(static_cast<SOCKET>(s), data, chunk, 0);
#else
        const auto n = send(static_cast<int>(s), data, static_cast<std::size_t>(chunk), MSG_NOSIGNAL);
#endif
        if (n <= 0) return false;
        data += n;
        size -= static_cast<std::size_t>(n);
    }
    return true;
}

// Connects to `ip`:`port`, giving up after `ms` milliseconds.
Sock connect_to(const std::string& ip, int port, int ms) {
    const Sock s = make_socket(SOCK_STREAM);
    if (s == kNone) return kNone;
    const sockaddr_in a = address(ip, port);
#ifdef _WIN32
    u_long on = 1;
    ioctlsocket(static_cast<SOCKET>(s), FIONBIO, &on);
#else
    const int flags = fcntl(static_cast<int>(s), F_GETFL, 0);
    fcntl(static_cast<int>(s), F_SETFL, flags | O_NONBLOCK);
#endif
    connect(native(s), reinterpret_cast<const sockaddr*>(&a), sizeof(a));
    fd_set write_set, error_set;
    FD_ZERO(&write_set);
    FD_ZERO(&error_set);
    FD_SET(native(s), &write_set);
    FD_SET(native(s), &error_set);
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    bool ok = select(static_cast<int>(s + 1), nullptr, &write_set, &error_set, &tv) > 0 && FD_ISSET(native(s), &write_set);
    if (ok) {
        int error = 0;
        socklen_t len = sizeof(error);
        getsockopt(native(s), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &len);
        ok = error == 0;
    }
#ifdef _WIN32
    on = 0;
    ioctlsocket(static_cast<SOCKET>(s), FIONBIO, &on);
#else
    fcntl(static_cast<int>(s), F_SETFL, flags);
#endif
    if (!ok) {
        close_socket(s);
        return kNone;
    }
    return s;
}

// The address of this computer on the network that reaches `console`: a UDP
// socket "connected" to it sends nothing but picks the interface.
std::string local_address_towards(const std::string& console) {
    const Sock s = make_socket(SOCK_DGRAM);
    if (s == kNone) return {};
    const sockaddr_in a = address(console, kFbiPort);
    std::string result;
    if (connect(native(s), reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0) {
        sockaddr_in local{};
        socklen_t len = sizeof(local);
        if (getsockname(native(s), reinterpret_cast<sockaddr*>(&local), &len) == 0) {
            char text[INET_ADDRSTRLEN] = {};
            inet_ntop(AF_INET, &local.sin_addr, text, sizeof(text));
            result = text;
        }
    }
    close_socket(s);
    return result == "0.0.0.0" ? std::string() : result;
}

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

}  // namespace

bool is_ipv4(const std::string& text) {
    int parts = 0;
    std::size_t i = 0;
    while (i <= text.size()) {
        std::size_t j = i;
        while (j < text.size() && std::isdigit(static_cast<unsigned char>(text[j]))) ++j;
        if (j == i || j - i > 3 || std::stoi(text.substr(i, j - i)) > 255) return false;
        ++parts;
        if (j == text.size()) break;
        if (text[j] != '.') return false;
        i = j + 1;
    }
    return parts == 4;
}

FbiInstall::~FbiInstall() {
    cancel();
    if (thread_.joinable()) thread_.join();
}

void FbiInstall::start(const fs::path& cia, const std::string& console) {
    if (thread_.joinable()) {
        cancel();
        thread_.join();
    }
    cancel_ = false;
    {
        std::lock_guard lock(mutex_);
        status_ = Status{};
        status_.state = State::Connecting;
    }
    thread_ = std::thread(&FbiInstall::run, this, cia, console);
}

void FbiInstall::cancel() {
    cancel_ = true;
    shutdown_socket(listener_.load());
    shutdown_socket(fbi_.load());
}

FbiInstall::Status FbiInstall::status() const {
    std::lock_guard lock(mutex_);
    return status_;
}

bool FbiInstall::running() const {
    const State s = status().state;
    return s == State::Connecting || s == State::Waiting || s == State::Sending;
}

void FbiInstall::set(State state, const std::string& message) {
    std::lock_guard lock(mutex_);
    status_.state = state;
    status_.message = message;
}

void FbiInstall::serve(std::intptr_t client, const fs::path& cia) {
    // The request: its first line and a Range header, if any.
    std::string request;
    char buffer[2048];
    while (request.find("\r\n\r\n") == std::string::npos && request.size() < 16384) {
#ifdef _WIN32
        const int n = recv(static_cast<SOCKET>(client), buffer, sizeof(buffer), 0);
#else
        const auto n = recv(static_cast<int>(client), buffer, sizeof(buffer), 0);
#endif
        if (n <= 0) return;
        request.append(buffer, static_cast<std::size_t>(n));
    }
    const std::string method = request.substr(0, request.find(' '));
    const std::size_t path_start = method.size() + 1;
    const std::string path = request.substr(path_start, request.find(' ', path_start) - path_start);
    if ((method != "GET" && method != "HEAD") || path != kPath) {
        const char* answer = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send_all(client, answer, std::strlen(answer));
        return;
    }
    std::error_code error;
    const std::uint64_t size = fs::file_size(cia, error);
    std::ifstream in(cia, std::ios::binary);
    if (error || !in) {
        const char* answer = "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send_all(client, answer, std::strlen(answer));
        return;
    }
    std::uint64_t start = 0;
    const std::string headers = lower(request);
    if (const auto r = headers.find("\r\nrange: bytes="); r != std::string::npos) {
        start = std::strtoull(headers.c_str() + r + 15, nullptr, 10);
        if (start >= size) start = 0;
    }
    char head[256];
    if (start > 0) {
        std::snprintf(head, sizeof(head),
                      "HTTP/1.1 206 Partial Content\r\nContent-Type: application/octet-stream\r\n"
                      "Content-Length: %llu\r\nContent-Range: bytes %llu-%llu/%llu\r\nConnection: close\r\n\r\n",
                      static_cast<unsigned long long>(size - start), static_cast<unsigned long long>(start),
                      static_cast<unsigned long long>(size - 1), static_cast<unsigned long long>(size));
    } else {
        std::snprintf(head, sizeof(head),
                      "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %llu\r\n"
                      "Connection: close\r\n\r\n",
                      static_cast<unsigned long long>(size));
    }
    if (!send_all(client, head, std::strlen(head)) || method == "HEAD") return;

    {
        std::lock_guard lock(mutex_);
        ++status_.downloads;
        status_.state = State::Sending;
        status_.sent = start;
        status_.total = size;
        status_.message = "Sending the game to the 3DS. Keep both on and close by.";
    }
    in.seekg(static_cast<std::streamoff>(start));
    std::vector<char> chunk(256 << 10);
    std::uint64_t sent = start;
    while (sent < size && !cancel_) {
        in.read(chunk.data(), static_cast<std::streamsize>(std::min<std::uint64_t>(chunk.size(), size - sent)));
        const auto n = static_cast<std::size_t>(in.gcount());
        if (n == 0 || !send_all(client, chunk.data(), n)) break;
        sent += n;
        std::lock_guard lock(mutex_);
        status_.sent = sent;
    }
    std::lock_guard lock(mutex_);
    if (sent == size) {
        status_.message = "Sent. The 3DS is finishing the install...";
    } else if (!cancel_) {
        // FBI usually tries again by itself within half a minute.
        status_.state = State::Waiting;
        status_.message = "The download broke off. Waiting for FBI to try again (if it shows an error, "
                          "go back and choose Receive URLs again).";
    }
}

void FbiInstall::run(fs::path cia, std::string console) {
    set(State::Connecting, "Connecting to the 3DS...");
    const std::string local = local_address_towards(console);
    if (local.empty()) {
        set(State::Failed, "This computer has no network route to " + console + ".");
        return;
    }

    const Sock listener = make_socket(SOCK_STREAM);
    sockaddr_in any{};
    any.sin_family = AF_INET;
    any.sin_addr.s_addr = htonl(INADDR_ANY);
    any.sin_port = 0;
    socklen_t len = sizeof(any);
    if (listener == kNone ||
        bind(native(listener), reinterpret_cast<sockaddr*>(&any), sizeof(any)) != 0 ||
        listen(native(listener), 4) != 0 ||
        getsockname(native(listener), reinterpret_cast<sockaddr*>(&any), &len) != 0) {
        close_socket(listener);
        set(State::Failed, "Cannot open a port on this computer to send the game from.");
        return;
    }
    listener_ = listener;
    const std::string url = "http://" + local + ":" + std::to_string(ntohs(any.sin_port)) + kPath;

    const Sock fbi = connect_to(console, kFbiPort, 5000);
    if (fbi == kNone) {
        listener_ = kNone;
        close_socket(listener);
        set(State::Failed, "No answer from " + console +
                               ". On the 3DS, open FBI > Remote Install > Receive URLs over the network, and check "
                               "the address it shows.");
        return;
    }
    fbi_ = fbi;
    // The URL's length, big-endian, then the URL.
    const auto n = static_cast<std::uint32_t>(url.size());
    const char header[4] = {static_cast<char>(n >> 24), static_cast<char>(n >> 16), static_cast<char>(n >> 8),
                            static_cast<char>(n)};
    if (!send_all(fbi, header, 4) || !send_all(fbi, url.data(), url.size())) {
        fbi_ = kNone;
        listener_ = kNone;
        close_socket(fbi);
        close_socket(listener);
        set(State::Failed, "The 3DS closed the connection. Choose Receive URLs over the network in FBI again.");
        return;
    }
    set(State::Waiting, "Waiting for the 3DS to start the download. Confirm it on the 3DS if FBI asks.");

    std::vector<std::thread> servers;
    std::vector<Sock> clients;
    std::mutex clients_mutex;
    bool fbi_open = true;
    int answer = -1;
    while (!cancel_ && answer < 0) {
        if (readable(listener, fbi_open ? 100 : 250)) {
#ifdef _WIN32
            const SOCKET accepted = accept(native(listener), nullptr, nullptr);
            const Sock client = accepted == INVALID_SOCKET ? kNone : static_cast<Sock>(accepted);
#else
            const int accepted = accept(native(listener), nullptr, nullptr);
            const Sock client = accepted < 0 ? kNone : accepted;
#endif
            if (cancel_) {
                close_socket(client);
                break;
            }
            if (client != kNone) {
                {
                    std::lock_guard lock(clients_mutex);
                    clients.push_back(client);
                }
                servers.emplace_back([this, client, cia] {
                    serve(client, cia);
                    shutdown_socket(client);
                });
            }
        }
        if (fbi_open && readable(fbi, 100)) {
            char byte = 0;
#ifdef _WIN32
            const int got = recv(static_cast<SOCKET>(fbi), &byte, 1, 0);
#else
            const auto got = recv(static_cast<int>(fbi), &byte, 1, 0);
#endif
            if (got == 1) answer = static_cast<unsigned char>(byte);
            else fbi_open = false;  // FBI may close without an answer: the download tells
        }
        if (!fbi_open) {
            const Status s = status();
            if (s.downloads > 0 && s.total > 0 && s.sent == s.total && s.state == State::Sending) {
                answer = 0;
            }
        }
    }

    listener_ = kNone;
    fbi_ = kNone;
    {
        // A download still open (FBI idle, or stopped) ends here.
        std::lock_guard lock(clients_mutex);
        for (Sock c : clients) shutdown_socket(c);
    }
    for (std::thread& t : servers) t.join();
    for (Sock c : clients) close_socket(c);
    close_socket(fbi);
    close_socket(listener);

    if (cancel_) set(State::Failed, "Stopped.");
    else if (answer == 0) set(State::Done, "Installed. Crusader 3DS is on the HOME Menu.");
    else set(State::Failed, "FBI reported an error (see the 3DS).");
}

}  // namespace crusader::installer
