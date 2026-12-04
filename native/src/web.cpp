#include "web.h"

#include "server-common.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <regex>
#include <set>
#include <sstream>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winhttp.h>
#elif defined(LLM_HAVE_CURL)
#include <curl/curl.h>
#endif

namespace llm::web {

static const char * USER_AGENT =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0 Safari/537.36";

// ------------------------------------------------------------------ HTTP

#if defined(_WIN32)

static std::wstring widen(const std::string & s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), w.data(), n);
    return w;
}

static std::string narrow(const std::wstring & w) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

bool available() { return true; }

response request(const std::string & url, const std::string & post_body, const std::vector<std::string> & headers,
                 size_t max_bytes, int timeout_s) {
    response r;
    const std::wstring wurl = widen(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof uc;
    wchar_t host[256] = {}, path[4096] = {};
    uc.lpszHostName = host;
    uc.dwHostNameLength = DWORD(std::size(host));
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = DWORD(std::size(path));
    wchar_t extra[4096] = {};
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = DWORD(std::size(extra));
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc)) {
        r.error = "not a valid URL: " + url;
        return r;
    }
    HINTERNET ses = WinHttpOpen(widen(USER_AGENT).c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) {
        r.error = "the HTTP client did not start";
        return r;
    }
    const int ms = timeout_s * 1000;
    WinHttpSetTimeouts(ses, ms, ms, ms, ms);
    // No compressed transfer: DuckDuckGo answers a search that accepts gzip with a 202 bot page.
    HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
    const std::wstring target = std::wstring(path) + extra;
    HINTERNET req = con ? WinHttpOpenRequest(con, post_body.empty() ? L"GET" : L"POST", target.c_str(), nullptr,
                                             WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                             uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0)
                        : nullptr;
    std::wstring hdrs = L"Accept: text/html,application/xhtml+xml,application/json;q=0.9,*/*;q=0.8\r\n"
                        L"Accept-Language: en-US,en;q=0.9\r\n";
    bool has_ctype = false;
    for (const auto & h : headers) {
        hdrs += widen(h) + L"\r\n";
        if (h.rfind("Content-Type:", 0) == 0) has_ctype = true;
    }
    if (!post_body.empty() && !has_ctype) hdrs += L"Content-Type: application/x-www-form-urlencoded\r\n";
    const BOOL sent = req && WinHttpSendRequest(req, hdrs.c_str(), DWORD(-1L),
                                               post_body.empty() ? WINHTTP_NO_REQUEST_DATA : (LPVOID)post_body.data(),
                                               DWORD(post_body.size()), DWORD(post_body.size()), 0) &&
                      WinHttpReceiveResponse(req, nullptr);
    if (!sent) {
        r.error = "request failed (Windows error " + std::to_string(GetLastError()) + ")";
    } else {
        DWORD status = 0, len = sizeof status;
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                            &status, &len, WINHTTP_NO_HEADER_INDEX);
        r.status = int(status);
        wchar_t ct[512] = {};
        DWORD ctlen = sizeof ct;
        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX, ct, &ctlen,
                                WINHTTP_NO_HEADER_INDEX))
            r.content_type = narrow(ct);
        wchar_t fin[4096] = {};
        DWORD finlen = sizeof fin;
        r.final_url = WinHttpQueryOption(req, WINHTTP_OPTION_URL, fin, &finlen) ? narrow(fin) : url;
        for (;;) {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(req, &avail) || avail == 0) break;
            const size_t take = std::min<size_t>(avail, max_bytes - r.body.size());
            std::string chunk(take, '\0');
            DWORD got = 0;
            if (!WinHttpReadData(req, chunk.data(), DWORD(take), &got) || got == 0) break;
            r.body.append(chunk.data(), got);
            if (r.body.size() >= max_bytes) break;
        }
    }
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return r;
}

