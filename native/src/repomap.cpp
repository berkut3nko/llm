#include "repomap.h"

#include "dirs.h"
#include "proc.h"
#include "server-common.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <unordered_map>

namespace fs = std::filesystem;

namespace llm::repo {

namespace {

const std::set<std::string> SKIP_DIRS = {
    ".git", ".hg", ".svn", "build", "builds", "out", "dist", "bin", "obj",
    ".vs", ".vscode", ".idea", "cmake-build-debug", "cmake-build-release",
    "third_party", "thirdparty", "external", "extern", "vendor", "deps", "_deps",
    "node_modules", "__pycache__", ".cache", ".scratch", ".venv"};
const std::set<std::string> IGNORED_STATE_FILES = {
    ".llm-memory.md", ".llm-pipeline-plan.md", ".llm-contract.json", ".llm-tui-state.json", ".llm-repomap-cache.json"};
const std::set<std::string> CODE_EXTS = {
    ".h", ".hh", ".hpp", ".hxx", ".inl", ".ipp", ".c", ".cc", ".cpp", ".cxx", ".cppm", ".ixx",
    ".vert", ".frag", ".comp", ".geom", ".tesc", ".tese", ".rgen", ".rmiss", ".rchit", ".rahit", ".rint", ".rcall",
    ".mesh", ".task", ".glsl", ".hlsl", ".slang", ".spv",
    ".cs", ".java", ".kt", ".ts", ".tsx", ".js", ".jsx", ".go", ".rs", ".swift",
    ".py", ".cmake"};
const std::set<std::string> BINARY_BUILD_EXTS = {".exe", ".obj", ".spv", ".o", ".a", ".so", ".dll", ".lib", ".pdb"};
const std::set<std::string> NON_SOURCE_EXTS = {".png", ".jpg", ".jpeg", ".bmp", ".gif", ".webp", ".log"};
const std::set<std::string> CONTROL_KEYWORDS = {
    "if", "for", "while", "switch", "catch", "else", "do", "return", "co_return", "co_await", "co_yield", "sizeof",
    "alignof", "decltype", "static_assert", "requires", "throw", "delete", "new"};
constexpr size_t MAX_FILE_BYTES = 400000;

std::string lower(std::string s) {
    for (auto & c : s) c = char(std::tolower((unsigned char)c));
    return s;
}

bool starts_with(const std::string & s, const std::string & p) { return s.rfind(p, 0) == 0; }

bool ends_with(const std::string & s, const std::string & p) {
    return s.size() >= p.size() && s.compare(s.size() - p.size(), p.size(), p) == 0;
}

std::string ext_of(const std::string & rel) {
    const std::string base = rel.substr(rel.find_last_of("/\\") == std::string::npos ? 0 : rel.find_last_of("/\\") + 1);
    const size_t dot = base.find_last_of('.');
    return dot == std::string::npos || dot == 0 ? "" : lower(base.substr(dot));
}

std::string base_of(const std::string & p) {
    const size_t s = p.find_last_of("/\\");
    return s == std::string::npos ? p : p.substr(s + 1);
}

bool is_word(unsigned char c) { return std::isalnum(c) || c == '_'; }

// Paths as UTF-8 text and back (C++20 gives u8string).
fs::path from_utf8(const std::string & s) { return fs::path(std::u8string(s.begin(), s.end())); }
std::string to_utf8(const fs::path & p) {
    const std::u8string u = p.generic_u8string();
    return std::string(u.begin(), u.end());
}

std::string strip(const std::string & s) {
    const size_t a = s.find_first_not_of(" \t\r\n\f\v");
    if (a == std::string::npos) return "";
    return s.substr(a, s.find_last_not_of(" \t\r\n\f\v") - a + 1);
}

std::string rstrip(const std::string & s) {
    const size_t b = s.find_last_not_of(" \t\r\n\f\v");
    return b == std::string::npos ? "" : s.substr(0, b + 1);
}

// Text as Python's text mode reads it: \r\n and a lone \r become \n.
std::string normalize_newlines(const std::string & raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\r') {
            out += '\n';
            if (i + 1 < raw.size() && raw[i + 1] == '\n') ++i;
        } else {
            out += raw[i];
        }
    }
    return out;
}

// Python's str.splitlines() for text with \n only: no empty last line for a trailing newline.
std::vector<std::string> split_lines(const std::string & s) {
    std::vector<std::string> out;
    size_t a = 0;
    while (a < s.size()) {
        const size_t e = s.find('\n', a);
        if (e == std::string::npos) { out.push_back(s.substr(a)); break; }
        out.push_back(s.substr(a, e - a));
        a = e + 1;
    }
    return out;
}

