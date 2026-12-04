#include "ipc.h"

#include "dirs.h"

#include <cstdlib>
#include <cstring>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <afunix.h>
#include <windows.h>
using sock_t = SOCKET;
static void close_sock(long long fd) { closesocket(SOCKET(fd)); }
#else
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
using sock_t = int;
static void close_sock(long long fd) { ::close(int(fd)); }
#endif

namespace fs = std::filesystem;

namespace llm::ipc {

bool net_init() {
#if defined(_WIN32)
    static bool ok = [] {
        WSADATA d;
        return WSAStartup(MAKEWORD(2, 2), &d) == 0;
    }();
    return ok;
#else
    return true;
#endif
}

fs::path socket_path(const std::string & model_key) {
    return dirs::runtime() / (model_key.empty() ? std::string("llm.sock") : "llm-" + model_key + ".sock");
}

static bool make_addr(const fs::path & path, sockaddr_un & addr) {
    std::memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    const std::string p = path.string();
    if (p.size() >= sizeof addr.sun_path) return false;
    std::memcpy(addr.sun_path, p.c_str(), p.size());
    return true;
}

conn & conn::operator=(conn && o) noexcept {
    if (this != &o) {
        if (fd_ >= 0) close_sock(fd_);
        fd_ = o.fd_;
        buf_ = std::move(o.buf_);
        o.fd_ = -1;
    }
    return *this;
}

conn::~conn() {
    if (fd_ >= 0) close_sock(fd_);
}

bool conn::send_line(const std::string & line) {
    std::string out = line + "\n";
    size_t done = 0;
    while (done < out.size()) {
        const int n = ::send(sock_t(fd_), out.data() + done, int(out.size() - done), 0);
        if (n <= 0) return false;
        done += size_t(n);
    }
    return true;
}

bool conn::recv_line(std::string & line) {
    for (;;) {
        const size_t nl = buf_.find('\n');
        if (nl != std::string::npos) {
            line = buf_.substr(0, nl);
            buf_.erase(0, nl + 1);
            return true;
        }
        char tmp[65536];
        const int n = ::recv(sock_t(fd_), tmp, int(sizeof tmp), 0);
        if (n <= 0) return false;
        buf_.append(tmp, size_t(n));
    }
}

void conn::set_recv_timeout(int ms) {
    if (fd_ < 0) return;
#if defined(_WIN32)
    const DWORD t = DWORD(ms);
    setsockopt(SOCKET(fd_), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&t), sizeof t);
#else
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    setsockopt(int(fd_), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
#endif
}

bool conn::peer_closed() {
    if (fd_ < 0) return true;
#if defined(_WIN32)
    fd_set rd;
    FD_ZERO(&rd);
    FD_SET(SOCKET(fd_), &rd);
    timeval tv{0, 0};
    if (select(0, &rd, nullptr, nullptr, &tv) <= 0) return false;
#else
    pollfd p{int(fd_), POLLIN, 0};
    if (::poll(&p, 1, 0) <= 0) return false;
    if (p.revents & (POLLHUP | POLLERR)) return true;
#endif
    char c;
    const int n = ::recv(sock_t(fd_), &c, 1, MSG_PEEK);
    return n == 0;  // readable with no data: orderly close
}

listener::~listener() { close(); }

std::string listener::listen(const fs::path & path) {
    if (!net_init()) return "socket library did not start";
    if (conn probe = connect(path); probe.valid()) return "busy";  // a live owner answers
    std::error_code ec;
    fs::remove(path, ec);  // stale file from an owner that did not exit cleanly
    sockaddr_un addr;
    if (!make_addr(path, addr)) return "socket path too long: " + path.string();
    const sock_t s = ::socket(AF_UNIX, SOCK_STREAM, 0);
#if defined(_WIN32)
    if (s == INVALID_SOCKET) return "cannot create a socket";
#else
    if (s < 0) return "cannot create a socket";
#endif
    if (::bind(s, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0 || ::listen(s, 8) != 0) {
        close_sock((long long)s);
        return "cannot listen on " + path.string();
    }
    fd_ = (long long)s;
    path_ = path;
    return "";
}

conn listener::accept() {
    if (fd_ < 0) return conn();
    const sock_t c = ::accept(sock_t(fd_), nullptr, nullptr);
#if defined(_WIN32)
    if (c == INVALID_SOCKET) return conn();
#else
    if (c < 0) return conn();
#endif
    return conn((long long)c);
}

void listener::close() {
    if (fd_ >= 0) {
        // shutdown() first: on Linux, close() alone does not wake a thread blocked in accept().
#if defined(_WIN32)
        ::shutdown(sock_t(fd_), SD_BOTH);
#else
        ::shutdown(int(fd_), SHUT_RDWR);
#endif
        close_sock(fd_);
        fd_ = -1;
        std::error_code ec;
        fs::remove(path_, ec);
    }
}

conn connect(const fs::path & path) {
    if (!net_init()) return conn();
    sockaddr_un addr;
    if (!make_addr(path, addr)) return conn();
    const sock_t s = ::socket(AF_UNIX, SOCK_STREAM, 0);
#if defined(_WIN32)
    if (s == INVALID_SOCKET) return conn();
#else
    if (s < 0) return conn();
#endif
    if (::connect(s, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0) {
        close_sock((long long)s);
        return conn();
    }
    return conn((long long)s);
}

}  // namespace llm::ipc
