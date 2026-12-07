// QMP input tests. Windows: rejected key-release retry over Winsock AF_UNIX.
// POSIX: persistent shared-connection tests (see below).
#ifdef _WIN32
#include "lsm/qmp_unix.hpp"
#include <winsock2.h>
#include <afunix.h>
#include <windows.h>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>

static bool read_line(SOCKET socket, std::string& out) {
    out.clear(); char c;
    while (recv(socket, &c, 1, 0) == 1) {
        if (c == '\n') return true;
        if (c != '\r') out += c;
    }
    return false;
}
static void respond(SOCKET socket, const char* text) {
    send(socket, text, static_cast<int>(std::strlen(text)), 0);
}

int main() {
    WSADATA winsock{};
    if (WSAStartup(MAKEWORD(2, 2), &winsock)) return 1;
    const auto path = (std::filesystem::temp_directory_path() /
        ("lsm-qmp-input-test-" + std::to_string(GetCurrentProcessId()) + ".sock")).string();
    if (std::filesystem::exists(path) || path.size() >= sizeof(SOCKADDR_UN{}.sun_path)) return 1;
    SOCKET listener = socket(AF_UNIX, SOCK_STREAM, 0);
    SOCKADDR_UN address{}; address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    if (listener == INVALID_SOCKET || bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) || listen(listener, 1)) return 1;
    bool pressed = false, rejected_release = false, retried_release = false;
    std::thread server([&] {
        SOCKET client = accept(listener, nullptr, nullptr);
        DWORD timeout = 3000;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        respond(client, "{\"QMP\":{}}\n");
        std::string request;
        if (read_line(client, request)) respond(client, "{\"return\":{}}\n");
        if (read_line(client, request)) {
            pressed = request.find("\"down\":true") != std::string::npos;
            respond(client, "{\"return\":{}}\n");
        }
        if (read_line(client, request)) {
            rejected_release = request.find("\"down\":false") != std::string::npos;
            respond(client, "{\"error\":{\"class\":\"GenericError\",\"desc\":\"simulated\"}}\n");
        }
        retried_release = read_line(client, request) && request.find("\"down\":false") != std::string::npos;
        if (retried_release) respond(client, "{\"return\":{}}\n");
        closesocket(client);
    });
    const bool result = lsm::core::QmpUnixClient(path).send_key_combo({"ctrl", "c"}, 0);
    server.join(); closesocket(listener);
    std::error_code ec; std::filesystem::remove(path, ec);
    WSACleanup();
    if (!pressed || !rejected_release || !retried_release || result) return 1;
    std::cout << "QMP retries a rejected key release and reports the original error.\n";
}
#else
// POSIX fake-QMP tests for the persistent shared connection in
// qmp_unix_linux.cpp: one connection per socket path reused across
// QmpUnixClient instances and commands, reconnect after the server
// goes away, retry only before a command is transmitted, and never
// resend a command whose response was lost.
#include "lsm/qmp_unix.hpp"
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iostream>
#include <mutex>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

static int failures = 0;
#define CHECK(cond) do { \
    if (!(cond)) { std::cerr << "FAIL line " << __LINE__ << ": " #cond "\n"; ++failures; } \
} while (0)

namespace fs = std::filesystem;
using namespace std::chrono_literals;

struct FakeQmp {
    std::string path;
    int listener = -1;
    std::atomic<int> accepts{0};
    std::atomic<bool> stop{false};
    std::thread thread;
    std::mutex mu;
    std::vector<std::string> commands;
    // Returns the response line ("" = no response); set close_conn to
    // drop the connection after handling this line.
    std::function<std::string(const std::string&, bool&)> handler;

    explicit FakeQmp(std::string p) : path(std::move(p)) {}
    ~FakeQmp() { shutdown(); }