size_t utf8_length(const std::string & s) {
    size_t n = 0;
    for (unsigned char c : s) n += (c & 0xC0) != 0x80;
    return n;
}

bool read_file(const fs::path & p, std::string & out, size_t limit = SIZE_MAX) {
    std::error_code ec;
    const auto size = fs::file_size(p, ec);
    if (ec || size > limit) return false;
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::string s(size_t(size), '\0');
    f.read(s.data(), std::streamsize(size));
    s.resize(size_t(f.gcount()));
    out = normalize_newlines(s);
    return true;
}

bool ignored_rel(const std::string & rel) {
    std::string norm = rel;
    std::replace(norm.begin(), norm.end(), '\\', '/');
    norm.erase(0, norm.find_first_not_of("./") == std::string::npos ? norm.size() : norm.find_first_not_of("./"));
    if (norm.empty()) return true;
    std::vector<std::string> parts;
    std::stringstream ss(norm);
    std::string part;
    while (std::getline(ss, part, '/')) parts.push_back(part);
    if (parts.empty()) return true;
    if (IGNORED_STATE_FILES.count(parts.back())) return true;
    for (size_t i = 0; i + 1 < parts.size(); ++i) {
        const std::string & p = parts[i];
        if (SKIP_DIRS.count(p) || starts_with(p, ".") || starts_with(p, "build-") || starts_with(p, "cmake-build-"))
            return true;
        if (i > 0 && (p == "html" || p == "latex") && lower(parts[i - 1]) == "docs") return true;
    }
    return false;
}

bool skip_dir(const std::string & parent_base, const std::string & d) {
    if (SKIP_DIRS.count(d) || starts_with(d, ".")) return true;
    if (starts_with(d, "build-") || starts_with(d, "cmake-build-")) return true;
    return (d == "html" || d == "latex") && lower(parent_base) == "docs";
}

uint64_t fnv1a(const std::string & s, uint64_t h = 1469598103934665603ULL) {
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::string hex16(uint64_t h) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", (unsigned long long)h);
    return buf;
}

// ------------------------------------------------------------------------------------------------ symbols
std::string strip_comments_and_strings(const std::string & src) {
    std::string out;
    out.reserve(src.size());
    size_t i = 0;
    const size_t n = src.size();
    while (i < n) {
        const char c = src[i];
        const char nxt = i + 1 < n ? src[i + 1] : '\0';
        if (c == '/' && nxt == '/') {
            while (i < n && src[i] != '\n') { out += ' '; ++i; }
        } else if (c == '/' && nxt == '*') {
            out += "  ";
            i += 2;
            while (i < n && !(src[i] == '*' && i + 1 < n && src[i + 1] == '/')) {
                out += src[i] == '\n' ? '\n' : ' ';
                ++i;
            }
            if (i < n) { out += "  "; i += 2; }
        } else if (c == '"' || c == '\'') {
            const char quote = c;
            out += ' ';
            ++i;
            while (i < n && src[i] != quote) {
                if (src[i] == '\\' && i + 1 < n) { out += "  "; i += 2; continue; }
                out += src[i] == '\n' ? '\n' : ' ';
                ++i;
            }
            if (i < n) { out += ' '; ++i; }
        } else {
            out += c;
            ++i;
        }
    }
    return out;
}

int find_matching_brace(const std::vector<std::string> & lines, size_t start_idx) {
    int depth = 0;
    bool started = false;
    for (size_t idx = start_idx; idx < lines.size(); ++idx) {
        for (char ch : lines[idx]) {
            if (ch == '{') { ++depth; started = true; }
            else if (ch == '}') {
                --depth;
                if (started && depth <= 0) return int(idx) + 1;
            }
        }
    }
    return int(std::min(lines.size(), start_idx + 1));
}

int expand_indent(const std::string & lead) {
    int col = 0;
    for (char c : lead) col = c == '\t' ? (col / 4 + 1) * 4 : col + 1;
    return col;
}

