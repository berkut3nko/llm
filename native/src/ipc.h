#pragma once
#include <filesystem>
#include <string>

// Local IPC between llm processes over a Unix domain socket (Linux, and Windows 10 1803 and later). The socket lives
// in a folder only this user can open, and nothing listens on a network port.
//
// Protocol: one JSON object per line in each direction.
//   request   {"op":"chat","body":"<OpenAI chat request JSON as a string>"}  |  {"op":"status"}  |  {"op":"stop"}
//   replies   {"c":"answer text"} {"r":"reasoning text"} ... then {"done":true,"timings":{...}} or {"error":"..."}
// The owner serves one request at a time; a client that closes its socket stops its request.

namespace llm::ipc {

// $XDG_RUNTIME_DIR/llm/llm.sock on Linux (falls back to ~/.cache/llm), %LOCALAPPDATA%\llm\llm.sock on Windows.
// A non-empty model_key names a second model's socket: llm-<model_key>.sock.
std::filesystem::path socket_path(const std::string & model_key = "");

// A connected stream socket. Moves only; closes on destruction.
class conn {
public:
    conn() = default;
    explicit conn(long long fd) : fd_(fd) {}
    conn(conn && o) noexcept : fd_(o.fd_) { o.fd_ = -1; }
    conn & operator=(conn && o) noexcept;
    ~conn();

    bool valid() const { return fd_ >= 0; }
    bool send_line(const std::string & line);   // appends '\n'
    bool recv_line(std::string & line);         // false at end of stream or on error
    bool peer_closed();                         // true when the other side has gone (non-blocking check)
    void set_recv_timeout(int milliseconds);    // recv_line gives up after this long; 0: no limit

private:
    long long fd_ = -1;
    std::string buf_;
};

class listener {
public:
    ~listener();
    // Binds the socket path. Returns an error text, empty when listening. A stale socket file is replaced; a live
    // owner makes this fail with "busy".
    std::string listen(const std::filesystem::path & path);
    conn accept();
    void close();

private:
    long long fd_ = -1;
    std::filesystem::path path_;
};

conn connect(const std::filesystem::path & path);

bool net_init();  // WSAStartup on Windows; no-op elsewhere

}  // namespace llm::ipc
