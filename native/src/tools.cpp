#include "tools.h"

#include "proc.h"
#include "server-common.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <optional>
#include <regex>
#include <set>
#include <sstream>

namespace fs = std::filesystem;

namespace llm::tools {

namespace {

const std::set<std::string> CODE_EXTS = {
    ".c", ".cc", ".cpp", ".cxx", ".cppm", ".ixx", ".h", ".hh", ".hpp", ".hxx", ".inl", ".py", ".cs", ".java", ".kt",
    ".ts", ".tsx", ".js", ".jsx", ".go", ".rs", ".swift", ".glsl", ".hlsl", ".slang", ".vert", ".frag", ".comp"};
const std::set<std::string> SKIP_DIRS = {".git", "node_modules", "__pycache__", ".venv", "venv", ".cache", ".idea",
                                          ".vs"};

std::string ext_of(const fs::path & p) {
    std::string e = p.extension().string();
    std::transform(e.begin(), e.end(), e.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return e;
}

bool read_file(const fs::path & p, std::string & out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

bool write_file(const fs::path & p, const std::string & data) {
    std::error_code ec;
    if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << data;
    return bool(f);
}

std::vector<std::string> split_lines(const std::string & s) {
    std::vector<std::string> lines;
    size_t start = 0;
    while (start <= s.size()) {
        const size_t nl = s.find('\n', start);
        if (nl == std::string::npos) {
            if (start < s.size()) lines.push_back(s.substr(start));
            break;
        }
        std::string ln = s.substr(start, nl - start);
        if (!ln.empty() && ln.back() == '\r') ln.pop_back();
        lines.push_back(std::move(ln));
        start = nl + 1;
    }
    return lines;
}

size_t count_of(const std::string & hay, const std::string & needle) {
    if (needle.empty()) return 0;
    size_t n = 0;
    for (size_t pos = hay.find(needle); pos != std::string::npos; pos = hay.find(needle, pos + needle.size())) ++n;
    return n;
}

bool looks_binary(const std::string & data) {
    const size_t zero = data.find('\0');
    return zero != std::string::npos && zero < 8192;
}

// Lines that start a type, a namespace or a function: an outline instead of a whole long file.
std::string outline(const std::vector<std::string> & lines) {
    static const std::regex decl(
        R"(^\s{0,8}(?:(?:export|public|private|protected|internal|static|inline|virtual|async|pub|override|abstract|sealed|partial|template\s*<[^>]*>)\s+)*)"
        R"((?:class|struct|enum|union|namespace|interface|def|fn|func|function|impl|trait|module|record)\b)");
    static const std::regex func(R"(^[A-Za-z_][\w:<>,~\*&\s]*[\s\*&]~?[A-Za-z_][\w:~]*\s*\([^;]*$)");
    static const std::regex control(R"(^\s*(if|for|while|switch|return|else|do|case|catch)\b)");
    std::string out;
    int n = 0;
    for (size_t i = 0; i < lines.size() && n < 40; ++i) {
        const std::string & l = lines[i];
        if (l.size() > 300 || std::regex_search(l, control)) continue;
        if (std::regex_search(l, decl) || std::regex_search(l, func)) {
            std::string t = l.substr(l.find_first_not_of(" \t"));
            if (t.size() > 100) t = t.substr(0, 100) + "...";
            out += "L" + std::to_string(i + 1) + ": " + t + "\n";
            ++n;
        }
    }
    return out;
}

// A real heredoc (<<EOF, <<-'EOF', << "X"), not a here-string (<<<) or a C++ stream operator in quotes.
bool is_heredoc(const std::string & cmd) {
    static const std::regex re(R"((^|[^<])<<-?[ \t]*\\?(['"]?)([A-Za-z_][\w.-]*)\2)");
    std::smatch m;
    std::string::const_iterator from = cmd.begin();
    while (std::regex_search(from, cmd.end(), m, re)) {
        const size_t at = size_t(m.position(0) + (from - cmd.begin()));
        const size_t op = cmd.find("<<", at);
        if (op + 2 < cmd.size() && cmd[op + 2] == '<') { from = cmd.begin() + long(op + 3); continue; }
        // The delimiter must close the heredoc on a later line of its own.
        const std::string delim = m[3].str();
        for (const auto & line : split_lines(cmd.substr(op))) {
            std::string t = line;
            t.erase(0, t.find_first_not_of(" \t"));
            if (t == delim) return true;
        }
        from = cmd.begin() + long(op + 2);
    }
    return false;
}

std::regex glob_regex(const std::string & glob) {
    std::string re = "^";
    for (size_t i = 0; i < glob.size(); ++i) {
        const char c = glob[i];
        if (c == '*') {
            if (i + 1 < glob.size() && glob[i + 1] == '*') {
                const bool slash = i + 2 < glob.size() && glob[i + 2] == '/';
                re += slash ? "(?:.*/)?" : ".*";
                i += slash ? 2 : 1;
            } else {
                re += "[^/]*";
            }
        } else if (c == '?') re += "[^/]";
        else if (c == '{') re += "(?:";
        else if (c == '}') re += ")";
        else if (c == ',') re += "|";
        else if (std::string(".+()^$|[]\\").find(c) != std::string::npos) { re += '\\'; re += c; }
        else re += c;
    }
    return std::regex(re + "$", std::regex::icase);
}

}  // namespace

toolbox::toolbox(fs::path repo, const perm::policy & policy, const std::atomic<bool> & stop)
    : repo_(std::move(repo)), policy_(policy), stop_(stop) {}

const std::string & toolbox::schema() {
    static const std::string s = R"([
{"type":"function","function":{"name":"Read","description":"Read a file. Lines come numbered. Long code files: pass offset and limit (a whole-file read of more than 240 lines returns an outline instead).","parameters":{"type":"object","properties":{"file_path":{"type":"string"},"offset":{"type":"integer","description":"first line, 1-based"},"limit":{"type":"integer","description":"number of lines"}},"required":["file_path"]}}},
{"type":"function","function":{"name":"Edit","description":"Replace old_string with new_string in a file you have read. old_string must match exactly once (whitespace included) unless replace_all is true.","parameters":{"type":"object","properties":{"file_path":{"type":"string"},"old_string":{"type":"string"},"new_string":{"type":"string"},"replace_all":{"type":"boolean"}},"required":["file_path","old_string","new_string"]}}},
{"type":"function","function":{"name":"Write","description":"Create a new file, or replace a short one. Existing files over 150 lines are changed with Edit only.","parameters":{"type":"object","properties":{"file_path":{"type":"string"},"content":{"type":"string"}},"required":["file_path","content"]}}},
{"type":"function","function":{"name":"Glob","description":"Find files by name pattern, e.g. src/**/*.cpp. Newest first.","parameters":{"type":"object","properties":{"pattern":{"type":"string"},"path":{"type":"string"}},"required":["pattern"]}}},
{"type":"function","function":{"name":"Grep","description":"Search file contents with a regular expression. output_mode: files_with_matches (default), content (matching lines with numbers), count.","parameters":{"type":"object","properties":{"pattern":{"type":"string"},"path":{"type":"string"},"glob":{"type":"string"},"output_mode":{"type":"string","enum":["files_with_matches","content","count"]},"-i":{"type":"boolean"}},"required":["pattern"]}}},
{"type":"function","function":{"name":"Bash","description":"Run a shell command at the repository root. Each call starts at the root again. timeout in milliseconds (default 120000, at most 3600000).","parameters":{"type":"object","properties":{"command":{"type":"string"},"timeout":{"type":"integer"}},"required":["command"]}}}
])";
    return s;
}