std::vector<symbol> python_symbols(const std::string & src) {
    const auto lines = split_lines(src);
    const size_t n = lines.size();
    if (!n) return {};
    std::vector<bool> in_triple(n, false);
    std::string quote_tok;
    for (size_t idx = 0; idx < n; ++idx) {
        in_triple[idx] = !quote_tok.empty();
        const std::string & raw = lines[idx];
        size_t pos = 0;
        while (pos < raw.size()) {
            if (quote_tok.empty()) {
                if (raw[pos] == '#') break;
                const std::string three = raw.substr(pos, 3);
                if (three == "\"\"\"" || three == "'''") { quote_tok = three; pos += 3; continue; }
            } else if (raw.compare(pos, 3, quote_tok) == 0) {
                quote_tok.clear();
                pos += 3;
                continue;
            }
            ++pos;
        }
    }
    struct def { size_t idx; int indent; std::string kind, name; };
    std::vector<def> defs;
    std::vector<std::pair<int, std::string>> class_stack;
    for (size_t idx = 0; idx < n; ++idx) {
        if (in_triple[idx]) continue;
        const std::string & raw = lines[idx];
        const std::string s = strip(raw);
        if (s.empty() || s[0] == '#') continue;
        // ^([ \t]*)(async\s+def|def|class)\s+([A-Za-z_]\w*)
        size_t p = raw.find_first_not_of(" \t");
        if (p == std::string::npos) continue;
        const std::string lead = raw.substr(0, p);
        std::string kind;
        auto ws = [&](size_t q) { size_t k = q; while (k < raw.size() && std::isspace((unsigned char)raw[k])) ++k; return k; };
        if (raw.compare(p, 5, "async") == 0 && ws(p + 5) > p + 5 && raw.compare(ws(p + 5), 3, "def") == 0) {
            kind = "def";
            p = ws(p + 5) + 3;
        } else if (raw.compare(p, 3, "def") == 0) {
            kind = "def";
            p += 3;
        } else if (raw.compare(p, 5, "class") == 0) {
            kind = "class";
            p += 5;
        } else {
            continue;
        }
        const size_t q = ws(p);
        if (q == p || q >= raw.size() || !(std::isalpha((unsigned char)raw[q]) || raw[q] == '_')) continue;
        size_t e = q;
        while (e < raw.size() && is_word((unsigned char)raw[e])) ++e;
        const std::string sym = raw.substr(q, e - q);
        const int indent = expand_indent(lead);
        while (!class_stack.empty() && class_stack.back().first >= indent) class_stack.pop_back();
        if (kind == "class") {
            defs.push_back({idx, indent, "class", sym});
            class_stack.push_back({indent, sym});
        } else {
            defs.push_back({idx, indent, "fn", class_stack.empty() ? sym : class_stack.back().second + "." + sym});
        }
    }
    std::vector<symbol> out;
    for (const auto & d : defs) {
        size_t end_idx = d.idx;
        for (size_t j = d.idx + 1; j < n; ++j) {
            if (in_triple[j]) { end_idx = j; continue; }
            const std::string s = strip(lines[j]);
            if (s.empty() || s[0] == '#') continue;
            const size_t lead_end = lines[j].find_first_not_of(" \t");
            if (expand_indent(lines[j].substr(0, lead_end == std::string::npos ? lines[j].size() : lead_end)) <= d.indent)
                break;
            end_idx = j;
        }
        out.push_back({d.kind, d.name, int(d.idx) + 1, int(end_idx) + 1});
    }
    return out;
}