static std::string query_header(HINTERNET req, DWORD which) {
    DWORD len = 0;
    WinHttpQueryHeaders(req, which, WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &len, WINHTTP_NO_HEADER_INDEX);
    if (len == 0) return "";
    std::wstring w(len / sizeof(wchar_t) + 1, L'\0');
    if (!WinHttpQueryHeaders(req, which, WINHTTP_HEADER_NAME_BY_INDEX, w.data(), &len, WINHTTP_NO_HEADER_INDEX))
        return "";
    w.resize(len / sizeof(wchar_t));
    return narrow(w);
}

response stream(const std::string & url, const std::vector<std::string> & headers, const data_fn & on_data,
                const start_fn & on_start, int timeout_s) {
    response r;
    const std::wstring wurl = widen(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof uc;
    uc.dwHostNameLength = uc.dwUrlPathLength = uc.dwExtraInfoLength = DWORD(-1);  // pointers into wurl
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc)) {
        r.error = "not a valid URL: " + url;
        return r;
    }
    const std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
    const std::wstring target = std::wstring(uc.lpszUrlPath, uc.dwUrlPathLength) +
                                std::wstring(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    HINTERNET ses = WinHttpOpen(widen(USER_AGENT).c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) {
        r.error = "the HTTP client did not start";
        return r;
    }
    const int ms = timeout_s * 1000;
    WinHttpSetTimeouts(ses, ms, ms, ms, ms);
    HINTERNET con = WinHttpConnect(ses, host.c_str(), uc.nPort, 0);
    HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", target.c_str(), nullptr, WINHTTP_NO_REFERER,
                                             WINHTTP_DEFAULT_ACCEPT_TYPES,
                                             uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0)
                        : nullptr;
    if (req) {
        DWORD off = WINHTTP_DISABLE_REDIRECTS;
        WinHttpSetOption(req, WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof off);
    }
    std::wstring hdrs;
    for (const auto & h : headers) hdrs += widen(h) + L"\r\n";
    const BOOL sent = req &&
                      WinHttpSendRequest(req, hdrs.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : hdrs.c_str(),
                                         hdrs.empty() ? 0 : DWORD(-1L), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                      WinHttpReceiveResponse(req, nullptr);
    if (!sent) {
        r.error = "request failed (Windows error " + std::to_string(GetLastError()) + ")";
    } else {
        DWORD status = 0, len = sizeof status;
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                            &status, &len, WINHTTP_NO_HEADER_INDEX);
        r.status = int(status);
        r.location = query_header(req, WINHTTP_QUERY_LOCATION);
        if (const std::string cl = query_header(req, WINHTTP_QUERY_CONTENT_LENGTH); !cl.empty())
            r.length = std::strtoll(cl.c_str(), nullptr, 10);
        r.final_url = url;
        const bool ok = r.status >= 200 && r.status < 300;  // other bodies (an error page) go to r.body
        if (ok && on_start) on_start(r.status);
        std::vector<char> buf(1 << 20);
        for (;;) {
            DWORD got = 0;
            if (!WinHttpReadData(req, buf.data(), DWORD(buf.size()), &got)) {
                r.error = "the transfer broke off (Windows error " + std::to_string(GetLastError()) + ")";
                break;
            }
            if (got == 0) break;
            if (ok ? !on_data(buf.data(), got) : (r.body.append(buf.data(), got), r.body.size() > 65536)) break;
        }
    }
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return r;
}

#elif defined(LLM_HAVE_CURL)

bool available() { return true; }

namespace {
struct sink {
    std::string * body;
    size_t max;
};
size_t on_data(char * p, size_t size, size_t n, void * user) {
    auto * s = static_cast<sink *>(user);
    const size_t len = size * n;
    const size_t take = std::min(len, s->max - std::min(s->max, s->body->size()));
    s->body->append(p, take);
    return take == len ? len : 0;  // returning less stops the transfer at the cap
}
}  // namespace