fs::path toolbox::resolve(const std::string & p) const {
    fs::path path(p);
    if (path.is_relative()) path = repo_ / path;
    return path.lexically_normal();
}

std::string toolbox::rel(const fs::path & p) const {
    std::error_code ec;
    const fs::path r = fs::relative(p, repo_, ec);
    const std::string s = (ec || r.empty() || r.string().rfind("..", 0) == 0) ? p.string() : r.generic_string();
    return s;
}

result toolbox::call(const std::string & name, const std::string & args_json) {
    const json a = json::parse_no_throw(args_json.empty() ? "{}" : args_json);
    if (a.is_discarded() || !a.is_object()) {
        return {"The arguments are not a valid JSON object; nothing was run. Send the call again with valid JSON. "
                "If the call wrote a long file, write it in parts (Write the first part, then Edit to add the rest).",
                true};
    }
    auto s = [&](const char * k) { return a.contains(k) && a.at(k).is_string() ? a.at(k).get<std::string>() : std::string(); };
    auto n = [&](const char * k, long d) { return a.contains(k) && !a.at(k).is_string() && !a.at(k).is_null() ? a.at(k).get<long>() : d; };
    auto b = [&](const char * k) { return a.contains(k) && a.at(k).is_boolean() && a.at(k).get<bool>(); };
    try {
        if (name == "Read") return read(s("file_path"), n("offset", 0), n("limit", 0));
        if (name == "Edit") return edit(s("file_path"), s("old_string"), s("new_string"), b("replace_all"));
        if (name == "Write") return write(s("file_path"), s("content"));
        if (name == "Glob") return glob(s("pattern"), s("path"));
        if (name == "Grep") return grep(s("pattern"), s("path"), s("glob"), s("output_mode"), b("-i"));
        if (name == "Bash") return shell(s("command"), int(n("timeout", 120000)));
    } catch (const std::exception & e) {
        return {std::string("The tool failed: ") + e.what(), true};
    }
    return {"No tool named " + name + ". The tools are Read, Edit, Write, Glob, Grep and Bash.", true};
}