std::vector<symbol> cpp_symbols(const std::string & clean) {
    static const std::regex type_head(
        R"(^[ \t]*(?:export[ \t]+)?(?:template[ \t]*<[^>\n]*>[ \t]*)?(?:export[ \t]+)?)"
        R"((class|struct|enum[ \t]+class|enum|namespace)[ \t]+(?:[A-Z0-9_]+[ \t]+)?([A-Za-z_][\w:]*)\b)");
    static const std::regex export_module(R"(^[ \t]*export[ \t]+module[ \t]+([\w.]+)[ \t]*;)");
    const auto lines = split_lines(clean);
    const size_t n = lines.size();
    std::vector<symbol> syms;
    std::set<int> seen;
    for (size_t idx = 0; idx < n; ++idx) {
        std::smatch m;
        if (lines[idx].find("module") != std::string::npos && std::regex_search(lines[idx], m, export_module)) {
            const int line = int(idx) + 1;
            if (seen.insert(line).second) syms.push_back({"module", m[1].str(), line, line});
        }
    }
    for (size_t idx = 0; idx < n; ++idx) {
        const std::string & line = lines[idx];
        const std::string s = strip(line);
        if (s.empty() || s[0] == '#') continue;
        const int start_line = int(idx) + 1;
        if (seen.count(start_line)) continue;

        // 1. class / struct / enum [class] / namespace
        std::smatch mt;
        if ((line.find("class") != std::string::npos || line.find("struct") != std::string::npos ||
             line.find("enum") != std::string::npos || line.find("namespace") != std::string::npos) &&
            std::regex_search(line, mt, type_head)) {
            std::optional<size_t> brace_idx;
            const size_t mend = size_t(mt.position(0) + mt.length(0));
            for (size_t j = idx; j < std::min(n, idx + 6); ++j) {
                const std::string chunk = j == idx ? line.substr(mend) : lines[j];
                const size_t semi = chunk.find(';'), brace = chunk.find('{');
                if (brace != std::string::npos && (semi == std::string::npos || brace < semi)) { brace_idx = j; break; }
                if (semi != std::string::npos) break;
            }
            if (brace_idx) {
                seen.insert(start_line);
                std::string kind = mt[1].str();
                syms.push_back({kind, mt[2].str(), start_line, find_matching_brace(lines, *brace_idx)});
                continue;
            }
        }

        // 2. functions and methods: identifier(...) [qualifiers / -> Ret] {
        if (line.find('(') == std::string::npos) continue;
        size_t i = 0;
        while (i < line.size()) {
            const unsigned char c0 = (unsigned char)line[i];
            if (!(std::isalpha(c0) || c0 == '_' || c0 == '~')) { ++i; continue; }
            size_t j = i + 1;
            while (j < line.size() && (is_word((unsigned char)line[j]) || line[j] == ':' || line[j] == '~')) ++j;
            size_t k = j;
            while (k < line.size() && (line[k] == ' ' || line[k] == '\t')) ++k;
            if (k >= line.size() || line[k] != '(') { i = j; continue; }
            const size_t m_start = i, m_end = k + 1;
            i = m_end;
            const std::string sym = line.substr(m_start, j - m_start);
            const size_t sep = sym.rfind("::");
            const std::string short_name = sep == std::string::npos ? sym : sym.substr(sep + 2);
            if (CONTROL_KEYWORDS.count(short_name)) continue;
            const std::string prefix = rstrip(line.substr(0, m_start));
            if (prefix.empty()) continue;
            bool bad = false;
            for (const char * e : {".", "->", "=", "+", "-", "*", "/", "%", "&", "|", "^", "!", "<", ">", "?", ":", ","})
                if (ends_with(prefix, e)) { bad = true; break; }
            if (bad) continue;
            std::string lead_tok;
            {
                std::stringstream ps(prefix);
                ps >> lead_tok;
            }
            if (lead_tok == "return" || lead_tok == "co_return" || lead_tok == "co_await" || lead_tok == "co_yield" ||
                lead_tok == "throw" || lead_tok == "delete" || lead_tok == "case")
                continue;

            int depth = 0;
            std::optional<size_t> close_line, close_col;
            bool aborted = false;
            for (size_t jj = idx; jj < std::min(n, idx + 10); ++jj) {
                const std::string & lt = lines[jj];
                for (size_t ci = jj == idx ? m_end - 1 : 0; ci < lt.size(); ++ci) {
                    const char ch = lt[ci];
                    if (ch == '(') ++depth;
                    else if (ch == ')') {
                        if (--depth == 0) { close_line = jj; close_col = ci + 1; break; }
                    } else if ((ch == ';' || ch == '{' || ch == '}') && depth > 0) { aborted = true; break; }
                }
                if (aborted || close_line) break;
            }
            if (aborted || !close_line) continue;
            std::optional<size_t> body;
            for (size_t jj = *close_line; jj < std::min(n, *close_line + 5); ++jj) {
                const std::string tail = jj == *close_line ? lines[jj].substr(*close_col) : lines[jj];
                const size_t semi = tail.find(';'), brace = tail.find('{');
                if (brace != std::string::npos && (semi == std::string::npos || brace < semi)) { body = jj; break; }
                if (semi != std::string::npos) break;
            }
            if (body) {
                seen.insert(start_line);
                syms.push_back({"fn", sym, start_line, find_matching_brace(lines, *body)});
                break;
            }
        }
    }
    std::stable_sort(syms.begin(), syms.end(), [](const symbol & a, const symbol & b) { return a.start < b.start; });
    return syms;
}

// ------------------------------------------------------------------------------------------------ map helpers
std::vector<std::string> regex_all(const std::string & src, const std::regex & re, const char * must_have) {
    std::vector<std::string> out;
    for (const auto & ln : split_lines(src)) {
        if (ln.find(must_have) == std::string::npos) continue;
        std::smatch m;
        if (std::regex_search(ln, m, re)) out.push_back(m[1].str());
    }
    return out;
}