response request(const std::string & url, const std::string & post_body, const std::vector<std::string> & headers,
                 size_t max_bytes, int timeout_s) {
    static const bool inited = curl_global_init(CURL_GLOBAL_DEFAULT) == 0;
    response r;
    CURL * c = inited ? curl_easy_init() : nullptr;
    if (!c) {
        r.error = "the HTTP client did not start";
        return r;
    }
    sink s{&r.body, max_bytes};
    curl_slist * list = curl_slist_append(nullptr, "Accept: text/html,application/xhtml+xml,application/json;q=0.9,*/*;q=0.8");
    list = curl_slist_append(list, "Accept-Language: en-US,en;q=0.9");
    for (const auto & h : headers) list = curl_slist_append(list, h.c_str());
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 8L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, long(timeout_s));
    curl_easy_setopt(c, CURLOPT_USERAGENT, USER_AGENT);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, list);
    // No compressed transfer: DuckDuckGo answers a search that accepts gzip with a 202 bot page.
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_data);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &s);
    if (!post_body.empty()) curl_easy_setopt(c, CURLOPT_POSTFIELDS, post_body.c_str());
    const CURLcode rc = curl_easy_perform(c);
    if (rc != CURLE_OK && !(rc == CURLE_WRITE_ERROR && r.body.size() >= max_bytes)) {
        r.error = curl_easy_strerror(rc);
    } else {
        long status = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
        r.status = int(status);
        char * eff = nullptr;
        curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
        r.final_url = eff ? eff : url;
        char * ct = nullptr;
        curl_easy_getinfo(c, CURLINFO_CONTENT_TYPE, &ct);
        if (ct) r.content_type = ct;
    }
    curl_slist_free_all(list);
    curl_easy_cleanup(c);
    return r;
}

namespace {
struct stream_ctx {
    CURL * c;
    const data_fn * fn;
    const start_fn * start;
    std::string * body;  // other bodies (an error page) go here
    bool started = false;
};
size_t on_stream(char * p, size_t size, size_t n, void * user) {
    auto * x = static_cast<stream_ctx *>(user);
    long status = 0;
    curl_easy_getinfo(x->c, CURLINFO_RESPONSE_CODE, &status);
    if (status >= 200 && status < 300) {
        if (!x->started && *x->start) (*x->start)(int(status));
        x->started = true;
        return (*x->fn)(p, size * n) ? size * n : 0;
    }
    x->body->append(p, size * n);
    return x->body->size() > 65536 ? 0 : size * n;
}
}  // namespace

response stream(const std::string & url, const std::vector<std::string> & headers, const data_fn & on_data,
                const start_fn & on_start, int timeout_s) {
    static const bool inited = curl_global_init(CURL_GLOBAL_DEFAULT) == 0;
    response r;
    CURL * c = inited ? curl_easy_init() : nullptr;
    if (!c) {
        r.error = "the HTTP client did not start";
        return r;
    }
    curl_slist * list = nullptr;
    for (const auto & h : headers) list = curl_slist_append(list, h.c_str());
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, long(timeout_s));
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);  // a stall of timeout_s seconds ends the transfer
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, long(timeout_s));
    curl_easy_setopt(c, CURLOPT_USERAGENT, USER_AGENT);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, list);
    stream_ctx ctx{c, &on_data, &on_start, &r.body};
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_stream);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &ctx);
    const CURLcode rc = curl_easy_perform(c);
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    r.status = int(status);
    r.final_url = url;
    char * loc = nullptr;
    curl_easy_getinfo(c, CURLINFO_REDIRECT_URL, &loc);
    if (loc) r.location = loc;
    curl_off_t cl = -1;
    curl_easy_getinfo(c, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &cl);
    r.length = int64_t(cl);
    if (rc != CURLE_OK && rc != CURLE_WRITE_ERROR) r.error = curl_easy_strerror(rc);
    if (r.status == 0 && r.error.empty()) r.error = "no response";
    curl_slist_free_all(list);
    curl_easy_cleanup(c);
    return r;
}

