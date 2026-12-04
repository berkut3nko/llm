#include "vault.h"

#include "pipeline.h"
#include "vault_text.h"
#include "server-common.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string_view>

namespace fs = std::filesystem;

namespace llm::vault {
namespace {

constexpr size_t COMMIT_DIFF_MAX = 60000;    // a commit note's diff; Obsidian slows down on much longer code blocks
constexpr size_t WORKTREE_DIFF_MAX = 80000;
constexpr uintmax_t NOTE_READ_MAX = 2u * 1024 * 1024;  // search skips larger files (exports, pasted logs)
constexpr size_t TASK_TEXT_MAX = 4000;
constexpr int RECENT_MAX = 10;
constexpr size_t HASH_LEN = 10;  // short hash in note names: 7 letters collide too often over years of commit notes

using namespace detail;


// True when p is inside root (both absolute).
bool inside(const fs::path & root, const fs::path & p) {
    const fs::path r = p.lexically_normal().lexically_relative(root.lexically_normal());
    return !r.empty() && *r.begin() != "..";
}

// Every note of the vault, as paths relative to it. Folders whose name starts with a dot (.obsidian, .trash, .git)
// are skipped.
std::vector<fs::path> notes_of(const fs::path & vault) {
    std::vector<fs::path> out;
    std::error_code ec;
    fs::recursive_directory_iterator it(vault, fs::directory_options::skip_permission_denied, ec), end;
    for (; !ec && it != end; it.increment(ec)) {
        const std::string name = to_utf8(it->path().filename());
        if (it->is_directory(ec)) {
            if (!name.empty() && (name[0] == '.' || name == "node_modules")) it.disable_recursion_pending();
            continue;
        }
        if (it->path().extension() == ".md") out.push_back(it->path().lexically_relative(vault));
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::string link_target(const fs::path & rel) {
    std::string s = to_utf8(rel);
    std::replace(s.begin(), s.end(), '\\', '/');
    if (s.size() > 3 && s.compare(s.size() - 3, 3, ".md") == 0) s.resize(s.size() - 3);
    return s;
}

size_t count_of(const std::string & hay, const std::string & needle) {
    size_t n = 0;
    for (size_t at = hay.find(needle); at != std::string::npos; at = hay.find(needle, at + needle.size())) ++n;
    return n;
}

struct commit {
    std::string full, hs, date, author, subject;
    bool automatic = false;  // a harness checkpoint ("auto: ..."), made after a worker task
};

std::vector<commit> log_of(const fs::path & repo, const std::vector<std::string> & range, int max) {
    std::vector<std::string> args = {"log", "--no-color", "--date=format:%Y-%m-%d %H:%M",
                                     "--format=%H%x1f%ad%x1f%an%x1f%s%x1e"};
    if (max > 0) args.insert(args.begin() + 1, {"-n", std::to_string(max)});
    args.insert(args.end(), range.begin(), range.end());
    int rc = 0;
    const std::string out = pipeline::git(repo, args, &rc);
    std::vector<commit> v;
    if (rc != 0) return v;
    for (const auto & rec : split(out, '\x1e')) {
        const auto f = split(trim(rec), '\x1f');
        if (f.size() < 4) continue;
        // git writes warnings (CRLF conversion, safe.directory) into the same pipe: the hash is the last 40 letters
        // of the first field.
        const std::string h = f[0].size() >= 40 ? f[0].substr(f[0].size() - 40) : "";
        if (h.find_first_not_of("0123456789abcdef") != std::string::npos || h.empty()) continue;
        commit c{h, h.substr(0, HASH_LEN), f[1], f[2], f[3]};
        c.automatic = c.subject.rfind("auto: ", 0) == 0;
        v.push_back(c);
    }
    return v;
}

// Commit notes that exist: the short hash (the second word of the file name) -> file stem.
std::map<std::string, std::string> commit_notes(const fs::path & dir) {
    std::map<std::string, std::string> m;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() != ".md") continue;
        const std::string stem = to_utf8(it->path().stem());
        const auto w = split(stem, ' ');
        if (w.size() >= 2 && w[1].size() == HASH_LEN) m[w[1]] = stem;
    }
    return m;
}

struct numstat {
    long added = 0, removed = 0;
    std::vector<std::string> rows;  // markdown table rows
};

numstat numstat_of(const fs::path & repo, const std::string & hash) {
    numstat n;
    for (const auto & ln : split_lines(pipeline::git(repo, {"show", "--numstat", "--format=", "-M", hash}))) {
        const auto f = split(ln, '\t');
        if (f.size() < 3) continue;
        const bool binary = f[0] == "-";
        if (!binary) {
            n.added += std::atol(f[0].c_str());
            n.removed += std::atol(f[1].c_str());
        }
        n.rows.push_back("| `" + f[2] + "` | " + (binary ? "bin" : f[0]) + " | " + (binary ? "bin" : f[1]) + " |");
    }
    return n;
}

std::string commit_stem(const commit & c) { return commit_note_stem(c.date, c.full, c.subject); }

std::string write_commit_note(const fs::path & dir, const fs::path & repo, const std::string & project,
                              const commit & c, const numstat & ns) {
    const std::string stem = commit_stem(c);
    const std::string body = trim(pipeline::git(repo, {"show", "-s", "--format=%b", c.full}));
    const std::string diff =
        cut_lines(pipeline::git(repo, {"show", "--format=", "--patch", "--no-color", "-M", c.full}), COMMIT_DIFF_MAX,
                  "run `git show " + c.hs + "` for the rest");
    std::string t = "---\ncommit: " + c.full + "\ndate: " + yaml_str(c.date) + "\nauthor: " + yaml_str(c.author) +
                    "\nsource: " + (c.automatic ? "auto-checkpoint" : "manual") + "\nadded: " + std::to_string(ns.added) +
                    "\nremoved: " + std::to_string(ns.removed) + "\nproject: " + yaml_str("[[" + project + "]]") +
                    "\ntags: [llm/commit]\n---\n# " + c.subject + "\n\n";
    if (!body.empty()) t += body + "\n\n";
    t += "## Files\n\n| File | + | - |\n|---|---|---|\n";
    for (const auto & r : ns.rows) t += r + "\n";
    const std::string f = fence_for(diff);
    t += "\n## Diff\n\n" + f + "diff\n" + diff + (diff.empty() || diff.back() == '\n' ? "" : "\n") + f + "\n";
    write_if_changed(dir / from_utf8(stem + ".md"), t);
    return stem;
}

// The review checklist: the header, the commit list as blocks, and what follows the list (from the next "## "
// heading). A block is a commit item and every line after it up to the next commit item: the user's notes, own
// items, headings and blank lines stay with the commit they follow.
struct checklist {
    std::vector<std::string> head, intro, tail;
    std::vector<std::pair<std::string, std::vector<std::string>>> blocks;  // short hash -> lines
};

checklist parse_checklist(const std::string & text) {
    static const std::regex hash_re(R"(^\s*- \[.\] \[\[[^\]|]*/\d{4}-\d{2}-\d{2} ([0-9a-f]{10}) )");
    const auto lines = split_lines(text);
    auto is_heading = [](const std::string & ln) { return fold(trim(ln)).rfind("## commits", 0) == 0; };
    // The list starts after its heading; when the user renamed the heading, at the first commit item.
    size_t start = lines.size(), first = lines.size();
    bool headed = false;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (is_heading(lines[i])) {
            start = i, headed = true;
            break;
        }
        if (first == lines.size() && std::regex_search(lines[i], hash_re)) first = i;
    }
    if (!headed) start = first;
    checklist c;
    c.head.assign(lines.begin(), lines.begin() + long(start));
    // The tail starts at the first "## " heading after the last commit item: a heading between items stays in the
    // block above it.
    size_t last_item = start;
    for (size_t i = start; i < lines.size(); ++i)
        if (std::regex_search(lines[i], hash_re)) last_item = i;
    bool tail = false;
    for (size_t i = start + (headed ? 1 : 0); i < lines.size(); ++i) {
        const std::string & ln = lines[i];
        if (!tail && i > last_item && ln.rfind("## ", 0) == 0) tail = true;
        std::smatch m;
        if (tail) c.tail.push_back(ln);
        else if (std::regex_search(ln, m, hash_re)) c.blocks.push_back({m[1].str(), {ln}});
        else if (!c.blocks.empty()) c.blocks.back().second.push_back(ln);
        else if (!trim(ln).empty()) c.intro.push_back(ln);
    }
    for (auto & b : c.blocks)  // blank lines between items carry nothing; the rebuild sets the spacing
        while (b.second.size() > 1 && trim(b.second.back()).empty()) b.second.pop_back();
    while (!c.head.empty() && trim(c.head.back()).empty()) c.head.pop_back();
    return c;
}

bool ticked(const std::vector<std::string> & block) {
    if (block.empty()) return false;
    const std::string t = trim(block[0]);
    return t.rfind("- [x]", 0) == 0 || t.rfind("- [X]", 0) == 0;
}

std::vector<fs::path> known_from(const fs::path & cfg) {
    std::vector<std::pair<std::pair<int, long long>, fs::path>> v;  // (open, ts) -> path
    const json j = json::parse_no_throw(read_file(cfg));
    if (j.is_discarded() || !j.is_object() || !j.contains("vaults") || !j.at("vaults").is_object()) return {};
    for (const auto & it : j.at("vaults").items()) {
        const json & e = it.value();
        if (!e.is_object() || !e.contains("path") || !e.at("path").is_string()) continue;
        const int open = e.contains("open") && e.at("open").is_boolean() && e.at("open").get<bool>() ? 1 : 0;
        const long long ts = e.contains("ts") && e.at("ts").is_number() ? e.at("ts").get<long long>() : 0;
        v.push_back({{open, ts}, from_utf8(e.at("path").get<std::string>())});
    }
    std::sort(v.begin(), v.end(), [](const auto & a, const auto & b) { return a.first > b.first; });
    std::vector<fs::path> out;
    std::error_code ec;
    for (const auto & e : v)
        if (fs::is_directory(e.second, ec)) out.push_back(e.second);
    return out;
}

}  // namespace

