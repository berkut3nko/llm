#include "repos.h"

#include "dirs.h"
#include "server-common.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>

namespace fs = std::filesystem;

namespace llm::repos {

namespace {

constexpr long long INDEX_TTL_S = 600;
constexpr size_t RECENT_MAX = 20;

std::string lower(std::string s) {
    for (auto & c : s) c = char(std::tolower((unsigned char)c));
    return s;
}

fs::path home() {
#if defined(_WIN32)
    const char * h = std::getenv("USERPROFILE");
#else
    const char * h = std::getenv("HOME");
#endif
    return h ? fs::path(h) : fs::path();
}

std::string to_utf8(const fs::path & p) {
    const std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}

fs::path from_utf8(const std::string & s) { return fs::path(std::u8string(s.begin(), s.end())); }

std::string name_of(const fs::path & p) {
    fs::path q = p;
    if (!q.has_filename()) q = q.parent_path();
    return to_utf8(q.filename());
}

long long now_s() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

json read_json(const fs::path & p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return json::object();
    std::stringstream ss;
    ss << f.rdbuf();
    json j = json::parse_no_throw(ss.str());
    return j.is_discarded() || !j.is_object() ? json::object() : j;
}

void write_json(const fs::path & p, const json & j) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream(p, std::ios::binary | std::ios::trunc) << j.dump(1);
}

std::vector<fs::path> paths_of(const json & arr) {
    std::vector<fs::path> out;
    if (!arr.is_array()) return out;
    for (size_t i = 0; i < arr.size(); ++i)
        if (arr.at(i).is_string()) out.push_back(from_utf8(arr.at(i).get<std::string>()));
    return out;
}

json array_of(const std::vector<fs::path> & v) {
    json a = json::array();
    for (const auto & p : v) a.push_back(to_utf8(p));
    return a;
}

bool is_repo(const fs::path & d) {
    std::error_code ec;
    return fs::exists(d / ".git", ec);
}

std::vector<fs::path> children(const fs::path & d) {
    std::vector<fs::path> out;
    std::error_code ec;
    for (const auto & e : fs::directory_iterator(d, fs::directory_options::skip_permission_denied, ec)) {
        const std::string n = name_of(e.path());
        if (!n.empty() && (n[0] != '.' || n == ".worktrees")) out.push_back(e.path());
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<fs::path> scan() {
    std::vector<fs::path> found;
    std::error_code ec;
    for (const char * rel : {"Projects", "source/repos", "src", "dev"}) {
        const fs::path root = home() / rel;
        if (!fs::is_directory(root, ec)) continue;
        for (const auto & d : children(root)) {
            if (!fs::is_directory(d, ec)) continue;
            if (is_repo(d)) found.push_back(d);
            for (const auto & sub : children(d)) {  // one more level: groups of repositories, and .worktrees/<name>
                if (fs::is_directory(sub, ec) && is_repo(sub)) found.push_back(sub);
                if (name_of(sub) == ".worktrees")
                    for (const auto & w : children(sub))
                        if (fs::is_directory(w, ec) && is_repo(w)) found.push_back(w);
            }
        }
    }
    return found;
}

// A home folder, its parent, the system folder or a drive root is never a repository.
bool unsafe(const fs::path & p) {
    const std::string r = lower(to_utf8(p.lexically_normal()));
    std::string h = lower(to_utf8(home().lexically_normal()));
    auto trim = [](std::string s) { while (s.size() > 1 && (s.back() == '/' || s.back() == '\\')) s.pop_back(); return s; };
    const std::string rr = trim(r), hh = trim(h);
    if (rr == hh || rr == trim(lower(to_utf8(home().parent_path().lexically_normal())))) return true;
#if defined(_WIN32)
    if (rr.size() <= 3 && rr.size() >= 2 && rr[1] == ':') return true;
    const char * sys = std::getenv("SystemRoot");
    if (rr == lower(sys ? sys : "C:\\Windows")) return true;
#else
    if (rr == "/" || rr == "/root" || rr == "/usr" || rr == "/etc" || rr == "/home" || rr == "/mnt") return true;
#endif
    return false;
}

bool looks_like_path(const std::string & a) {
    return a.find_first_of("/\\:") != std::string::npos ||
           (!a.empty() && (a[0] == '~' || a[0] == '.' || a[0] == '%' || a[0] == '$'));
}

fs::path expand(const std::string & a) {
    if (!a.empty() && a[0] == '~') return home() / from_utf8(a.size() > 2 ? a.substr(2) : "");
    return from_utf8(a);
}

}  // namespace

int distance(const std::string & a, const std::string & b) {
    const size_t n = a.size(), m = b.size();
    std::vector<std::vector<int>> d(n + 1, std::vector<int>(m + 1, 0));
    for (size_t i = 0; i <= n; ++i) d[i][0] = int(i);
    for (size_t j = 0; j <= m; ++j) d[0][j] = int(j);
    for (size_t i = 1; i <= n; ++i)
        for (size_t j = 1; j <= m; ++j) {
            const int cost = a[i - 1] == b[j - 1] ? 0 : 1;
            d[i][j] = std::min({d[i - 1][j] + 1, d[i][j - 1] + 1, d[i - 1][j - 1] + cost});
            if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1]) d[i][j] = std::min(d[i][j], d[i - 2][j - 2] + 1);
        }
    return d[n][m];
}

