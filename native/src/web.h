#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// Web access for the model: search, page text, library versions. HTTPS through the operating system's own client
// (WinHTTP on Windows) or libcurl elsewhere, so nothing extra ships with llm.
namespace llm::web {

struct response {
    int status = 0;          // HTTP status; 0 when the request failed
    std::string body;        // at most max_bytes
    std::string final_url;   // after redirects
    std::string content_type;
    std::string error;       // set when status is 0
    std::string location;    // stream(): the target of a redirect
    int64_t length = -1;     // stream(): Content-Length, -1 when not sent
};

// A GET that hands the body to on_data piece by piece; on_data returns false to stop. Redirects are not followed: a
// 3xx comes back with `location` set, so the caller decides which headers go to the next host. timeout_s applies to
// each wait for data, not to the whole transfer. on_start gets the status of a 2xx reply before its first byte (206 for
// a Range request the server honours); only 2xx bodies reach on_data, others go to the response's body.
using data_fn = std::function<bool(const char * data, size_t n)>;
using start_fn = std::function<void(int status)>;
response stream(const std::string & url, const std::vector<std::string> & headers, const data_fn & on_data,
                const start_fn & on_start = {}, int timeout_s = 60);

// GET, or POST when post_body is not empty (as application/x-www-form-urlencoded unless a header says otherwise).
response request(const std::string & url, const std::string & post_body = "",
                 const std::vector<std::string> & headers = {}, size_t max_bytes = 1500000, int timeout_s = 15);

struct hit {
    std::string title, url, snippet;
};

// DuckDuckGo's HTML search. Error text in *error when it fails.
std::vector<hit> search(const std::string & query, int max_results, std::string * error = nullptr);

// A page as clean text (Markdown-like). With `focus`, the blocks that mention its words come first, within max_chars.
// Returns "" and sets *error on failure.
std::string fetch_text(const std::string & url, const std::string & focus, size_t max_chars, std::string * final_url,
                       std::string * error);

// Latest release (or tags) of a GitHub repository given as owner/repo or a name to search for.
std::string library_info(const std::string & name, std::string * error);

// HTML to readable text; exposed for tests.
std::string html_to_text(const std::string & html);

// The OpenAI "tools" entries for web_search, fetch_page and check_library.
const std::string & tools_schema();

// Runs one of those tools. `log` gets a one-line note of what was looked up.
std::string run_tool(const std::string & name, const std::string & args_json, std::string & log);

bool available();  // false when this build has no HTTP client

}  // namespace llm::web