std::string fold(const std::string & s) {
    std::string o;
    o.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        const auto c = static_cast<unsigned char>(s[i]);
        const auto d = i + 1 < s.size() ? static_cast<unsigned char>(s[i + 1]) : 0;
        if (c >= 'A' && c <= 'Z') {
            o += char(c + 32);
        } else if (c == 0xD0 && d >= 0x90 && d <= 0x9F) {  // А..П -> а..п
            o += char(0xD0), o += char(d + 0x20), ++i;
        } else if (c == 0xD0 && d >= 0xA0 && d <= 0xAF) {  // Р..Я -> р..я
            o += char(0xD1), o += char(d - 0x20), ++i;
        } else if (c == 0xD0 && d >= 0x80 && d <= 0x8F) {  // Ѐ..Џ (Є, І, Ї, Ё) -> ѐ..џ
            o += char(0xD1), o += char(d + 0x10), ++i;
        } else if (c == 0xD2 && d == 0x90) {  // Ґ -> ґ
            o += char(0xD2), o += char(0x91), ++i;
        } else {
            o += char(c);
        }
    }
    return o;
}

std::string commit_note_stem(const std::string & date, const std::string & full_hash, const std::string & subject) {
    return date.substr(0, 10) + " " + full_hash.substr(0, HASH_LEN) + " " + clean_name(subject, 60);
}