#else

bool available() { return false; }

response request(const std::string &, const std::string &, const std::vector<std::string> &, size_t, int) {
    response r;
    r.error = "this build of llm has no web access (built without libcurl)";
    return r;
}

response stream(const std::string &, const std::vector<std::string> &, const data_fn &, const start_fn &, int) {
    response r;
    r.error = "this build of llm has no web access (built without libcurl)";
    return r;
}

#endif

// ------------------------------------------------------------------ HTML

static std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return s;
}

static void append_utf8(std::string & out, unsigned cp) {
    if (cp < 0x80) out += char(cp);
    else if (cp < 0x800) { out += char(0xC0 | (cp >> 6)); out += char(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) { out += char(0xE0 | (cp >> 12)); out += char(0x80 | ((cp >> 6) & 0x3F)); out += char(0x80 | (cp & 0x3F)); }
    else { out += char(0xF0 | (cp >> 18)); out += char(0x80 | ((cp >> 12) & 0x3F)); out += char(0x80 | ((cp >> 6) & 0x3F)); out += char(0x80 | (cp & 0x3F)); }
}

static std::string decode_entities(const std::string & s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') { out += s[i]; continue; }
        const size_t semi = s.find(';', i);
        if (semi == std::string::npos || semi - i > 10) { out += s[i]; continue; }
        const std::string e = s.substr(i + 1, semi - i - 1);
        if (!e.empty() && e[0] == '#') {
            const unsigned cp = (e.size() > 1 && (e[1] == 'x' || e[1] == 'X')) ? unsigned(std::strtoul(e.c_str() + 2, nullptr, 16))
                                                                              : unsigned(std::strtoul(e.c_str() + 1, nullptr, 10));
            if (cp) append_utf8(out, cp);
        } else if (e == "amp") out += '&';
        else if (e == "lt") out += '<';
        else if (e == "gt") out += '>';
        else if (e == "quot") out += '"';
        else if (e == "apos" || e == "#39") out += '\'';
        else if (e == "nbsp") out += ' ';
        else { out += s.substr(i, semi - i + 1); }
        i = semi;
    }
    return out;
}

std::string html_to_text(const std::string & html) {
    static const std::set<std::string> skip = {"script", "style", "noscript", "svg", "nav", "footer", "aside", "form",
                                               "button", "iframe", "head"};
    static const std::set<std::string> block = {"p", "div", "section", "article", "br", "tr", "blockquote", "hr", "ul",
                                                "ol", "table", "main", "header"};
    std::string out;
    int skip_depth = 0;
    bool in_pre = false;
    std::string text;
    auto flush = [&] {
        if (text.empty()) return;
        std::string t = decode_entities(text);
        text.clear();
        if (skip_depth > 0) return;
        if (in_pre) { out += t; return; }
        std::string c;
        bool space = false;
        for (char ch : t) {
            if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') { space = true; continue; }
            if (space && !c.empty()) c += ' ';
            if (space && c.empty() && !out.empty() && out.back() != '\n' && out.back() != ' ') c += ' ';
            space = false;
            c += ch;
        }
        if (space && !c.empty()) c += ' ';
        out += c;
    };
    for (size_t i = 0; i < html.size();) {
        if (html[i] != '<') { text += html[i++]; continue; }
        if (html.compare(i, 4, "<!--") == 0) {
            const size_t end = html.find("-->", i + 4);
            i = end == std::string::npos ? html.size() : end + 3;
            continue;
        }
        const size_t end = html.find('>', i);
        if (end == std::string::npos) break;
        flush();
        std::string tag = html.substr(i + 1, end - i - 1);
        i = end + 1;
        const bool closing = !tag.empty() && tag[0] == '/';
        if (closing) tag = tag.substr(1);
        size_t n = 0;
        while (n < tag.size() && (std::isalnum((unsigned char)tag[n]))) ++n;
        const std::string name = lower(tag.substr(0, n));
        if (skip.count(name)) {
            if (closing) skip_depth = std::max(0, skip_depth - 1);
            else if (tag.empty() || tag.back() != '/') skip_depth++;
            continue;
        }
        if (skip_depth > 0) continue;
        if (name == "pre") { in_pre = !closing; out += "\n```\n"; continue; }
        if (name == "code" && !in_pre) { out += '`'; continue; }
        if (name.size() == 2 && name[0] == 'h' && name[1] >= '1' && name[1] <= '4') {
            out += closing ? "\n" : "\n\n" + std::string(size_t(name[1] - '0'), '#') + " ";
            continue;
        }
        if (name == "li" && !closing) { out += "\n- "; continue; }
        if ((name == "td" || name == "th") && !closing) { out += " | "; continue; }
        if (block.count(name)) out += '\n';
    }
    flush();
    // Trim lines, keep at most one empty line in a row.
    std::stringstream ss(out);
    std::string line, result;
    int blank = 0;
    while (std::getline(ss, line)) {
        while (!line.empty() && (line.back() == ' ' || line.back() == '\r')) line.pop_back();
        if (line.find_first_not_of(' ') == std::string::npos) {
            if (++blank <= 1 && !result.empty()) result += '\n';
            continue;
        }
        blank = 0;
        result += line + '\n';
    }
    return result;
}

