#pragma once
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

struct server_context;
struct server_routes;
struct common_params;

namespace llm {

// What one streamed chunk carried.
struct chunk {
    std::string content;    // answer text
    std::string reasoning;  // thinking text
};

// Statistics of one finished request, from the engine's own timings.
struct timings {
    int prompt_tokens = 0;        // tokens read in this request (cache hits excluded)
    int cached_tokens = 0;        // tokens reused from the prompt cache
    double prompt_per_s = 0;
    int predicted_tokens = 0;
    double predicted_per_s = 0;
    int draft_tokens = 0;         // tokens proposed by the drafters
    int draft_accepted = 0;
};

// The model, loaded in this process. llama.cpp's server core runs here; requests go straight to its route handlers,
// so nothing listens on a network port.
class host {
public:
    host();
    ~host();
    host(const host &) = delete;
    host & operator=(const host &) = delete;

    // args use llama-server's syntax (see engine_args). Blocks until the model is loaded. Empty string means OK.
    std::string load(const std::vector<std::string> & args, const std::string & chat_template, bool verbose = false);

    // One OpenAI-style chat request (`body` is its JSON). Calls on_chunk for every streamed piece; return false from
    // it, or true from should_stop, to stop early. Empty string means OK, else the error text.
    std::string chat(const std::string & body, const std::function<bool(const chunk &)> & on_chunk,
                     const std::function<bool()> & should_stop, timings * out_timings = nullptr);

    // One chat request answered in full (no streaming): the OpenAI response JSON, with tool calls already parsed by
    // the engine. Returns false and the error text in `out` on failure.
    bool complete(const std::string & body, const std::function<bool()> & should_stop, std::string & out);

private:
    std::string prepare(const std::string & body) const;

    // The Qwen4 chat template takes reasoning_effort only from xhigh, high, low and off, and raises when
    // enable_thinking disagrees with it; requests are translated to that form (see prepare).
    bool effort_levels_ = false;
    std::unique_ptr<common_params> params_;
    std::unique_ptr<server_context> ctx_;
    std::unique_ptr<server_routes> routes_;
    std::thread loop_;
};

// JSON string literal for s (quotes included), for building request bodies.
std::string json_str(const std::string & s);

}  // namespace llm