std::vector<fs::path> known() {
    std::vector<fs::path> cfgs;
    const auto env = [](const char * n) -> std::string {
        const char * v = std::getenv(n);
        return v ? v : "";
    };
#if defined(_WIN32)
    if (!env("APPDATA").empty()) cfgs.push_back(fs::path(env("APPDATA")) / "obsidian" / "obsidian.json");
#elif defined(__APPLE__)
    if (!env("HOME").empty())
        cfgs.push_back(fs::path(env("HOME")) / "Library" / "Application Support" / "obsidian" / "obsidian.json");
#else
    const std::string xdg = env("XDG_CONFIG_HOME"), home = env("HOME");
    if (!xdg.empty()) cfgs.push_back(fs::path(xdg) / "obsidian" / "obsidian.json");
    if (!home.empty()) {
        cfgs.push_back(fs::path(home) / ".config" / "obsidian" / "obsidian.json");
        cfgs.push_back(fs::path(home) / ".var" / "app" / "md.obsidian.Obsidian" / "config" / "obsidian" / "obsidian.json");
    }
#endif
    std::vector<fs::path> out;
    for (const auto & c : cfgs)
        for (const auto & v : known_from(c))
            if (std::find(out.begin(), out.end(), v) == out.end()) out.push_back(v);
    return out;
}

fs::path find(const std::string & want_arg, std::string * error) {
    std::string want = want_arg;
    if (want.empty()) {
#if defined(_WIN32)
        // getenv gives the ANSI code page; a path with Cyrillic letters needs the UTF-16 value.
        if (const wchar_t * w = _wgetenv(L"LLM_VAULT")) want = to_utf8(fs::path(w));
#else
        if (const char * v = std::getenv("LLM_VAULT")) want = v;
#endif
    }
    if (want == "off") {
        if (error) *error = "vault access is off";
        return {};
    }
    std::error_code ec;
    if (!want.empty()) {
        for (const auto & v : known())
            if (fold(folder_name(v)) == fold(want)) return v;
        // A folder counts as a path only when it is spelled as one: a bare word such as "Notes" must not pick a
        // folder of the current directory (a repository's own Notes/).
        const fs::path p = from_utf8(want);
        if (fs::is_directory(p, ec) && (p.is_absolute() || fs::is_directory(p / ".obsidian", ec)))
            return fs::absolute(p, ec);
        if (error) *error = "no known vault named " + want + ", and not an absolute vault path";
        return {};
    }
    const auto all = known();
    if (all.empty()) {
        if (error) *error = "no vault: Obsidian lists none; give --vault PATH or set LLM_VAULT";
        return {};
    }
    return all.front();
}