// ------------------------------------------------------------------ search, fetch, libraries

static std::string url_encode(const std::string & s) {
    std::string out;
    char buf[4];
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += char(c);
        else if (c == ' ') out += '+';
        else { std::snprintf(buf, sizeof buf, "%%%02X", c); out += buf; }
    }
    return out;
}

static std::string url_decode(const std::string & s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) { out += char(std::strtol(s.substr(i + 1, 2).c_str(), nullptr, 16)); i += 2; }
        else if (s[i] == '+') out += ' ';
        else out += s[i];
    }
    return out;
}

static std::string strip_tags(const std::string & s) {
    std::string out;
    bool in_tag = false;
    for (char c : s) {
        if (c == '<') in_tag = true;
        else if (c == '>') in_tag = false;
        else if (!in_tag) out += c;
    }
    std::string t = decode_entities(out);
    std::string c;
    bool sp = false;
    for (char ch : t) {
        if (std::isspace((unsigned char)ch)) { sp = !c.empty(); continue; }
        if (sp) c += ' ';
        sp = false;
        c += ch;
    }
    return c;
}

std::vector<hit> search(const std::string & query, int max_results, std::string * error) {
    std::vector<hit> hits;
    const response r = request("https://html.duckduckgo.com/html/", "q=" + url_encode(query),
                               {"Referer: https://html.duckduckgo.com/"});
    if (r.status != 200) {
        if (error) *error = r.status ? "search answered HTTP " + std::to_string(r.status) : r.error;
        return hits;
    }
    // Each result: <a class="result__a" href="...">title</a> ... <a class="result__snippet" ...>snippet</a>
    static const std::regex title_re(R"re(<a[^>]*class="[^"]*result__a[^"]*"[^>]*href="([^"]+)"[^>]*>([\s\S]*?)</a>)re");
    static const std::regex snippet_re(R"re(class="[^"]*result__snippet[^"]*"[^>]*>([\s\S]*?)</(?:a|div|span)>)re");
    auto it = std::sregex_iterator(r.body.begin(), r.body.end(), title_re);
    for (; it != std::sregex_iterator() && int(hits.size()) < max_results; ++it) {
        std::string href = decode_entities((*it)[1].str());
        if (const size_t u = href.find("uddg="); u != std::string::npos) {
            href = url_decode(href.substr(u + 5, href.find('&', u) - (u + 5)));
        } else if (href.rfind("//", 0) == 0) {
            href = "https:" + href;
        }
        if (href.find("duckduckgo.com/y.js") != std::string::npos) continue;  // advertisement
        hit h{strip_tags((*it)[2].str()), href, ""};
        const auto rest_begin = r.body.begin() + ((*it).position(0) + (*it).length(0));
        std::smatch sm;
        if (std::regex_search(rest_begin, r.body.end(), sm, snippet_re)) h.snippet = strip_tags(sm[1].str());
        if (!h.title.empty()) hits.push_back(std::move(h));
    }
    if (hits.empty() && error) *error = "no results";
    return hits;
}

// With a focus, the blocks with the most focus words first, then in page order, up to max_chars.
static std::string relevant(const std::string & text, const std::string & focus, size_t max_chars) {
    if (text.size() <= max_chars || focus.empty()) {
        return text.size() <= max_chars ? text : text.substr(0, max_chars) + "\n...[cut]";
    }
    std::vector<std::string> terms;
    std::stringstream fs(lower(focus));
    for (std::string w; fs >> w;) if (w.size() >= 2) terms.push_back(w);
    std::vector<std::string> blocks;
    size_t start = 0;
    while (start < text.size()) {
        size_t end = text.find("\n\n", start);
        if (end == std::string::npos) end = text.size();
        if (end > start) blocks.push_back(text.substr(start, end - start));
        start = end + 2;
    }
    std::vector<std::pair<int, size_t>> scored;
    for (size_t i = 0; i < blocks.size(); ++i) {
        const std::string l = lower(blocks[i]);
        int score = (blocks[i].rfind("#", 0) == 0 || l.find("```") != std::string::npos) ? 2 : 0;
        for (const auto & t : terms)
            for (size_t p = l.find(t); p != std::string::npos; p = l.find(t, p + t.size())) ++score;
        scored.emplace_back(score, i);
    }
    std::stable_sort(scored.begin(), scored.end(), [](auto & a, auto & b) { return a.first > b.first; });
    std::vector<size_t> chosen;
    size_t used = 0;
    for (const auto & [score, i] : scored) {
        if (score == 0 && !chosen.empty()) break;
        if (used + blocks[i].size() + 2 > max_chars) continue;
        chosen.push_back(i);
        used += blocks[i].size() + 2;
    }
    if (chosen.empty()) return text.substr(0, max_chars) + "\n...[cut]";
    std::sort(chosen.begin(), chosen.end());
    std::string out;
    for (size_t i : chosen) out += blocks[i] + "\n\n";
    return out;
}

std::string fetch_text(const std::string & url_in, const std::string & focus, size_t max_chars, std::string * final_url,
                       std::string * error) {
    std::string url = url_in;
    static const std::regex blob(R"(^https?://github\.com/([^/]+/[^/]+)/blob/(.+)$)");
    std::smatch m;
    if (std::regex_match(url, m, blob)) url = "https://raw.githubusercontent.com/" + m[1].str() + "/" + m[2].str();
    const response r = request(url);
    if (r.status < 200 || r.status >= 300) {
        if (error) *error = r.status ? "HTTP " + std::to_string(r.status) + " for " + url : r.error;
        return "";
    }
    if (final_url) *final_url = r.final_url;
    const std::string head = lower(r.body.substr(0, 1500));
    const bool is_html = r.content_type.find("html") != std::string::npos || head.find("<html") != std::string::npos ||
                         head.find("<!doctype") != std::string::npos;
    return relevant(is_html ? html_to_text(r.body) : r.body, focus, max_chars);
}

std::string library_info(const std::string & name, std::string * error) {
    const std::vector<std::string> gh = {"Accept: application/vnd.github+json"};
    std::string repo = name;
    if (repo.find('/') == std::string::npos) {
        const response s = request("https://api.github.com/search/repositories?q=" + url_encode(name) + "&per_page=1", "", gh);
        const json j = json::parse_no_throw(s.body);
        if (s.status != 200 || j.is_discarded() || !j.contains("items") || j.at("items").empty()) {
            if (error) *error = "no GitHub repository found for " + name;
            return "";
        }
        repo = j.at("items").at(size_t(0)).value("full_name", std::string());
    }
    std::string out = "Repository: https://github.com/" + repo + "\n";
    const response rel = request("https://api.github.com/repos/" + repo + "/releases/latest", "", gh);
    const json rj = json::parse_no_throw(rel.body);
    if (rel.status == 200 && !rj.is_discarded()) {
        std::string notes = rj.value("body", std::string());
        if (notes.size() > 2500) notes = notes.substr(0, 2500) + "\n...[cut]";
        out += "Latest release: " + rj.value("tag_name", std::string()) + " (" + rj.value("published_at", std::string()) +
               ")\n" + notes;
        return out;
    }
    const response tags = request("https://api.github.com/repos/" + repo + "/tags?per_page=6", "", gh);
    const json tj = json::parse_no_throw(tags.body);
    if (tags.status == 200 && !tj.is_discarded() && tj.is_array()) {
        out += "No releases; latest tags:";
        for (size_t i = 0; i < tj.size(); ++i) out += " " + tj.at(i).value("name", std::string());
        return out + "\n";
    }
    if (error) *error = "GitHub answered HTTP " + std::to_string(rel.status) + " for " + repo;
    return "";
}

// ------------------------------------------------------------------ tools for the model

const std::string & tools_schema() {
    static const std::string s = R"([
{"type":"function","function":{"name":"web_search","description":"Search the web (DuckDuckGo). Use for current versions, package names, install steps, docs, error messages.","parameters":{"type":"object","properties":{"query":{"type":"string"},"max_results":{"type":"integer","description":"1-8, default 5"}},"required":["query"]}}},
{"type":"function","function":{"name":"fetch_page","description":"A web page as clean text; focus keywords pick the relevant parts.","parameters":{"type":"object","properties":{"url":{"type":"string"},"focus":{"type":"string"}},"required":["url"]}}},
{"type":"function","function":{"name":"check_library","description":"Latest release, date and release notes of a library or GitHub repository (owner/repo or a name).","parameters":{"type":"object","properties":{"name":{"type":"string"}},"required":["name"]}}}
])";
    return s;
}

