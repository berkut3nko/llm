#include "host.h"

#include "arg.h"
#include "common.h"
#include "log.h"
#include "server-common.h"
#include "server-context.h"
#include "server-http.h"

#include <cstdio>

namespace llm {

host::host() : params_(std::make_unique<common_params>()) {}

host::~host() {
    if (ctx_) {
        ctx_->terminate();  // unblocks start_loop()
    }
    if (loop_.joinable()) {
        loop_.join();
    }
    routes_.reset();
    ctx_.reset();
    llama_backend_free();
}

std::string host::load(const std::vector<std::string> & args, const std::string & chat_template, bool verbose) {
    std::vector<char *> argv;
    argv.reserve(args.size());
    for (const auto & a : args) {
        argv.push_back(const_cast<char *>(a.c_str()));
    }
    params_->verbosity = verbose ? LOG_LEVEL_INFO : LOG_LEVEL_ERROR;  // parse applies it to the log
    common_init();
    if (!common_params_parse(int(argv.size()), argv.data(), *params_, LLAMA_EXAMPLE_SERVER)) {
        return "engine arguments were rejected";
    }
    params_->chat_template = chat_template;
    params_->use_jinja = true;

    llama_backend_init();
    llama_numa_init(params_->numa);

    ctx_ = std::make_unique<server_context>();
    routes_ = std::make_unique<server_routes>(*params_, *ctx_);  // registers callbacks that must exist before load
    if (!ctx_->load_model(*params_)) {
        return "the model could not be loaded";
    }
    routes_->update_meta(*ctx_);
    loop_ = std::thread([this] { ctx_->start_loop(); });
    return "";
}

static std::string str_or(const json & j, const char * key) {
    return j.contains(key) && j.at(key).is_string() ? j.at(key).get<std::string>() : std::string();
}

static void read_timings(const json & ev, timings * t) {
    if (!t || !ev.contains("timings") || !ev.at("timings").is_object()) {
        return;
    }
    const json & tj = ev.at("timings");
    t->prompt_tokens = tj.value("prompt_n", 0);
    t->cached_tokens = tj.value("cache_n", 0);
    t->prompt_per_s = tj.value("prompt_per_second", 0.0);
    t->predicted_tokens = tj.value("predicted_n", 0);
    t->predicted_per_s = tj.value("predicted_per_second", 0.0);
    t->draft_tokens = tj.value("draft_n", 0);
    t->draft_accepted = tj.value("draft_n_accepted", 0);
}

// One "data: {...}" event of the stream. Returns false to stop reading.
static bool handle_event(const std::string & payload, const std::function<bool(const chunk &)> & on_chunk,
                         timings * t, std::string & err) {
    if (payload == "[DONE]") {
        return false;
    }
    json ev;
    try {
        ev = json::parse(payload);
    } catch (const std::exception & e) {
        err = std::string("unreadable stream event: ") + e.what();
        return false;
    }
    if (ev.contains("error")) {
        const json & e = ev.at("error");
        err = e.is_object() ? str_or(e, "message") : e.dump();
        return false;
    }
    read_timings(ev, t);
    if (!ev.contains("choices") || !ev.at("choices").is_array() || ev.at("choices").empty()) {
        return true;
    }
    const json & c0 = ev.at("choices").at(size_t(0));
    if (!c0.contains("delta")) {
        return true;
    }
    const json & d = c0.at("delta");
    chunk ch{str_or(d, "content"), str_or(d, "reasoning_content")};
    if (ch.content.empty() && ch.reasoning.empty()) {
        return true;
    }
    return on_chunk(ch);
}

std::string host::chat(const std::string & body, const std::function<bool(const chunk &)> & on_chunk,
                       const std::function<bool()> & should_stop, timings * out_timings) {
    if (!routes_) {
        return "no model loaded";
    }
    const server_http_req req{{}, {}, "/v1/chat/completions", "", body, {}, should_stop};
    server_http_res_ptr res = routes_->post_chat_completions(req);
    if (!res) {
        return "no response";
    }
    if (res->status != 200 && !res->is_stream()) {
        try {
            const json j = json::parse(res->data);
            if (j.contains("error") && j.at("error").is_object()) {
                return str_or(j.at("error"), "message");
            }
        } catch (const std::exception &) {
        }
        return res->data;
    }
    std::string err;
    if (!res->is_stream()) {
        return "the engine did not stream the answer";
    }
    // Each next() call returns one or more complete SSE events: "data: {...}\n\n".
    std::string buf, piece;
    bool more = true;
    while (more && !should_stop()) {
        piece.clear();
        more = res->next(piece);
        buf += piece;
        size_t end;
        while ((end = buf.find("\n\n")) != std::string::npos) {
            std::string event = buf.substr(0, end);
            buf.erase(0, end + 2);
            if (event.rfind("data: ", 0) != 0) {
                continue;
            }
            if (!handle_event(event.substr(6), on_chunk, out_timings, err)) {
                more = false;
                break;
            }
        }
    }
    res->on_complete();
    return err;
}

bool host::complete(const std::string & body, const std::function<bool()> & should_stop, std::string & out) {
    if (!routes_) {
        out = "no model loaded";
        return false;
    }
    const server_http_req req{{}, {}, "/v1/chat/completions", "", body, {}, should_stop};
    server_http_res_ptr res = routes_->post_chat_completions(req);
    if (!res) {
        out = "no response";
        return false;
    }
    if (res->is_stream()) {  // the body asked for a stream; chat() reads streams
        out = "complete() needs \"stream\": false";
        return false;
    }
    res->on_complete();
    if (res->status != 200) {
        const json j = json::parse_no_throw(res->data);
        out = (!j.is_discarded() && j.contains("error") && j.at("error").is_object()) ? str_or(j.at("error"), "message")
                                                                                     : res->data;
        return false;
    }
    out = res->data;
    return true;
}

std::string json_str(const std::string & s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20) {
                    char hex[8];
                    std::snprintf(hex, sizeof hex, "\\u%04x", c);
                    out += hex;
                } else {
                    out += char(c);
                }
        }
    }
    return out + "\"";
}

}  // namespace llm