std::string search(const fs::path & vault, const std::string & query, int max_results) {
    std::vector<std::string> terms;
    {
        std::stringstream ss(fold(query));
        for (std::string w; ss >> w;) terms.push_back(w);
    }
    if (terms.empty()) return "no search words\n";
    struct hit {
        long score;
        std::string name;
        std::vector<std::string> lines;
    };
    std::vector<hit> hits;
    std::error_code ec;
    for (const auto & rel : notes_of(vault)) {
        if (fs::file_size(vault / rel, ec) > NOTE_READ_MAX) continue;
        const std::string text = read_file(vault / rel), name = link_target(rel);
        const std::string ft = fold(text), fn = fold(name);
        long score = 0;
        bool all = true;
        for (const auto & t : terms) {
            const size_t in_name = count_of(fn, t), in_text = count_of(ft, t);
            if (in_name + in_text == 0) {
                all = false;
                break;
            }
            score += long(in_name) * 10 + long(std::min<size_t>(in_text, 50));
        }
        if (!all) continue;
        hit h{score, name, {}};
        const auto lines = split_lines(text);
        for (size_t i = 0; i < lines.size() && h.lines.size() < 3; ++i) {
            const std::string fl = fold(lines[i]);
            if (std::any_of(terms.begin(), terms.end(), [&](const std::string & t) { return fl.find(t) != std::string::npos; }))
                h.lines.push_back(std::to_string(i + 1) + ": " + cut(trim(lines[i]), 160));
        }
        hits.push_back(std::move(h));
    }
    std::stable_sort(hits.begin(), hits.end(), [](const hit & a, const hit & b) { return a.score > b.score; });
    if (hits.empty()) return "no note contains: " + query + "\n";
    std::string out;
    for (size_t i = 0; i < hits.size() && int(i) < max_results; ++i) {
        out += hits[i].name + "\n";
        for (const auto & l : hits[i].lines) out += "  " + l + "\n";
    }
    if (int(hits.size()) > max_results)
        out += "(" + std::to_string(hits.size() - size_t(max_results)) + " more notes; add words or raise --max)\n";
    return out;
}

std::string read(const fs::path & vault, const std::string & note, size_t max_chars, std::string * error) {
    std::string n = trim(note);
    if (n.rfind("[[", 0) == 0) n = n.substr(2);
    if (n.size() >= 2 && n.compare(n.size() - 2, 2, "]]") == 0) n.resize(n.size() - 2);
    n = trim(n.substr(0, std::min(n.find('|'), n.find('#'))));
    std::replace(n.begin(), n.end(), '\\', '/');
    if (n.size() > 3 && n.compare(n.size() - 3, 3, ".md") == 0) n.resize(n.size() - 3);
    if (n.empty()) {
        if (error) *error = "no note name";
        return "";
    }
    std::error_code ec;
    fs::path found;
    const fs::path direct = vault / from_utf8(n + ".md");
    if (inside(vault, direct) && fs::is_regular_file(direct, ec)) {
        found = direct;
    } else {
        const std::string want = fold(n);
        std::vector<fs::path> fits;
        for (const auto & rel : notes_of(vault)) {
            const std::string t = fold(link_target(rel));
            if (t == want || (t.size() > want.size() && t.compare(t.size() - want.size(), want.size(), want) == 0 &&
                              t[t.size() - want.size() - 1] == '/'))
                fits.push_back(rel);
        }
        if (fits.size() != 1) {
            if (error) {
                *error = fits.empty() ? "no note named " + n : "several notes are named " + n + ":";
                for (size_t i = 0; i < fits.size() && i < 8; ++i) *error += "\n  " + link_target(fits[i]);
            }
            return "";
        }
        found = vault / fits[0];
    }
    const std::string text = read_file(found);
    return "=== " + link_target(found.lexically_relative(vault)) + " ===\n" +
           cut_lines(text, max_chars, "pass --max-chars for more");
}