std::string run_tool(const std::string & name, const std::string & args_json, std::string & log) {
    const json a = json::parse_no_throw(args_json.empty() ? "{}" : args_json);
    auto str = [&](const char * k) { return !a.is_discarded() && a.contains(k) && a.at(k).is_string() ? a.at(k).get<std::string>() : std::string(); };
    std::string err;
    if (name == "web_search") {
        const std::string q = str("query");
        int n = 5;
        if (!a.is_discarded() && a.contains("max_results") && a.at("max_results").is_number()) n = std::clamp(a.at("max_results").get<int>(), 1, 8);
        log = "search: " + q;
        json out = json::array();
        for (const auto & h : search(q, n, &err)) out.push_back(json{{"title", h.title}, {"url", h.url}, {"snippet", h.snippet}});
        return out.empty() ? "search failed: " + err : out.dump();
    }
    if (name == "fetch_page") {
        const std::string url = str("url");
        log = "fetch: " + url;
        std::string final_url;
        const std::string text = fetch_text(url, str("focus"), 4500, &final_url, &err);
        return text.empty() ? "fetch failed: " + err : "URL: " + final_url + "\n\n" + text;
    }
    if (name == "check_library") {
        log = "library: " + str("name");
        const std::string info = library_info(str("name"), &err);
        return info.empty() ? "lookup failed: " + err : info;
    }
    log = "unknown tool " + name;
    return "No tool named " + name + ".";
}

}  // namespace llm::web