result toolbox::read(const std::string & path, long offset, long limit) {
    if (path.empty()) return {"file_path is required.", true};
    const fs::path p = resolve(path);
    std::error_code ec;
    if (!fs::is_regular_file(p, ec)) return {"File does not exist: " + rel(p), true};
    std::string data;
    if (!read_file(p, data)) return {"Cannot read " + rel(p), true};
    if (looks_binary(data)) return {rel(p) + " is a binary file.", true};
    const auto lines = split_lines(data);
    if (offset <= 0 && limit <= 0 && CODE_EXTS.count(ext_of(p)) && int(lines.size()) > FULL_READ_MAX_LINES) {
        // Whole long files cost minutes of prompt reading on a local model; read the part that matters.
        return {rel(p) + " has " + std::to_string(lines.size()) + " lines; a whole-file read is not done. Read a "
                "range with offset and limit. Outline:\n" + outline(lines), true};
    }
    const long first = std::max(1L, offset);
    const long count = limit > 0 ? limit : READ_DEFAULT_LINES;
    std::string out;
    char num[16];
    for (long i = first; i <= long(lines.size()) && i < first + count; ++i) {
        std::string l = lines[size_t(i - 1)];
        if (l.size() > 2000) l = l.substr(0, 2000) + "...";
        std::snprintf(num, sizeof num, "%6ld\t", i);
        out += num + l + "\n";
    }
    if (out.empty()) out = "(no lines in that range; the file has " + std::to_string(lines.size()) + " lines)";
    else if (first + count <= long(lines.size()))
        out += "(" + std::to_string(lines.size() - size_t(first + count - 1)) + " more lines)";
    seen_[p.string()] = fs::last_write_time(p, ec);
    return {out};
}

result toolbox::edit(const std::string & path, const std::string & old_s, const std::string & new_s, bool all) {
    if (path.empty()) return {"file_path is required.", true};
    const fs::path p = resolve(path);
    std::error_code ec;
    if (!fs::is_regular_file(p, ec)) {
        if (old_s.empty()) return write(path, new_s);
        return {"File does not exist: " + rel(p) + ". Create it with Write.", true};
    }
    const auto it = seen_.find(p.string());
    if (it == seen_.end()) return {"Read " + rel(p) + " before editing it.", true};
    if (it->second != fs::last_write_time(p, ec)) return {rel(p) + " changed since you read it. Read it again.", true};
    if (old_s == new_s) return {"old_string and new_string are the same; nothing to change.", true};
    std::string data;
    if (!read_file(p, data)) return {"Cannot read " + rel(p), true};
    std::string o = old_s, nw = new_s;
    if (data.find("\r\n") != std::string::npos && o.find('\r') == std::string::npos) {
        // The file uses CRLF; the model writes LF. Match and write in the file's own style.
        auto crlf = [](std::string s) {
            std::string r;
            for (char c : s) { if (c == '\n') r += '\r'; r += c; }
            return r;
        };
        o = crlf(o);
        nw = crlf(nw);
    }
    const size_t n = count_of(data, o);
    if (n == 0) return {"String to replace not found in " + rel(p) + ". Read the lines again and copy them exactly.", true};
    if (n > 1 && !all)
        return {"old_string occurs " + std::to_string(n) + " times in " + rel(p) + ". Add more surrounding lines to "
                "make it unique, or set replace_all.", true};
    size_t pos = 0, done = 0;
    while ((pos = data.find(o, pos)) != std::string::npos) {
        data.replace(pos, o.size(), nw);
        pos += nw.size();
        ++done;
        if (!all) break;
    }
    if (!write_file(p, data)) return {"Cannot write " + rel(p), true};
    seen_[p.string()] = fs::last_write_time(p, ec);
    std::string msg = "Edited " + rel(p) + (done > 1 ? " (" + std::to_string(done) + " places)." : ".");
    if (const std::string err = syntax_check(p); !err.empty()) msg += "\n" + err;
    return {msg};
}