std::string write_note(const fs::path & vault, const std::string & note, const std::string & text, bool append,
                       std::string * error) {
    std::string n = trim(note);
    std::replace(n.begin(), n.end(), '\\', '/');
    if (n.size() < 3 || n.compare(n.size() - 3, 3, ".md") != 0) n += ".md";
    const fs::path rel = from_utf8(n);
    bool bad = rel.is_absolute() || rel.has_root_name() || rel.has_root_directory() || n == ".md";
    for (const auto & part : rel) {
        const std::string s = to_utf8(part);
        if (s == ".." || (!s.empty() && s[0] == '.')) bad = true;
    }
    // Windows: "a:b" writes an alternate data stream, and these letters are not allowed in file names.
    for (char c : n)
        if (static_cast<unsigned char>(c) < 0x20 || std::string_view(":*?\"<>|").find(c) != std::string::npos) bad = true;
    if (bad) {
        if (error) *error = "not a note path inside the vault: " + note;
        return "";
    }
    const fs::path p = vault / rel;
    std::error_code ec;
    // A folder link (symlink or junction) in the vault could lead the write outside it.
    if (fs::is_symlink(fs::symlink_status(p, ec)) ||
        !inside(fs::weakly_canonical(vault, ec), fs::weakly_canonical(p, ec))) {
        if (error) *error = "the note path leads outside the vault: " + note;
        return "";
    }
    const bool exists = fs::exists(p, ec);
    if (exists && !append) {
        if (error) *error = "the note exists: " + link_target(rel) + " (add --append to add to it)";
        return "";
    }
    fs::create_directories(p.parent_path(), ec);
    std::string add = text;
    if (add.empty() || add.back() != '\n') add += '\n';
    if (exists) {
        const std::string old = read_file(p);
        if (!old.empty() && old.back() != '\n') add = "\n" + add;
        if (!old.empty()) add = "\n" + add;
    }
    std::ofstream f(p, std::ios::binary | (exists ? std::ios::app : std::ios::trunc));
    f << add;
    if (!f) {
        if (error) *error = "cannot write " + to_utf8(p);
        return "";
    }
    return link_target(rel);
}

// One spelling per repository: "./llm", "../x/llm", "llm\" and a junction all name the same review area.
static fs::path canonical_repo(const fs::path & repo) {
    std::error_code ec;
    fs::path p = fs::weakly_canonical(fs::absolute(repo, ec), ec).lexically_normal();
    if (ec) p = fs::absolute(repo, ec).lexically_normal();
    if (!p.has_filename() && p.has_parent_path() && p != p.root_path()) p = p.parent_path();
    return p;
}

// A linked worktree and the repository it belongs to are one project: the project is the repository that holds the
// git directory ("git worktree add" gives the worktree a ".git" file that names it).
static fs::path identity_of(const fs::path & repo) {
    std::error_code ec;
    if (!fs::is_regular_file(repo / ".git", ec)) return repo;
    int rc = 1;
    const std::string out = pipeline::git(repo, {"rev-parse", "--path-format=absolute", "--git-common-dir"}, &rc);
    std::string line;
    for (const auto & ln : split_lines(out))
        if (!trim(ln).empty()) line = trim(ln);
    if (rc != 0 || line.empty()) return repo;
    const fs::path common = from_utf8(line);
    if (to_utf8(common.filename()) != ".git") return repo;  // a submodule's git directory is not a worktree's
    return canonical_repo(common.parent_path());
}

// project_folder of a repository whose identity is known already: no second git start.
static std::string folder_of_identity(const fs::path & vault, const fs::path & repo) {
    std::string name = clean_name(folder_name(repo), 80);
    while (!name.empty() && (name[0] == '.' || name[0] == ' ')) name.erase(0, 1);  // Obsidian hides dot folders
    if (name.empty()) name = "repository";
    // Another repository with the same folder name may own llm/<name>: its overview names its path.
    const fs::path overview = vault / from_utf8("llm/" + name + "/" + name + ".md");
    std::error_code ec;
    if (!vault.empty() && fs::is_regular_file(overview, ec)) {
        const std::string mine = "repo: " + yaml_str(to_utf8(repo));
        for (const auto & ln : split_lines(read_file(overview)))
            if (ln.rfind("repo: ", 0) == 0) {
                if (fold(ln) != fold(mine)) {
                    unsigned long long h = 1469598103934665603ull;  // FNV-1a of the path
                    for (unsigned char c : fold(to_utf8(repo))) h = (h ^ c) * 1099511628211ull;
                    char buf[17];
                    std::snprintf(buf, sizeof buf, "%016llx", h);
                    name += " " + std::string(buf, 6);
                }
                break;
            }
    }
    return "llm/" + name;
}

