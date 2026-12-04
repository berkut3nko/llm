#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

// Text and file helpers that the vault, the backlog and the daily note share. Internal: not part of vault.h.
namespace llm::vault::detail {

inline std::string to_utf8(const std::filesystem::path & p) {
    const std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}

inline std::filesystem::path from_utf8(const std::string & s) {
    return std::filesystem::path(std::u8string(s.begin(), s.end()));
}

// The whole file into *out; false when it cannot be opened. Reads to the end, also past a size that grew meanwhile.
inline bool read_into(const std::filesystem::path & p, std::string * out) {
    out->clear();
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::error_code ec;
    const auto size = std::filesystem::file_size(p, ec);
    size_t chunk = ec || size == 0 ? 65536 : size_t(size) + 1;  // +1: the first read sees the end of the file
    for (;;) {
        const size_t at = out->size();
        out->resize(at + chunk);
        f.read(out->data() + at, std::streamsize(chunk));
        out->resize(at + size_t(f.gcount()));
        if (!f) break;
        chunk = 65536;
    }
    return true;
}

inline std::string read_file(const std::filesystem::path & p) {
    std::string s;
    read_into(p, &s);
    return s;
}

// Writes the text to a temporary file in the same folder and renames it over the target, so a reader (Obsidian, a
// second llm process) never sees half a note. When the rename fails (a reader holds the target open), the target is
// written in place.
inline bool write_atomic(const std::filesystem::path & p, const std::string & text) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    // A name of its own for each write: two writers of one note never share a temporary file.
    static std::atomic<unsigned> counter{0};
    const std::filesystem::path tmp =
        p.parent_path() / from_utf8(".llm-" + to_utf8(p.filename()) + "." +
                                    std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "." +
                                    std::to_string(counter++) + ".tmp");
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f << text;
        f.flush();
        if (!f) {
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }
    std::filesystem::rename(tmp, p, ec);
    if (!ec) return true;
    std::filesystem::remove(tmp, ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << text;
    return bool(f);
}

// Writes only when the text differs: Obsidian reloads and re-indexes a note on every write.
inline bool write_if_changed(const std::filesystem::path & p, const std::string & text) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(p, ec)) {
        const auto size = std::filesystem::file_size(p, ec);
        if ((ec || size == text.size()) && read_file(p) == text) return true;  // another size cannot hold the same text
    }
    return write_atomic(p, text);
}

inline std::string trim(const std::string & s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace((unsigned char)s[b])) ++b;
    while (e > b && std::isspace((unsigned char)s[e - 1])) --e;
    return s.substr(b, e - b);
}

// Lines without their end: a "\r" before the "\n" is dropped.
inline std::vector<std::string> split_lines(const std::string & s) {
    std::vector<std::string> out;
    for (size_t b = 0; b < s.size();) {
        size_t e = s.find('\n', b);
        if (e == std::string::npos) e = s.size();
        size_t end = e;
        if (end > b && s[end - 1] == '\r') --end;
        out.emplace_back(s, b, end - b);
        b = e + 1;
    }
    return out;
}

inline std::vector<std::string> split(const std::string & s, char sep) {
    std::vector<std::string> out;
    size_t b = 0;
    for (size_t e; (e = s.find(sep, b)) != std::string::npos; b = e + 1) out.push_back(s.substr(b, e - b));
    out.push_back(s.substr(b));
    return out;
}

// Cuts at most max bytes without splitting a UTF-8 sequence.
inline std::string cut(const std::string & s, size_t max) {
    if (s.size() <= max) return s;
    size_t n = max;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    return s.substr(0, n);
}

// Cuts a long text at a line end and says how much was left out.
inline std::string cut_lines(const std::string & s, size_t max, const std::string & rest_hint) {
    if (s.size() <= max) return s;
    size_t n = s.rfind('\n', max);
    if (n == std::string::npos || n < max / 2) n = max;
    return cut(s, n) + "\n[cut at " + std::to_string(n) + " of " + std::to_string(s.size()) + " characters; " +
           rest_hint + "]";
}

// A name that Obsidian accepts as a file name and a link target.
inline std::string clean_name(const std::string & s, size_t max) {
    std::string out;
    for (char c : s) {
        if (static_cast<unsigned char>(c) < 0x20 || std::string_view("\\/:*?\"<>|#^[]").find(c) != std::string::npos)
            c = ' ';
        if (c == ' ' && (out.empty() || out.back() == ' ')) continue;
        out += c;
    }
    out = cut(out, max);
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
    return out.empty() ? "untitled" : out;
}

// Text that may stand in a [[link|alias]].
inline std::string clean_alias(std::string s) {
    for (char & c : s)
        if (c == '|') c = '/';
        else if (c == '[' || c == ']') c = c == '[' ? '(' : ')';
    return s;
}

inline std::string yaml_str(const std::string & s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        if (c == '\n' || c == '\r') c = ' ';
        out += c;
    }
    return out + "\"";
}

// The text of a front matter value: a double-quoted value as yaml_str writes it, else the value as it stands.
inline std::string yaml_value(const std::string & raw) {
    const std::string v = trim(raw);
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
        std::string out;
        for (size_t i = 1; i + 1 < v.size(); ++i) {
            if (v[i] == '\\' && i + 2 < v.size() && (v[i + 1] == '\\' || v[i + 1] == '"')) ++i;
            out += v[i];
        }
        return out;
    }
    if (v.size() >= 2 && v.front() == '\'' && v.back() == '\'') return v.substr(1, v.size() - 2);
    return v;
}

// A code fence longer than any run of backticks in the text, so the text cannot close it.
inline std::string fence_for(const std::string & text) {
    size_t run = 0, longest = 0;
    for (char c : text) {
        run = c == '`' ? run + 1 : 0;
        longest = std::max(longest, run);
    }
    return std::string(std::max<size_t>(3, longest + 1), '`');
}

inline std::string now_text(const char * fmt) {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[64];
    std::strftime(buf, sizeof buf, fmt, &tm);
    return buf;
}

// The text of a date n days before `date` ("YYYY-MM-DD", local time).
inline std::string date_minus(const std::string & date, int days) {
    std::tm tm{};
    if (date.size() != 10 || std::sscanf(date.c_str(), "%d-%d-%d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday) != 3) return date;
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
    tm.tm_hour = 12;  // noon: a day shift never crosses a date line at a daylight saving change
    tm.tm_mday -= days;
    std::mktime(&tm);
    char buf[16];
    std::strftime(buf, sizeof buf, "%Y-%m-%d", &tm);
    return buf;
}

inline std::string folder_name(const std::filesystem::path & p) {
    std::filesystem::path q = p;
    if (!q.has_filename()) q = q.parent_path();
    return to_utf8(q.filename());
}

}  // namespace llm::vault::detail