std::pair<std::set<std::string>, std::set<std::string>> focus_terms(const std::string & text) {
    static const std::regex word_re(R"([A-Za-z_][A-Za-z0-9_]{3,})");
    static const std::regex path_re(R"([\w./\\-]+\.[A-Za-z0-9]{1,6}\b|[\w-]+(?:/[\w.-]+)+)");
    static const std::set<std::string> stop = {
        "this", "that", "with", "from", "into", "file", "files", "code", "make", "sure", "then", "when", "each",
        "they", "them", "test", "tests", "should", "would", "could", "have", "will", "only", "also", "after",
        "before", "about", "there", "their", "which", "where", "what", "does", "done", "keep", "true", "false",
        "none", "null", "void", "const", "auto", "return", "static", "class", "struct", "include", "import",
        "export", "module", "main"};
    std::set<std::string> ps, ws;
    for (std::sregex_iterator it(text.begin(), text.end(), path_re), end; it != end; ++it) {
        std::string p = it->str();
        std::replace(p.begin(), p.end(), '\\', '/');
        p.erase(0, std::min(p.size(), p.find_first_not_of('@')));
        p.erase(0, std::min(p.size(), p.find_first_not_of("./")));
        p = lower(p);
        if (utf8_length(p) > 3) ps.insert(p);
    }
    for (std::sregex_iterator it(text.begin(), text.end(), word_re), end; it != end; ++it)
        if (!stop.count(lower(it->str()))) ws.insert(it->str());
    return {ps, ws};
}

std::string format_rank(double v) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.1f", v);
    return buf;
}

fs::path cache_file(const fs::path & repo, size_t max_chars) {
    return dirs::state() / "repomap" / (hex16(fnv1a(to_utf8(fs::absolute(repo)))) + "-" +
                                        std::to_string(max_chars) + ".json");
}

}  // namespace