std::string project_folder(const fs::path & vault, const fs::path & repo_in) {
    return folder_of_identity(vault, identity_of(canonical_repo(repo_in)));
}

std::string sync(const fs::path & vault, const fs::path & repo_in, int max_commits, std::string * error) {
    const fs::path repo = canonical_repo(repo_in);
    if (!pipeline::is_git(repo)) {
        if (error) *error = "not a git repository: " + to_utf8(repo);
        return "";
    }
    std::error_code ec;
    const fs::path ident = identity_of(repo);
    const bool linked = ident != repo;  // the folder is a linked worktree of another repository
    if (inside(fs::weakly_canonical(repo, ec), fs::weakly_canonical(vault, ec)) ||
        inside(fs::weakly_canonical(ident, ec), fs::weakly_canonical(vault, ec))) {
        // Notes written into the repository would make its tree dirty after every task.
        if (error) *error = "the vault is inside the repository: give a vault outside it";
        return "";
    }
    const std::string folder = folder_of_identity(vault, ident), name = folder.substr(4);
    const fs::path base = vault / from_utf8(folder), cdir = base / "commits";
    fs::create_directories(cdir, ec);
    fs::create_directories(base / "tasks", ec);
    if (ec) {
        if (error) *error = "cannot write in the vault: " + ec.message();
        return "";
    }
    const std::string link_base = folder + "/";

    // commit notes
    // The branch that unattended work goes to is part of the project's history, also when it is not checked out here.
    int auto_rc = 1;
    pipeline::git(repo, {"rev-parse", "--verify", "--quiet", "refs/heads/llm/auto"}, &auto_rc);
    std::vector<std::string> range;
    std::set<std::string> only_auto;  // short hashes of the commits that HEAD does not have
    if (auto_rc == 0) {
        range = {"HEAD", "refs/heads/llm/auto"};
        for (const auto & ln : split_lines(pipeline::git(repo, {"rev-list", "HEAD..refs/heads/llm/auto"})))
            if (ln.size() == 40 && ln.find_first_not_of("0123456789abcdef") == std::string::npos)
                only_auto.insert(ln.substr(0, HASH_LEN));
    }
    const auto log = log_of(repo, range, max_commits);
    auto notes = commit_notes(cdir);
    std::map<std::string, numstat> stats;
    int fresh = 0;
    for (const auto & c : log) {
        if (notes.count(c.hs)) continue;
        stats[c.hs] = numstat_of(repo, c.full);
        notes[c.hs] = write_commit_note(cdir, repo, name, c, stats[c.hs]);
        ++fresh;
    }
    auto commit_link = [&](const commit & c) {
        return "[[" + link_base + "commits/" + notes[c.hs] + "|" + c.hs + (only_auto.count(c.hs) ? " auto " : " ") +
               clean_alias(c.subject) + "]]";
    };
    auto in_table = [](std::string link) {  // a table cell ends at every bare '|', also inside a wiki link
        for (size_t at = link.find('|'); at != std::string::npos; at = link.find('|', at + 2)) link.insert(at, "\\");
        return link;
    };

    // review checklist
    const fs::path review = base / from_utf8(name + " review.md");
    checklist cl = parse_checklist(read_file(review));
    if (cl.head.empty())
        cl.head = {"---", "tags: [llm/review]", "---", "# " + name + " review", "",
                   "Tick a commit after you review it. Write your notes on the lines under its item. Each sync keeps "
                   "ticks and notes, and adds new commits at the top."};
    std::map<std::string, std::vector<std::string>> old_blocks;
    for (const auto & b : cl.blocks) old_blocks.emplace(b.first, b.second);
    std::string list;
    std::set<std::string> listed;
    int reviewed = 0;
    for (const auto & c : log) {
        listed.insert(c.hs);
        auto it = old_blocks.find(c.hs);
        if (it != old_blocks.end()) {
            if (ticked(it->second)) ++reviewed;
            for (const auto & l : it->second) list += l + "\n";
            continue;
        }
        if (!stats.count(c.hs)) stats[c.hs] = numstat_of(repo, c.full);
        list += "- [ ] " + commit_link(c) + " " + c.date + ", +" + std::to_string(stats[c.hs].added) + " -" +
                std::to_string(stats[c.hs].removed) + (c.automatic ? ", auto-checkpoint" : "") + "\n";
    }
    // Items the log does not reach: older commits stay. A commit that left the history (amend, rebase, rollback)
    // stays only when the user ticked it or wrote under it.
    std::set<std::string> history;
    std::vector<std::string> heads = {"rev-list", "HEAD"};
    if (auto_rc == 0) heads.push_back("refs/heads/llm/auto");
    for (const auto & ln : split_lines(pipeline::git(repo, heads)))
        if (ln.size() == 40 && ln.find_first_not_of("0123456789abcdef") == std::string::npos)
            history.insert(ln.substr(0, HASH_LEN));
    for (const auto & b : cl.blocks)
        if (!listed.count(b.first) && (history.count(b.first) || ticked(b.second) || b.second.size() > 1))
            for (const auto & l : b.second) list += l + "\n";
    std::string rt;
    for (const auto & l : cl.head) rt += l + "\n";
    rt += "\n## Commits\n";
    for (const auto & l : cl.intro) rt += l + "\n";
    rt += list;
    if (!cl.tail.empty()) rt += "\n";
    for (const auto & l : cl.tail) rt += l + "\n";
    write_if_changed(review, rt);

    // copies of the harness files
    std::vector<std::string> extra;
    const std::string stamp = now_text("%Y-%m-%d %H:%M");
    const auto copy = [&](const char * file, const std::string & note, const char * lang) {
        const fs::path src = repo / file;
        if (!fs::is_regular_file(src, ec)) return;
        const std::string text = read_file(src);
        std::string t = "> Copy of `" + std::string(file) + "` from the repository. Each sync overwrites it.\n\n";
        if (*lang) {
            const std::string f = fence_for(text);
            t += f + lang + "\n" + text + (text.empty() || text.back() == '\n' ? "" : "\n") + f + "\n";
        } else {
            t += text;
        }
        write_if_changed(base / from_utf8(name + " " + note + ".md"), t);
        extra.push_back("[[" + link_base + name + " " + note + "|" + note + "]]");
    };
    copy(".llm-memory.md", "memory", "");
    copy(".llm-pipeline-plan.md", "plan", "");
    copy(".llm-contract.json", "contract", "json");

    // working tree
    std::string status;  // only the status lines: git writes its warnings into the same pipe
    for (const auto & ln : split_lines(pipeline::git(linked ? ident : repo, {"status", "--short", "--untracked-files=all"})))
        if (ln.size() > 3 && ln[2] == ' ' && ln.rfind("warning:", 0) != 0 && ln.rfind("fatal:", 0) != 0)
            status += (status.empty() ? "" : "\n") + ln;
    const size_t changed_files = status.empty() ? 0 : split_lines(status).size();
    if (!linked) {  // a linked worktree has no note of its own: no diff is needed for it
        std::string wt = "---\ntags: [llm/worktree]\nsynced: " + yaml_str(stamp) + "\n---\n# " + name + " working tree\n\n";
        if (status.empty()) {
            wt += "Clean: no uncommitted changes at " + stamp + ".\n";
        } else {
            int rc = 0;
            std::string diff = pipeline::git(repo, {"diff", "HEAD", "--no-color", "-M"}, &rc);
            if (rc != 0) diff = pipeline::git(repo, {"diff", "--no-color"});  // no commit yet
            diff = cut_lines(diff, WORKTREE_DIFF_MAX, "run `git diff HEAD` for the rest");
            const std::string f1 = fence_for(status), f2 = fence_for(diff);
            wt += std::to_string(changed_files) + " changed files at " + stamp + ".\n\n## Status\n\n" + f1 + "\n" +
                  status + "\n" + f1 + "\n\n## Diff against HEAD\n\n" + f2 + "diff\n" + diff +
                  (diff.empty() || diff.back() == '\n' ? "" : "\n") + f2 + "\n";
        }
        write_if_changed(base / from_utf8(name + " working tree.md"), wt);
    }

    // overview
    int brc = 0;
    const auto blines = split_lines(trim(pipeline::git(repo, {"rev-parse", "--abbrev-ref", "HEAD"}, &brc)));
    std::string branch = blines.empty() ? "" : blines.back();
    if (brc != 0 || branch.empty() || branch.find(' ') != std::string::npos) branch = "(unknown)";
    std::vector<std::string> tasks;
    for (fs::directory_iterator it(base / "tasks", ec), end; !ec && it != end; it.increment(ec))
        if (it->path().extension() == ".md") tasks.push_back(to_utf8(it->path().stem()));
    std::sort(tasks.rbegin(), tasks.rend());
    std::string ov = "---\ntags: [llm/project]\nrepo: " + yaml_str(to_utf8(ident)) + "\nbranch: " + yaml_str(branch) +
                     "\nhead: " + (log.empty() ? std::string("none") : log[0].full) + "\nsynced: " + yaml_str(stamp) +
                     "\n---\n# " + name + "\n\nReview area for `" + to_utf8(ident) +
                     "`, written by `llm vault sync`. Each sync overwrites this note: write in the review list.\n\n"
                     "| | |\n|---|---|\n| Branch | `" + branch + "` |\n| Head | " +
                     (log.empty() ? std::string("no commits") : in_table(commit_link(log[0]))) + " |\n| Reviewed | " +
                     std::to_string(reviewed) + " of the last " + std::to_string(log.size()) + " commits in " +
                     in_table("[[" + link_base + name + " review|the review list]]") + " |\n| Working tree | " +
                     (changed_files ? std::to_string(changed_files) + " changed files" : std::string("clean")) +
                     ", see " + in_table("[[" + link_base + name + " working tree|working tree]]") + " |\n";
    if (!extra.empty()) {
        ov += "| Harness files |";
        for (size_t i = 0; i < extra.size(); ++i) ov += (i ? ", " : " ") + in_table(extra[i]);
        ov += " |\n";
    }
    ov += "\n## Recent commits\n\n";
    for (size_t i = 0; i < log.size() && int(i) < RECENT_MAX; ++i)
        ov += "- " + commit_link(log[i]) + " " + log[i].date + (log[i].automatic ? ", auto-checkpoint" : "") + "\n";
    ov += "\n## Recent tasks\n\n";
    if (tasks.empty()) ov += "None yet: the TUI writes a note for each task.\n";
    for (size_t i = 0; i < tasks.size() && int(i) < RECENT_MAX; ++i)
        ov += "- [[" + link_base + "tasks/" + tasks[i] + "|" + clean_alias(tasks[i]) + "]]\n";
    write_if_changed(base / from_utf8(name + ".md"), ov);

    return folder + ": " + std::to_string(fresh) + " new commit notes, reviewed " + std::to_string(reviewed) + " of " +
           std::to_string(log.size()) + ", working tree " +
           (changed_files ? std::to_string(changed_files) + " changed files" : std::string("clean"));
}