std::vector<fs::path> known(bool refresh) {
    const fs::path index_file = dirs::state() / "repo-index.json";
    json index = read_json(index_file);
    std::vector<fs::path> scanned = paths_of(index.value("repos", json::array()));
    if (refresh || scanned.empty() || now_s() - index.value("ts", 0LL) > INDEX_TTL_S) {
        scanned = scan();
        json j = json::object();
        j["ts"] = now_s();
        j["repos"] = array_of(scanned);
        write_json(index_file, j);
    }
    std::vector<fs::path> all = paths_of(read_json(dirs::state() / "recent-repos.json").value("repos", json::array()));
    all.insert(all.end(), scanned.begin(), scanned.end());
    const std::string temp = lower(to_utf8(fs::temp_directory_path()));
    std::set<std::string> seen;
    std::vector<fs::path> out;
    std::error_code ec;
    for (const auto & r : all) {
        const std::string key = lower(to_utf8(r));
        if (key.empty() || key.rfind(temp, 0) == 0 || seen.count(key)) continue;  // test copies in temp are not projects
        if (!fs::is_directory(r, ec) || unsafe(r)) continue;
        seen.insert(key);
        out.push_back(r);
    }
    return out;
}

std::vector<fs::path> matches(const std::string & name, const std::vector<fs::path> & repos) {
    std::string n = lower(name);
    n.erase(0, n.find_first_not_of(" \t"));
    n.erase(n.find_last_not_of(" \t") + 1);
    if (n.empty()) return {};
    std::vector<std::pair<fs::path, std::string>> base;
    for (const auto & r : repos) base.push_back({r, lower(name_of(r))});
    for (int test = 0; test < 3; ++test) {
        std::vector<fs::path> hit;
        for (const auto & [r, b] : base) {
            const bool ok = test == 0 ? b == n : test == 1 ? b.rfind(n, 0) == 0 : b.find(n) != std::string::npos;
            if (ok) hit.push_back(r);
        }
        if (!hit.empty()) return hit;
    }
    const int limit = n.size() <= 4 ? 1 : 2;
    std::vector<std::pair<int, fs::path>> scored;
    for (const auto & [r, b] : base) scored.push_back({distance(n, b), r});
    std::sort(scored.begin(), scored.end());
    std::vector<fs::path> best;
    for (const auto & [d, r] : scored)
        if (d <= limit && d == scored.front().first) best.push_back(r);
    return best;
}

fs::path resolve(const std::string & arg, std::string * error) {
    std::error_code ec;
    if (looks_like_path(arg)) return fs::absolute(expand(arg), ec);
    const fs::path here = fs::absolute(from_utf8(arg), ec);
    if (fs::is_directory(here, ec)) return here;  // a folder right here wins (relative paths such as "src" stay paths)
    auto hit = matches(arg, known());
    if (hit.empty()) hit = matches(arg, known(true));  // a repository cloned since the last scan
    if (hit.size() == 1) return hit.front();
    if (error) {
        if (hit.empty()) {
            std::set<std::string> names;
            for (const auto & r : known()) names.insert(name_of(r));
            std::string list;
            for (const auto & n : names) list += (list.empty() ? "" : ", ") + n;
            *error = "No repo is called '" + arg + "'. Known repos: " + (list.empty() ? "(none)" : list) +
                     "\nPass a path for a repo llm has not seen yet.";
        } else {
            *error = "'" + arg + "' fits more than one repo:\n";
            for (size_t i = 0; i < hit.size() && i < 8; ++i)
                *error += "  " + name_of(hit[i]) + "  " + to_utf8(hit[i]) + "\n";
            *error += "Type more of the name, or pass a path.";
        }
    }
    return {};
}

void remember(const fs::path & repo) {
    const fs::path file = dirs::state() / "recent-repos.json";
    std::vector<fs::path> list = paths_of(read_json(file).value("repos", json::array()));
    const std::string key = lower(to_utf8(repo));
    list.erase(std::remove_if(list.begin(), list.end(), [&](const fs::path & p) { return lower(to_utf8(p)) == key; }),
               list.end());
    list.insert(list.begin(), repo);
    if (list.size() > RECENT_MAX) list.resize(RECENT_MAX);
    json j = json::object();
    j["repos"] = array_of(list);
    write_json(file, j);
}

}  // namespace llm::repos