result toolbox::write(const std::string & path, const std::string & content) {
    if (path.empty()) return {"file_path is required.", true};
    const fs::path p = resolve(path);
    std::error_code ec;
    const std::string r = rel(p);
    const bool own_space = r.rfind(".scratch/", 0) == 0 || p.filename().string().rfind(".llm-", 0) == 0;
    if (fs::is_regular_file(p, ec) && !own_space) {
        std::string old;
        read_file(p, old);
        const size_t lines = std::count(old.begin(), old.end(), '\n');
        if (lines > size_t(MAX_REWRITE_LINES) || old.size() > MAX_REWRITE_BYTES) {
            return {"Not written: this would rewrite all of " + r + " (" + std::to_string(lines) + " lines). Change it "
                    "with Edit on the lines that change. Whole-file output is slow and gets cut off at the output limit.",
                    true};
        }
    }
    if (!write_file(p, content)) return {"Cannot write " + r, true};
    seen_[p.string()] = fs::last_write_time(p, ec);
    std::string msg = "Wrote " + r + ".";
    if (const std::string err = syntax_check(p); !err.empty()) msg += "\n" + err;
    return {msg};
}

// Files under root, respecting .gitignore when root is in a git work tree.
static std::vector<fs::path> list_files(const fs::path & root, const std::atomic<bool> & stop) {
    std::vector<fs::path> out;
    if (!proc::which("git").empty()) {
        const auto r = proc::run({"git", "-C", root.string(), "ls-files", "-co", "--exclude-standard"}, root, 30000, &stop,
                                 32 * 1024 * 1024);
        if (r.exit_code == 0) {
            for (const auto & l : split_lines(r.output)) if (!l.empty()) out.push_back(root / l);
            return out;
        }
    }
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator() && !stop; it.increment(ec)) {
        if (ec) break;
        if (it->is_directory(ec) && SKIP_DIRS.count(it->path().filename().string())) {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_regular_file(ec)) out.push_back(it->path());
    }
    return out;
}

result toolbox::glob(const std::string & pattern, const std::string & path) {
    if (pattern.empty()) return {"pattern is required.", true};
    const fs::path root = path.empty() ? repo_ : resolve(path);
    const std::regex re = glob_regex(pattern);
    std::vector<std::pair<fs::file_time_type, std::string>> hits;
    std::error_code ec;
    for (const auto & f : list_files(root, stop_)) {
        const std::string r = fs::relative(f, root, ec).generic_string();
        if (std::regex_match(r, re) || std::regex_match(f.filename().string(), re)) {
            hits.emplace_back(fs::last_write_time(f, ec), rel(f));
        }
    }
    std::sort(hits.begin(), hits.end(), [](auto & x, auto & y) { return x.first > y.first; });
    if (hits.empty()) return {"No files found."};
    std::string out;
    for (size_t i = 0; i < hits.size() && i < 200; ++i) out += hits[i].second + "\n";
    if (hits.size() > 200) out += "(" + std::to_string(hits.size() - 200) + " more; narrow the pattern)\n";
    return {out};
}

result toolbox::grep(const std::string & pattern, const std::string & path, const std::string & glob_s,
                     const std::string & mode, bool icase) {
    if (pattern.empty()) return {"pattern is required.", true};
    std::regex re;
    try {
        re = std::regex(pattern, icase ? std::regex::ECMAScript | std::regex::icase : std::regex::ECMAScript);
    } catch (const std::regex_error & e) {
        return {std::string("Invalid regular expression: ") + e.what(), true};
    }
    const fs::path start = path.empty() ? repo_ : resolve(path);
    std::error_code ec;
    std::vector<fs::path> files = fs::is_regular_file(start, ec) ? std::vector<fs::path>{start} : list_files(start, stop_);
    std::optional<std::regex> gre;
    if (!glob_s.empty()) gre = glob_regex(glob_s);
    const std::string m = mode.empty() ? "files_with_matches" : mode;
    std::string out;
    size_t lines_out = 0, files_hit = 0;
    for (const auto & f : files) {
        if (stop_) break;
        if (gre && !std::regex_match(f.filename().string(), *gre) &&
            !std::regex_match(fs::relative(f, start, ec).generic_string(), *gre))
            continue;
        if (fs::file_size(f, ec) > 2 * 1024 * 1024) continue;
        std::string data;
        if (!read_file(f, data) || looks_binary(data)) continue;
        const auto lines = split_lines(data);
        size_t hits = 0;
        for (size_t i = 0; i < lines.size(); ++i) {
            if (!std::regex_search(lines[i], re)) continue;
            ++hits;
            if (m == "content" && lines_out < 250) {
                std::string l = lines[i].size() > 300 ? lines[i].substr(0, 300) + "..." : lines[i];
                out += rel(f) + ":" + std::to_string(i + 1) + ":" + l + "\n";
                ++lines_out;
            }
            if (m == "files_with_matches") break;
        }
        if (!hits) continue;
        ++files_hit;
        if (m == "files_with_matches" && files_hit <= 250) out += rel(f) + "\n";
        if (m == "count") out += rel(f) + ":" + std::to_string(hits) + "\n";
    }
    if (out.empty()) return {"No matches found."};
    if (m == "content" && lines_out >= 250) out += "(output stopped at 250 lines; narrow the search)\n";
    return {out};
}