std::string task_note(const fs::path & vault, const fs::path & repo_in, const task_record & t) {
    const fs::path repo = canonical_repo(repo_in);
    const std::string folder = project_folder(vault, repo), name = folder.substr(4);
    const fs::path dir = vault / from_utf8(folder) / "tasks";
    std::error_code ec;
    fs::create_directories(dir, ec);
    std::string stem = now_text("%Y-%m-%d %H%M") + " " + clean_name(t.title, 70);
    for (int i = 2; fs::exists(dir / from_utf8(stem + ".md"), ec); ++i)
        stem = now_text("%Y-%m-%d %H%M") + " " + clean_name(t.title, 70) + " " + std::to_string(i);

    std::vector<commit> made;
    if (t.head_before == NO_COMMIT) made = log_of(repo, {}, 50);  // every commit is new
    else if (!t.head_before.empty()) made = log_of(repo, {t.head_before + "..HEAD"}, 50);
    auto notes = commit_notes(vault / from_utf8(folder) / "commits");

    std::string s = "---\ndate: " + yaml_str(now_text("%Y-%m-%d %H:%M")) + "\noutcome: " + t.outcome +
                    "\nmodel: " + yaml_str(t.model) + "\neffort: " + t.effort + "\nturns: " + std::to_string(t.turns) +
                    "\nbudget: " + std::to_string(t.budget) + "\nproject: " + yaml_str("[[" + name + "]]") +
                    "\ntags: [llm/task]\n---\n# " + t.title + "\n\n" + "Outcome **" + t.outcome + "**, model " +
                    t.model + ", effort " + t.effort + ", " + std::to_string(t.turns) + " of " +
                    std::to_string(t.budget) + " turns.\n\n## Commits\n\n";
    if (made.empty()) s += "None.\n";
    for (const auto & c : made) {
        const auto it = notes.find(c.hs);  // a new commit gets its note at the next sync, under this name
        s += "- [[" + folder + "/commits/" + (it == notes.end() ? commit_stem(c) : it->second) + "|" + c.hs + " " +
             clean_alias(c.subject) + "]]\n";
    }
    const std::string task = cut_lines(trim(t.task), TASK_TEXT_MAX, "the full task is in the session");
    const std::string ft = fence_for(task);
    s += "\n## Task\n\n" + ft + "text\n" + task + "\n" + ft + "\n\n## Report\n\n" +
         (trim(t.report).empty() ? std::string("(no report)") : trim(t.report)) + "\n";
    if (!write_if_changed(dir / from_utf8(stem + ".md"), s)) return "";
    return folder + "/tasks/" + stem;
}

}  // namespace llm::vault
