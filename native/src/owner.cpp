#include "owner.h"

#include "ipc.h"
#include "memory.h"
#include "proc.h"
#include "resources.h"
#include "server-common.h"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <thread>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace llm {

static constexpr int OWNER_START_TIMEOUT_S = 900;  // the first load from a cold SSD can take minutes
static constexpr int WATCH_INTERVAL_S = 2;
static constexpr int LOW_MEMORY_UNLOAD_S = 10;

static std::string str_of(const json & j, const char * key) {
    return j.contains(key) && j.at(key).is_string() ? j.at(key).get<std::string>() : std::string();
}

static std::string timings_json(const timings & t) {
    char buf[320];
    std::snprintf(buf, sizeof buf,
                  R"({"prompt_n":%d,"cache_n":%d,"prompt_per_second":%.3f,"predicted_n":%d,)"
                  R"("predicted_per_second":%.3f,"draft_n":%d,"draft_n_accepted":%d})",
                  t.prompt_tokens, t.cached_tokens, t.prompt_per_s, t.predicted_tokens, t.predicted_per_s,
                  t.draft_tokens, t.draft_accepted);
    return buf;
}

fs::path socket_for(const model_files & m) { return ipc::socket_path(m.main ? "" : m.name); }

int run_owner(const model_files & m, const engine_settings & s, bool verbose, const std::atomic<bool> & interrupted) {
    ipc::listener lis;
    const fs::path sock = socket_for(m);
    if (const std::string err = lis.listen(sock); !err.empty()) {
        std::fprintf(stderr, "llm host: %s\n", err == "busy" ? "another llm already owns the model" : err.c_str());
        return err == "busy" ? 0 : 1;
    }
    engine_settings es = s;
    if (const std::string err = mem::prepare(m, es); !err.empty()) {
        std::fprintf(stderr, "llm host: %s\n", err.c_str());
        return 1;
    }
    host h;
    std::fprintf(stderr, "llm host: loading %s\n", m.weights.string().c_str());
    if (const std::string err = h.load(engine_args(m, es), chat_template_for(m), verbose); !err.empty()) {
        std::fprintf(stderr, "llm host: %s\n", err.c_str());
        return 1;
    }
    std::fprintf(stderr, "llm host: ready on %s\n", sock.string().c_str());
    std::fflush(stderr);

    // Memory watchdog. The check before loading cannot see what other programs allocate later (a build, WSL,
    // ComfyUI). Below the reserve no new request starts; below it for LOW_MEMORY_UNLOAD_S the model is unloaded,
    // which returns about 50 GB at once: a reload costs half a minute, a starved Windows freezes the machine.
    const uint64_t reserve = uint64_t(es.reserve_gb * double(mem::GiB));
    std::atomic<bool> low{false}, evict{false}, done{false};
    std::thread watchdog([&] {
        int below_s = 0;
        while (!done) {
            std::this_thread::sleep_for(std::chrono::seconds(WATCH_INTERVAL_S));
            const mem::info now = mem::query();
            low = now.available < reserve;
            below_s = low ? below_s + WATCH_INTERVAL_S : 0;
            if (below_s >= LOW_MEMORY_UNLOAD_S && !evict.exchange(true)) {
                std::fprintf(stderr, "llm host: free memory stayed below %.1f GB for %d s (%.1f GB free); unloading "
                                     "the model to protect the system\n",
                             es.reserve_gb, below_s, double(now.available) / double(mem::GiB));
                std::fflush(stderr);
                lis.close();  // wakes accept()
            }
        }
    });

    bool stopping = false;
    while (!stopping && !interrupted && !evict) {
        ipc::conn c = lis.accept();
        if (!c.valid()) {
            continue;
        }
        std::string line;
        if (!c.recv_line(line)) {
            continue;
        }
        json req;
        try {
            req = json::parse(line);
        } catch (const std::exception &) {
            c.send_line(R"({"error":"unreadable request"})");
            continue;
        }
        const std::string op = str_of(req, "op");
        if (op == "status") {
            c.send_line("{\"ready\":true,\"model\":" + json_str(m.weights.string()) + "}");
        } else if (op == "stop") {
            c.send_line(R"({"done":true})");
            stopping = true;
        } else if ((op == "chat" || op == "complete") && low) {
            c.send_line("{\"error\":" + json_str("free memory is below the " + std::to_string(int(es.reserve_gb)) +
                                                 " GB reserve; the request was not started. Close programs and try "
                                                 "again.") + "}");
        } else if (op == "chat") {
            bool gone = false;
            timings t;
            const std::string err = h.chat(
                str_of(req, "body"),
                [&](const chunk & ch) {
                    if (!ch.reasoning.empty() && !c.send_line("{\"r\":" + json_str(ch.reasoning) + "}")) gone = true;
                    if (!ch.content.empty() && !c.send_line("{\"c\":" + json_str(ch.content) + "}")) gone = true;
                    return !gone;
                },
                [&] { return gone || interrupted.load() || evict.load() || c.peer_closed(); }, &t);
            if (!gone) {
                c.send_line(err.empty() ? "{\"done\":true,\"timings\":" + timings_json(t) + "}"
                                        : "{\"error\":" + json_str(err) + "}");
            }
        } else if (op == "complete") {
            std::string out;
            const bool ok = h.complete(str_of(req, "body"),
                                       [&] { return interrupted.load() || evict.load() || c.peer_closed(); }, out);
            c.send_line(ok ? "{\"result\":" + json_str(out) + "}" : "{\"error\":" + json_str(out) + "}");
        } else {
            c.send_line("{\"error\":" + json_str("unknown op: " + op) + "}");
        }
    }
    done = true;
    watchdog.join();
    lis.close();
    std::fputs(evict ? "llm host: stopped to keep memory free for the system\n" : "llm host: stopped\n", stderr);
    return evict ? 4 : 0;
}