result toolbox::shell(const std::string & command, int timeout_ms) {
    if (command.find_first_not_of(" \t\r\n") == std::string::npos) return {"command is required.", true};
    if (!policy_.allowed(perm::action::shell)) {
        return {"Not run: the user has not allowed shell commands. Use the file tools, or report what needs to run.", true};
    }
    if (is_heredoc(command)) {
        return {"Not run: heredocs (<<EOF) are not used here. Create a file with Write, change one with Edit, and put "
                "helper scripts in .scratch/ and run them from there.", true};
    }
    std::string denied;
    for (perm::action a : perm::classify(command)) {
        if (policy_.allowed(a)) continue;
        for (const auto & i : perm::all())
            if (i.a == a) denied += std::string(denied.empty() ? "" : "; ") + i.label;
    }
    if (!denied.empty()) {
        return {"Not run: the user has not allowed this: " + denied + ". Do the task another way, or finish and report "
                "that this step needs the user.", true};
    }
    const int t = std::clamp(timeout_ms, 1000, 3600000);
    const auto r = proc::run(proc::shell_argv(command), repo_, t, &stop_, 30000);
    std::string out = r.output;
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    if (r.exit_code == -1) return {"The shell could not start: " + out, true};
    if (r.timed_out) return {out + "\nTIMEOUT after " + std::to_string(t / 1000) + " s; the command was stopped.", true};
    if (r.stopped) return {out + "\n(stopped by the user)", true};
    if (r.exit_code != 0) return {"Exit code " + std::to_string(r.exit_code) + "\n" + out, true};
    return {out.empty() ? "(no output)" : out};
}

// A quick check right after a change, so a broken edit shows one turn earlier. Only where it is reliable without the
// project's build system: Python, and C/C++ in a folder without one.
std::string toolbox::syntax_check(const fs::path & p) const {
    const std::string e = ext_of(p);
    std::vector<std::string> argv;
    if (e == ".py") {
        fs::path py = proc::which("python3");
        if (py.empty()) py = proc::which("python");
        if (py.empty()) return "";
        argv = {py.string(), "-c", "import ast,sys; ast.parse(open(sys.argv[1], encoding='utf-8').read(), sys.argv[1])",
                p.string()};
    } else if (e == ".c" || e == ".cc" || e == ".cpp" || e == ".cxx") {
        std::error_code ec;
        for (const char * b : {"CMakeLists.txt", "Makefile", "meson.build", "BUILD", "BUILD.bazel", "build.ninja"})
            if (fs::exists(repo_ / b, ec)) return "";
        const bool c = e == ".c";
        fs::path cc = proc::which(c ? "gcc" : "g++");
        if (cc.empty()) cc = proc::which(c ? "clang" : "clang++");
        if (cc.empty()) return "";
        argv = {cc.string(), c ? "-std=c17" : "-std=c++20", "-fsyntax-only", "-I", p.parent_path().string(), p.string()};
    } else {
        return "";
    }
    std::atomic<bool> never{false};
    const auto r = proc::run(argv, repo_, 60000, &never, 8000);
    if (r.exit_code == 0 || r.timed_out || r.exit_code == -1) return "";
    // A header the compiler cannot find is a missing include path, not a broken edit.
    if (r.output.find("error:") != std::string::npos && r.output.find("file not found") == std::string::npos &&
        r.output.find("No such file or directory") == std::string::npos) {
        std::string first;
        int n = 0;
        for (const auto & l : split_lines(r.output)) { if (n++ >= 15) break; first += l + "\n"; }
        return "Syntax check failed after this change:\n" + first;
    }
    if (e == ".py") return "Syntax check failed after this change:\n" + r.output;
    return "";
}

}  // namespace llm::tools