// ------------------------------------------------------------------------------------------------ public
std::vector<std::string> files(const fs::path & repo) {
    std::vector<std::string> out;
    std::error_code ec;
    auto ls = [](const fs::path & dir, std::vector<std::string> & rels) {
        const auto r = proc::run({"git", "ls-files", "-z", "--cached", "--others", "--exclude-standard"}, dir, 60000,
                                 nullptr, 64 * 1024 * 1024);
        if (r.exit_code != 0) return false;
        size_t a = 0;
        while (a < r.output.size()) {
            size_t e = r.output.find('\0', a);
            if (e == std::string::npos) e = r.output.size();
            if (e > a) rels.push_back(r.output.substr(a, e - a));
            a = e + 1;
        }
        return true;
    };
    std::vector<std::string> rels;
    if (ls(repo, rels)) {
        // A submodule is one entry (a folder): list its own files under its path, one level deep.
        const size_t top = rels.size();
        for (size_t i = 0; i < top; ++i) {
            if (!fs::is_directory(repo / from_utf8(rels[i]), ec)) continue;
            std::vector<std::string> sub;
            std::string prefix = rels[i];
            while (!prefix.empty() && prefix.back() == '/') prefix.pop_back();
            if (ls(repo / from_utf8(prefix), sub))
                for (const auto & s : sub) rels.push_back(prefix + "/" + s);
        }
        for (const auto & rel : rels)
            if (!ignored_rel(rel) && fs::is_regular_file(repo / from_utf8(rel), ec)) out.push_back(rel);
        std::sort(out.begin(), out.end());
        return out;
    }
    for (auto it = fs::recursive_directory_iterator(repo, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) break;
        if (it->is_directory(ec)) {
            if (skip_dir(it->path().parent_path().filename().string(), it->path().filename().string()))
                it.disable_recursion_pending();
            continue;
        }
        const std::string rel = to_utf8(fs::relative(it->path(), repo, ec));
        if (!ignored_rel(rel)) out.push_back(rel);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<symbol> symbols(const std::string & source, const std::string & rel_path) {
    const std::string name = base_of(rel_path), ext = ext_of(rel_path);
    if (name == "CMakeLists.txt" || ext == ".cmake") {
        static const std::regex tgt(R"(\b(add_executable|add_library|cuda_add_library|ament_auto_add_executable)\s*\(\s*([\w${}.-]+))",
                                    std::regex::icase);
        std::vector<symbol> out;
        const auto lines = split_lines(source);
        for (size_t i = 0; i < lines.size(); ++i) {
            if (lower(lines[i]).find("add_") == std::string::npos) continue;
            std::smatch m;
            if (std::regex_search(lines[i], m, tgt)) out.push_back({m[1].str(), m[2].str(), int(i) + 1, int(i) + 1});
        }
        return out;
    }
    if (ext == ".py") return python_symbols(source);
    if (!CODE_EXTS.count(ext)) return {};
    return cpp_symbols(strip_comments_and_strings(source));
}

std::string source_hash(const fs::path & repo) {
    uint64_t h = 1469598103934665603ULL;
    std::error_code ec;
    for (const auto & rel : files(repo)) {
        const std::string base = base_of(rel), ext = ext_of(rel);
        if (IGNORED_STATE_FILES.count(base) || BINARY_BUILD_EXTS.count(ext) || NON_SOURCE_EXTS.count(ext)) continue;
        if (starts_with(rel, ".agent/") || starts_with(rel, ".scratch/")) continue;
        const fs::path p = repo / from_utf8(rel);
        const auto t = fs::last_write_time(p, ec);
        if (ec) continue;
        const auto size = fs::file_size(p, ec);
        if (ec) continue;
        h = fnv1a(rel + ":" + std::to_string((long long)t.time_since_epoch().count()) + ":" + std::to_string(size) + ";", h);
    }
    return hex16(h);
}

std::string docs_map(const fs::path & repo, size_t max_chars) {
    struct doc {
        std::string rel, title, sections;
        size_t lines = 0;
        long depth = 0;
    };
    constexpr size_t SECTIONS_MAX = 8;
    std::vector<doc> docs;
    for (const auto & rel : files(repo)) {
        const std::string ext = ext_of(rel);
        if (ext != ".md" && ext != ".markdown") continue;
        std::string text;
        if (!read_file(repo / from_utf8(rel), text, MAX_FILE_BYTES)) continue;
        doc d;
        d.rel = rel;
        d.depth = std::count(rel.begin(), rel.end(), '/');
        bool fenced = false;
        size_t sections = 0;
        for (const auto & raw : split_lines(text)) {
            ++d.lines;
            const std::string ln = rstrip(raw);
            if (starts_with(ln, "```") || starts_with(ln, "~~~")) fenced = !fenced;
            if (fenced) continue;
            if (starts_with(ln, "# ") && d.title.empty()) {
                d.title = strip(ln.substr(2));
            } else if (starts_with(ln, "## ")) {
                if (++sections <= SECTIONS_MAX) d.sections += (d.sections.empty() ? "" : "; ") + strip(ln.substr(3));
                else if (sections == SECTIONS_MAX + 1) d.sections += "; ...";
            }
        }
        docs.push_back(std::move(d));
    }
    if (docs.empty()) return "";
    std::stable_sort(docs.begin(), docs.end(), [](const doc & a, const doc & b) { return a.depth < b.depth; });

    const std::string head = "# Docs map (" + std::to_string(docs.size()) +
                             " Markdown files: lines, title, sections; Read a long file in parts with offset and limit)\n";
    // With the section headings when everything fits, else without them, else as many files as fit.
    for (const bool with_sections : {true, false}) {
        std::string out = head;
        size_t shown = 0;
        for (const auto & d : docs) {
            std::string ln = "- " + d.rel + " (" + std::to_string(d.lines) + " lines)";
            if (!d.title.empty()) ln += ": " + d.title;
            if (with_sections && !d.sections.empty()) ln += " | " + d.sections;
            if (out.size() + ln.size() + 1 > max_chars) break;
            out += ln + "\n";
            ++shown;
        }
        if (shown == docs.size()) return out;
        if (!with_sections) return out + "... (" + std::to_string(docs.size() - shown) + " more Markdown files omitted)\n";
    }
    return head;
}

std::string map(const fs::path & repo, size_t max_chars, const std::string & focus) {
    const auto [focus_paths, focus_words] = focus_terms(focus);
    const bool focused = !focus_paths.empty() || !focus_words.empty();
    const std::string hash = source_hash(repo);
    const fs::path cache = cache_file(repo, max_chars);
    if (!focused) {
        std::string text;
        if (read_file(cache, text)) {
            const json j = json::parse_no_throw(text);
            if (!j.is_discarded() && j.is_object() && j.value("hash", "") == hash && j.contains("map"))
                return j.value("map", "");
        }
    }

    const auto rels = files(repo);
    if (rels.empty()) return "(empty repository)";
    std::unordered_map<std::string, std::vector<std::string>> by_basename;
    std::vector<std::string> code_rels;
    for (const auto & rel : rels) {
        by_basename[base_of(rel)].push_back(rel);
        if (CODE_EXTS.count(ext_of(rel)) || base_of(rel) == "CMakeLists.txt") code_rels.push_back(rel);
    }

    static const std::regex include_re(R"re(^[ \t]*#[ \t]*include[ \t]*"([^"\n]+)")re");
    static const std::regex export_re(R"(^[ \t]*export[ \t]+module[ \t]+([\w.]+)[ \t]*;)");
    static const std::regex import_re(R"(^[ \t]*(?:export[ \t]+)?import[ \t]+([\w.]+)[ \t]*;)");

    std::vector<std::string> order;  // files in the order Python's dict keeps them
    std::map<std::string, std::vector<symbol>> file_symbols;
    std::map<std::string, int> file_lines;
    std::map<std::string, double> in_degree, entry_boost, focus_boost;
    std::map<std::string, std::vector<std::string>> edges;  // rel -> targets, in first-seen order
    std::vector<std::string> edge_order;
    std::map<std::string, std::string> module_providers;
    std::vector<std::pair<std::string, std::vector<std::string>>> module_imports;
    auto add_edge = [&](const std::string & from, const std::string & to) {
        if (!edges.count(from)) edge_order.push_back(from);
        auto & v = edges[from];
        if (std::find(v.begin(), v.end(), to) == v.end()) v.push_back(to);
    };

    for (const auto & rel : code_rels) {
        std::string src;
        if (!read_file(repo / from_utf8(rel), src, MAX_FILE_BYTES)) continue;
        order.push_back(rel);
        file_lines[rel] = int(std::count(src.begin(), src.end(), '\n')) + 1;
        auto syms = symbols(src, rel);
        if (base_of(rel) == "CMakeLists.txt") entry_boost[rel] += 5.0;
        for (const auto & s : syms)
            if (s.name == "main" || s.name == "__main__") { entry_boost[rel] += 4.0; break; }
        if (src.find("vkCreateInstance") != std::string::npos || src.find("vkCreateDevice") != std::string::npos)
            entry_boost[rel] += 3.0;
        file_symbols[rel] = std::move(syms);
        for (const auto & mod : regex_all(src, export_re, "module")) module_providers[mod] = rel;
        const auto imports = regex_all(src, import_re, "import");
        if (!imports.empty()) module_imports.push_back({rel, imports});
        for (const auto & inc : regex_all(src, include_re, "include")) {
            const auto it = by_basename.find(base_of(inc));
            if (it == by_basename.end()) continue;
            for (const auto & target : it->second) {
                if (target == rel) continue;
                in_degree[target] += 1;
                add_edge(rel, target);
            }
        }
    }
    for (const auto & [rel, imports] : module_imports) {
        for (const auto & mod : imports) {
            const auto it = module_providers.find(mod);
            if (it != module_providers.end() && it->second != rel) {
                in_degree[it->second] += 1;
                add_edge(rel, it->second);
            }
        }
    }

    std::vector<std::string> seeds;
    if (focused) {
        for (const auto & rel : order) {
            const std::string low = lower(rel);
            for (const auto & p : focus_paths)
                if (low == p || ends_with(low, "/" + p)) { focus_boost[rel] += 25.0; break; }
            int hits = 0;
            std::set<std::string> defined;
            for (const auto & s : file_symbols[rel]) defined.insert(s.name);
            for (const auto & d : defined) hits += focus_words.count(d) ? 1 : 0;
            if (hits) focus_boost[rel] += std::min(18.0, 6.0 * hits);
        }
        for (const auto & rel : order)
            if (focus_boost.count(rel) && focus_boost[rel] > 0) seeds.push_back(rel);
        for (const auto & rel : seeds) {
            if (edges.count(rel))
                for (const auto & dep : edges[rel]) focus_boost[dep] += 3.0;
            for (const auto & other : edge_order) {
                const auto & outs = edges[other];
                if (std::find(outs.begin(), outs.end(), rel) != outs.end()) focus_boost[other] += 2.0;
            }
        }
    }
    std::map<std::string, int> tier;
    for (const auto & [rel, b] : focus_boost)
        if (b > 0) tier[rel] = 1;
    for (const auto & rel : seeds) tier[rel] = 2;

    struct scored_file { double score; std::string rel; };
    std::vector<scored_file> scored;
    for (const auto & rel : order) {
        const double score = 1.0 + 2.0 * in_degree[rel] + 0.25 * double(file_symbols[rel].size()) + entry_boost[rel] +
                             focus_boost[rel];
        scored.push_back({score, rel});
    }
    std::stable_sort(scored.begin(), scored.end(), [&](const scored_file & a, const scored_file & b) {
        const int ta = tier.count(a.rel) ? tier[a.rel] : 0, tb = tier.count(b.rel) ? tier[b.rel] : 0;
        if (ta != tb) return ta > tb;
        if (a.score != b.score) return a.score > b.score;
        return a.rel < b.rel;
    });

    std::vector<std::string> out_lines = {"# RepoMap (" + std::to_string(order.size()) +
                                          " indexed files; use `slice <file> <symbol>` to inspect ranges)"};
    size_t used = utf8_length(out_lines[0]);
    for (const auto & f : scored) {
        const auto & syms = file_symbols[f.rel];
        std::string line = "- " + f.rel + " (L1-" + std::to_string(file_lines[f.rel]) + ", rank=" + format_rank(f.score) + ")";
        if (!syms.empty()) {
            line += ": ";
            for (size_t i = 0; i < syms.size() && i < 14; ++i)
                line += (i ? ", " : "") + syms[i].name + "[L" + std::to_string(syms[i].start) + "-" +
                        std::to_string(syms[i].end) + "]";
            if (syms.size() > 14) line += ", ...+" + std::to_string(syms.size() - 14);
        }
        if (used + utf8_length(line) + 1 > max_chars) {
            out_lines.push_back("... (" + std::to_string(scored.size() - out_lines.size() + 1) + " more files omitted)");
            break;
        }
        out_lines.push_back(line);
        used += utf8_length(line) + 1;
    }
    std::string result;
    for (size_t i = 0; i < out_lines.size(); ++i) result += (i ? "\n" : "") + out_lines[i];

    if (!focused) {
        std::error_code ec;
        fs::create_directories(cache.parent_path(), ec);
        json j = json::object();
        j["hash"] = hash;
        j["map"] = result;
        std::ofstream(cache, std::ios::binary | std::ios::trunc) << j.dump();
    }
    return result;
}

std::string slice(const fs::path & repo, const std::string & file, const std::string & target, int context_lines) {
    const fs::path full = fs::path(file).is_absolute() ? fs::path(file) : repo / from_utf8(file);
    std::string src;
    std::error_code ec;
    if (!fs::is_regular_file(full, ec) || !read_file(full, src)) return "ERROR: File not found: " + file;
    const auto lines = split_lines(src);
    const std::string rel = to_utf8(fs::relative(full, repo, ec));
    int start_ln = 0, end_ln = 0;
    std::string header;
    static const std::regex range_re(R"(^(\d+)\s*[-:]\s*(\d+)$)");
    std::smatch m;
    const std::string t = [&] {
        const size_t a = target.find_first_not_of(" \t\r\n");
        return a == std::string::npos ? std::string() : target.substr(a, target.find_last_not_of(" \t\r\n") - a + 1);
    }();
    if (std::regex_match(t, m, range_re)) {
        start_ln = std::max(1, std::stoi(m[1].str()));
        end_ln = std::min(int(lines.size()), std::stoi(m[2].str()));
        header = rel + " [L" + std::to_string(start_ln) + "-" + std::to_string(end_ln) + "]";
    } else {
        std::string joined;
        for (size_t i = 0; i < lines.size(); ++i) joined += (i ? "\n" : "") + lines[i];
        const auto syms = symbols(joined, rel);
        if (t.empty()) {  // no target: the outline, so that the next call can name a symbol or a range
            std::string avail;
            for (size_t i = 0; i < syms.size() && i < 60; ++i)
                avail += (i ? ", " : "") + syms[i].name + "[L" + std::to_string(syms[i].start) + "-" +
                         std::to_string(syms[i].end) + "]";
            if (syms.size() > 60) avail += ", ...+" + std::to_string(syms.size() - 60);
            return rel + " (" + std::to_string(lines.size()) + " lines). Symbols: " +
                   (avail.empty() ? "(no symbols indexed)" : avail) +
                   "\nGive a symbol or a line range: llm slice " + rel + " NAME, or llm slice " + rel + " 1:120";
        }
        std::vector<symbol> exact, partial;
        const std::string lt = lower(target);
        for (const auto & s : syms) {
            if (s.name == target || ends_with(s.name, "::" + target) || ends_with(s.name, "." + target)) exact.push_back(s);
            if (lower(s.name).find(lt) != std::string::npos) partial.push_back(s);
        }
        const auto & matches = exact.empty() ? partial : exact;
        if (matches.empty()) {
            std::string avail;
            for (size_t i = 0; i < syms.size() && i < 25; ++i)
                avail += (i ? ", " : "") + syms[i].name + "[L" + std::to_string(syms[i].start) + "-" +
                         std::to_string(syms[i].end) + "]";
            return "Symbol '" + target + "' not found in " + rel + ".\nAvailable symbols: " +
                   (avail.empty() ? "(no symbols indexed)" : avail);
        }
        const symbol & s = matches.front();
        start_ln = std::max(1, s.start - context_lines);
        end_ln = std::min(int(lines.size()), s.end + 1);
        header = rel + " :: " + s.kind + " " + s.name + " [L" + std::to_string(s.start) + "-" + std::to_string(s.end) + "]";
    }
    std::string out = "=== " + header + " ===";
    for (int i = start_ln; i <= end_ln; ++i) {
        char num[16];
        std::snprintf(num, sizeof num, "%4d", i);
        out += "\n" + std::string(num) + " | " + lines[size_t(i - 1)];
    }
    return out;
}

}  // namespace llm::repo