std::string owner_request(const std::string & op, const fs::path & sock) {
    ipc::conn c = ipc::connect(sock);
    if (!c.valid() || !c.send_line("{\"op\":" + json_str(op) + "}")) {
        return "";
    }
    std::string line;
    return c.recv_line(line) ? line : "";
}

// The owner writes why it stopped as its last "llm host:" line; earlier owners' lines come before it in the log.
static std::string closed(const owner_ref & owner) {
    std::string msg = "the model owner closed the connection";
    fs::path log = owner.sock;
    log.replace_extension(".log");
    std::ifstream f(log, std::ios::binary | std::ios::ate);
    if (!f) return msg;
    const std::streamoff size = f.tellg();
    const std::streamoff from = size > 65536 ? size - 65536 : 0;
    f.seekg(from);
    std::string text(size_t(size - from), '\0');
    f.read(text.data(), std::streamsize(text.size()));
    text.resize(size_t(f.gcount()));
    std::string last;
    for (size_t pos = 0; pos < text.size();) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(pos, end - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("llm host: ", 0) == 0) last = line.substr(10);
        pos = end + 1;
    }
    for (const char * normal : {"loading ", "ready on ", "stopped"})
        if (last.rfind(normal, 0) == 0) return msg;
    return last.empty() ? msg : msg + ": " + last;
}

static ipc::conn connect_or_start(const owner_ref & owner, const std::atomic<bool> & interrupted) {
    const fs::path & sock = owner.sock;
    if (ipc::conn c = ipc::connect(sock); c.valid()) {
        return c;
    }
    fs::path log = sock;
    log.replace_extension(".log");
    std::fprintf(stderr, "llm: loading the model in the background (log: %s)...\n", log.string().c_str());
    if (!spawn_detached(owner.start_cmd, log)) {
        return ipc::conn();
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(OWNER_START_TIMEOUT_S);
    while (std::chrono::steady_clock::now() < deadline && !interrupted) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        // The owner listens before it loads, so the request waits in the socket's queue until the model is ready.
        if (ipc::conn c = ipc::connect(sock); c.valid()) {
            return c;
        }
    }
    return ipc::conn();
}

std::string ask_owner(const std::string & body, const owner_ref & owner,
                      const std::function<bool(const chunk &)> & on_chunk, const std::atomic<bool> & interrupted,
                      timings * out_timings) {
    ipc::conn c = connect_or_start(owner, interrupted);
    if (!c.valid()) {
        return interrupted ? "interrupted" : "the model owner did not start; see the host log";
    }
    if (!c.send_line("{\"op\":\"chat\",\"body\":" + json_str(body) + "}")) {
        return closed(owner);
    }
    std::string line;
    while (!interrupted && c.recv_line(line)) {
        json ev;
        try {
            ev = json::parse(line);
        } catch (const std::exception &) {
            return "unreadable reply from the model owner";
        }
        if (ev.contains("error")) {
            return str_of(ev, "error");
        }
        if (ev.contains("done")) {
            if (out_timings && ev.contains("timings")) {
                const json & t = ev.at("timings");
                out_timings->prompt_tokens = t.value("prompt_n", 0);
                out_timings->cached_tokens = t.value("cache_n", 0);
                out_timings->prompt_per_s = t.value("prompt_per_second", 0.0);
                out_timings->predicted_tokens = t.value("predicted_n", 0);
                out_timings->predicted_per_s = t.value("predicted_per_second", 0.0);
                out_timings->draft_tokens = t.value("draft_n", 0);
                out_timings->draft_accepted = t.value("draft_n_accepted", 0);
            }
            return "";
        }
        if (!on_chunk(chunk{str_of(ev, "c"), str_of(ev, "r")})) {
            return "";  // closing the socket stops the request in the owner
        }
    }
    return interrupted ? "interrupted" : closed(owner);
}

bool complete_owner(const std::string & body, const owner_ref & owner, const std::atomic<bool> & interrupted,
                    std::string & out) {
    ipc::conn c = connect_or_start(owner, interrupted);
    if (!c.valid()) {
        out = interrupted ? "interrupted" : "the model owner did not start; see the host log";
        return false;
    }
    std::string line;
    if (!c.send_line("{\"op\":\"complete\",\"body\":" + json_str(body) + "}") || !c.recv_line(line)) {
        out = interrupted ? "interrupted" : closed(owner);
        return false;
    }
    const json ev = json::parse_no_throw(line);
    if (ev.is_discarded()) {
        out = "unreadable reply from the model owner";
        return false;
    }
    if (ev.contains("error")) {
        out = str_of(ev, "error");
        return false;
    }
    out = str_of(ev, "result");
    return true;
}

bool spawn_detached(const std::vector<std::string> & cmd, const fs::path & log) {
    return proc::spawn(cmd, {}, log) != 0;
}

}  // namespace llm