    bool start() {
        std::error_code ec; fs::remove(path, ec);
        listener = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (listener < 0) return false;
        sockaddr_un a{}; a.sun_family = AF_UNIX;
        if (path.size() >= sizeof(a.sun_path)) return false;
        std::memcpy(a.sun_path, path.c_str(), path.size() + 1);
        if (::bind(listener, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 ||
            ::listen(listener, 8) != 0) return false;
        thread = std::thread([this] { serve(); });
        return true;
    }
    void serve() {
        while (!stop) {
            fd_set rf; FD_ZERO(&rf); FD_SET(listener, &rf);
            timeval tv{0, 100000};
            if (::select(listener + 1, &rf, nullptr, nullptr, &tv) <= 0) continue;
            int c = ::accept(listener, nullptr, nullptr);
            if (c < 0) continue;
            ++accepts;
            std::thread([this, c] { serve_conn(c); }).detach();
        }
    }
    static void send_str(int c, const std::string& s) {
        size_t off = 0;
        while (off < s.size()) {
            ssize_t n = ::send(c, s.data() + off, s.size() - off, MSG_NOSIGNAL);
            if (n <= 0) return;
            off += static_cast<size_t>(n);
        }
    }
    void serve_conn(int c) {
        timeval tv{0, 200000};
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        send_str(c, "{\"QMP\":{\"version\":{}}}\n");
        std::string buf;
        while (!stop) {
            auto nl = buf.find('\n');
            if (nl == std::string::npos) {
                char tmp[4096];
                ssize_t n = ::recv(c, tmp, sizeof(tmp), 0);
                if (n == 0) break;
                if (n < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
                    break;
                }
                buf.append(tmp, static_cast<size_t>(n));
                continue;
            }
            std::string line = buf.substr(0, nl);
            buf.erase(0, nl + 1);
            { std::lock_guard<std::mutex> lk(mu); commands.push_back(line); }
            bool close_conn = false;
            std::string resp = handler ? handler(line, close_conn)
                                       : std::string("{\"return\":{}}");
            if (!resp.empty()) send_str(c, resp + "\n");
            if (close_conn) break;
        }
        ::close(c);
    }
    int count_containing(const std::string& needle) {
        std::lock_guard<std::mutex> lk(mu);
        int n = 0;
        for (auto& c : commands) if (c.find(needle) != std::string::npos) ++n;
        return n;
    }
    void shutdown() {
        if (stop.exchange(true)) return;
        if (thread.joinable()) thread.join();
        // Let detached connection threads observe stop and exit
        // before this object (and handler captures) go away.
        std::this_thread::sleep_for(400ms);
        if (listener >= 0) ::close(listener);
        listener = -1;
        std::error_code ec; fs::remove(path, ec);
    }
};

static std::string sock_path(const char* name) {
    return (fs::temp_directory_path() /
        ("lsm-qmp-" + std::to_string(::getpid()) + "-" + name + ".sock")).string();
}

int main() {
    using lsm::core::QmpUnixClient;
    std::string resp;

    // Persistent reuse across instances and command kinds, plus
    // concurrent callers serialized onto the one connection.
    {
        FakeQmp server(sock_path("reuse"));
        CHECK(server.start());
        CHECK(QmpUnixClient(server.path).execute("{\"execute\":\"query-status\"}", resp));
        std::string err;
        CHECK(QmpUnixClient(server.path).capture_screendump_ppm("/tmp/lsm-qmp-test.ppm", err));
        CHECK(QmpUnixClient(server.path).send_key_qcode("right"));
        CHECK(QmpUnixClient(server.path).send_key_combo({"ctrl", "c"}, 0));
        CHECK(QmpUnixClient(server.path).type_ascii_text("aB"));
        CHECK(QmpUnixClient(server.path).send_mouse_click(1000, 1000));
        std::atomic<int> ok{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 8; ++t)
            threads.emplace_back([&] {
                for (int i = 0; i < 20; ++i) {
                    std::string r;
                    if (QmpUnixClient(server.path).execute(
                            "{\"execute\":\"query-status\"}", r)) ++ok;
                }
            });
        for (auto& t : threads) t.join();
        CHECK(ok == 160);
        CHECK(server.accepts == 1);
        CHECK(server.count_containing("qmp_capabilities") == 1);
        CHECK(server.count_containing("send-key") == 1);
        CHECK(server.count_containing("screendump") == 1);
        CHECK(server.count_containing("query-status") == 161);
    }

    // Reconnect after the server (QEMU) goes away and a new one
    // binds the same socket path.
    {
        const std::string path = sock_path("restart");
        {
            FakeQmp first(path);
            CHECK(first.start());
            CHECK(QmpUnixClient(path).execute("{\"execute\":\"query-status\"}", resp));
            CHECK(first.accepts == 1);
        } // server shutdown: client connection now dead
        std::this_thread::sleep_for(100ms);
        FakeQmp second(path);
        CHECK(second.start());
        CHECK(QmpUnixClient(path).execute("{\"execute\":\"query-status\"}", resp));
        CHECK(second.accepts == 1);
        CHECK(second.count_containing("qmp_capabilities") == 1);
    }

    // A failure during greeting/capabilities (before any user
    // command is transmitted) is retried on a fresh connection.
    {
        FakeQmp server(sock_path("capfail"));
        std::atomic<int> capabilities{0};
        server.handler = [&](const std::string& line, bool& close_conn) {
            if (line.find("qmp_capabilities") != std::string::npos &&
                ++capabilities == 1) {
                close_conn = true;
                return std::string{};
            }
            return std::string("{\"return\":{}}");
        };
        CHECK(server.start());
        CHECK(QmpUnixClient(server.path).execute("{\"execute\":\"query-status\"}", resp));
        CHECK(server.accepts == 2);
        CHECK(server.count_containing("query-status") == 1);
    }

    // A command whose response is lost must not be resent: a
    // duplicated picker Right would select Reset NVRAM. The next
    // command reconnects and works.
    {
        FakeQmp server(sock_path("noresend"));
        std::atomic<bool> dropped{false};
        server.handler = [&](const std::string& line, bool& close_conn) {
            if (line.find("send-key") != std::string::npos &&
                !dropped.exchange(true)) {
                close_conn = true;
                return std::string{};
            }
            return std::string("{\"return\":{}}");
        };
        CHECK(server.start());
        CHECK(!QmpUnixClient(server.path).send_key_qcode("right"));
        std::this_thread::sleep_for(700ms); // past the retry interval
        CHECK(server.count_containing("send-key") == 1);
        CHECK(server.accepts == 1);
        CHECK(QmpUnixClient(server.path).execute("{\"execute\":\"query-status\"}", resp));
        CHECK(server.accepts == 2);
    }

    // An "error" response keeps the connection (protocol in sync),
    // and a rejected key release is retried on it.
    {
        FakeQmp server(sock_path("error"));
        std::atomic<int> releases{0};
        server.handler = [&](const std::string& line, bool&) {
            if (line.find("query-machines") != std::string::npos)
                return std::string("{\"error\":{\"class\":\"GenericError\",\"desc\":\"simulated\"}}");
            if (line.find("\"down\":false") != std::string::npos && ++releases == 1)
                return std::string("{\"error\":{\"class\":\"GenericError\",\"desc\":\"simulated\"}}");
            return std::string("{\"return\":{}}");
        };
        CHECK(server.start());
        CHECK(!QmpUnixClient(server.path).execute("{\"execute\":\"query-machines\"}", resp));
        CHECK(resp.find("error") != std::string::npos);
        CHECK(QmpUnixClient(server.path).execute("{\"execute\":\"query-status\"}", resp));
        CHECK(!QmpUnixClient(server.path).send_key_combo({"ctrl", "c"}, 0));
        CHECK(server.count_containing("\"down\":false") == 2);
        CHECK(server.accepts == 1);
    }

    // send_key_qcode with a response out-param surfaces the QMP
    // error reply (and the socket path) instead of a bare failure,
    // and a lost response is reported as a transport failure
    // without resending the key.
    {
        FakeQmp server(sock_path("keyresp"));
        server.handler = [](const std::string& line, bool&) {
            if (line.find("send-key") != std::string::npos)
                return std::string("{\"error\":{\"class\":\"GenericError\",\"desc\":\"simulated send-key failure\"}}");
            return std::string("{\"return\":{}}");
        };
        CHECK(server.start());
        QmpUnixClient client(server.path);
        CHECK(client.socket_path() == server.path);
        std::string key_resp;
        CHECK(!client.send_key_qcode("right", key_resp));
        CHECK(key_resp.find("simulated send-key failure") != std::string::npos);
        CHECK(server.count_containing("send-key") == 1);
    }
    {
        FakeQmp server(sock_path("keynoresp"));
        server.handler = [](const std::string& line, bool& close_conn) {
            if (line.find("send-key") != std::string::npos) {
                close_conn = true;
                return std::string{};
            }
            return std::string("{\"return\":{}}");
        };
        CHECK(server.start());
        std::string key_resp;
        CHECK(!QmpUnixClient(server.path).send_key_qcode("ret", key_resp));
        CHECK(key_resp.find("no QMP response") != std::string::npos);
        CHECK(key_resp.find("may have been transmitted") != std::string::npos);
        std::this_thread::sleep_for(700ms);
        CHECK(server.count_containing("send-key") == 1);
    }

    // Timeout is per command: a slow response fails that command
    // (without resend), and the next command reconnects.
    {
        FakeQmp server(sock_path("timeout"));
        server.handler = [](const std::string& line, bool&) {
            if (line.find("slow-cmd") != std::string::npos)
                std::this_thread::sleep_for(600ms);
            return std::string("{\"return\":{}}");
        };
        CHECK(server.start());
        CHECK(!QmpUnixClient(server.path).execute("{\"execute\":\"slow-cmd\"}", resp, 200));
        CHECK(server.count_containing("slow-cmd") == 1);
        CHECK(QmpUnixClient(server.path).execute("{\"execute\":\"query-status\"}", resp));
        CHECK(server.accepts == 2);
    }

    // Idle expiry: after a few idle seconds the connection is
    // closed so another process can use QEMU's single QMP slot;
    // the next command here reconnects.
    {
        FakeQmp server(sock_path("idle"));
        CHECK(server.start());
        CHECK(QmpUnixClient(server.path).execute("{\"execute\":\"query-status\"}", resp));
        CHECK(server.accepts == 1);
        std::this_thread::sleep_for(3800ms);
        CHECK(QmpUnixClient(server.path).execute("{\"execute\":\"query-status\"}", resp));
        CHECK(server.accepts == 2);
        CHECK(server.count_containing("qmp_capabilities") == 2);
    }

    if (failures) {
        std::cerr << failures << " QMP persistent-connection check(s) failed.\n";
        return 1;
    }
    std::cout << "QMP persistent connection: reuse, reconnect, no-resend, "
                 "capabilities retry, error sync and per-command timeout OK.\n";
    return 0;
}
#endif
