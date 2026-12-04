#include "backlog.h"

#include "pipeline.h"
#include "vault.h"
#include "vault_text.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <map>
#include <regex>
#include <fstream>
#include <set>
#include <sstream>
#include <thread>

namespace fs = std::filesystem;

namespace llm::backlog {
namespace {

using namespace llm::vault::detail;

constexpr int LOCK_WAIT_MS = 10000;
constexpr int LOCK_STALE_S = 30;
constexpr int WRITE_TRIES = 3;

const std::set<std::string> STATES = {"proposed", "ready", "running", "done", "blocked", "dropped"};
const std::set<std::string> FIELDS = {"state", "check", "source", "why", "tries", "question", "options", "answer", "done"};

std::string chomp(const std::string & s) { return !s.empty() && s.back() == '\r' ? s.substr(0, s.size() - 1) : s; }
bool blank(const std::string & s) { return trim(s).empty(); }
bool is_h2(const std::string & s) { return chomp(s).rfind("## ", 0) == 0; }

std::string one_line(std::string s) {
    for (char & c : s)
        if (c == '\n' || c == '\r') c = ' ';
    return s;
}

// A folder that stands for "the note is being written": made, never held. Two llm processes that add to one backlog
// at the same time take turns here. A lock that is older than LOCK_STALE_S belongs to a process that died.
class note_lock {
public:
    explicit note_lock(const fs::path & note) {
        std::error_code ec;
        fs::create_directories(note.parent_path(), ec);
        dir_ = note.parent_path() / from_utf8(".llm-" + to_utf8(note.filename()) + ".lock");
        for (int waited = 0; waited <= LOCK_WAIT_MS; waited += 50) {
            ec.clear();
            if (fs::create_directory(dir_, ec) && !ec) {
                ok_ = true;
                return;
            }
            if (stale()) {
                // Rename, not remove: of several processes that see the same dead lock, one rename succeeds.
                std::error_code ec2;
                const fs::path gone = dir_.parent_path() / from_utf8(to_utf8(dir_.filename()) + ".stale");
                fs::remove_all(gone, ec2);
                if (stale()) fs::rename(dir_, gone, ec2);
                fs::remove_all(gone, ec2);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
    ~note_lock() {
        if (ok_) {
            std::error_code ec;
            fs::remove(dir_, ec);
        }
    }
    note_lock(const note_lock &) = delete;
    note_lock & operator=(const note_lock &) = delete;
    bool ok() const { return ok_; }

private:
    bool stale() const {
        std::error_code ec;
        const auto age = fs::file_time_type::clock::now() - fs::last_write_time(dir_, ec);
        return !ec && age > std::chrono::seconds(LOCK_STALE_S);
    }

    fs::path dir_;
    bool ok_ = false;
};

struct entry {
    item it;
    std::vector<std::string> raw;  // the lines of the block as the file has them (a "\r" may end a line)
    bool dirty = false;            // rebuild the block from `it`
    int blank_after = 0;
};

struct doc {
    std::vector<std::string> head, tail;
    std::vector<entry> entries;
    bool final_nl = true;
    bool headed = false;  // the file has an "## Items" heading
    bool crlf = false;    // most lines end in "\r\n": new lines are written so
    int highest = 0;      // the highest B-nnnn anywhere in the file, also in lines that are not parsed as items
};

std::vector<std::string> split_raw(const std::string & text, bool * final_nl) {
    std::vector<std::string> out;
    size_t b = 0;
    for (size_t e; (e = text.find('\n', b)) != std::string::npos; b = e + 1) out.push_back(text.substr(b, e - b));
    if (b < text.size()) {
        out.push_back(text.substr(b));
        *final_nl = false;
    } else {
        *final_nl = true;
    }
    return out;
}

const std::regex & item_re() {
    static const std::regex re(R"(^- \[( |x|X)\] (.+)$)");
    return re;
}

// item_re on a line; the cheap test first, because most lines of a note are not item lines.
bool is_item(const std::string & line) { return line.rfind("- [", 0) == 0 && std::regex_match(line, item_re()); }

entry parse_entry(const std::vector<std::string> & raw) {
    entry e;
    e.raw = raw;
    std::smatch m;
    const std::string first = chomp(raw[0]);
    std::regex_match(first, m, item_re());
    e.it.ticked = m[1].str() != " ";
    const std::string rest = m[2].str();
    static const std::regex id_re(R"(^(B-\d{4,}) (.+)$)");
    std::smatch m2;
    if (std::regex_match(rest, m2, id_re)) {
        e.it.id = m2[1].str();
        e.it.title = trim(m2[2].str());
    } else {
        e.it.title = trim(rest);
    }
    size_t last = raw.size();
    while (last > 1 && blank(raw[last - 1])) --last;
    e.blank_after = int(raw.size() - last);
    static const std::regex field_re(R"(^\s+- ([a-z_]+):(?: (.*))?$)");
    std::set<std::string> seen;
    for (size_t i = 1; i < last; ++i) {
        const std::string line = chomp(raw[i]);
        std::smatch f;
        const bool may_be_field = !line.empty() && !(line[0] > ' ' && line[0] < 0x7F);  // a field line starts with a space
        if (may_be_field && std::regex_match(line, f, field_re) && FIELDS.count(f[1].str()) &&
            (!seen.count(f[1].str()) || f[1].str() == "answer")) {
            const std::string key = f[1].str(), val = trim(f[2].str());
            seen.insert(key);
            if (key == "state") e.it.state = val;
            else if (key == "check") {
                e.it.check = val.size() >= 2 && val.front() == '`' && val.back() == '`' ? val.substr(1, val.size() - 2) : val;
            } else if (key == "source") e.it.source = val;
            else if (key == "why") e.it.why = val;
            else if (key == "tries") e.it.tries = std::max(0, std::atoi(val.c_str()));
            else if (key == "question") e.it.question = val;
            else if (key == "options") {
                for (const auto & o : split(val, '|'))
                    if (!trim(o).empty()) e.it.options.push_back(trim(o));
            } else if (key == "answer") e.it.answers.push_back(val);
            else if (key == "done") e.it.done = val;
        } else {
            e.it.user_lines.push_back(line);
        }
    }
    return e;
}

// The state of an item as the checkbox and the fields say it: the checkbox is what the user changed last.
void normalize(entry & e) {
    item & it = e.it;
    if (it.state.empty() || !STATES.count(it.state)) {
        it.state = it.check.empty() ? "proposed" : "ready";
        e.dirty = true;
    }
    if (it.ticked && it.state != "done") {
        it.state = "done";
        e.dirty = true;
    } else if (!it.ticked && it.state == "done") {
        it.state = "ready";
        it.tries = 0;
        it.done.clear();
        e.dirty = true;
    }
}


std::string make_id(int n) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "B-%04d", n);
    return buf;
}

int id_in(const std::string & line) {
    static const std::regex re(R"(\bB-(\d{4,})\b)");
    int highest = 0;
    if (line.find("B-") == std::string::npos) return highest;
    for (std::sregex_iterator it(line.begin(), line.end(), re), end; it != end; ++it)
        highest = std::max(highest, std::atoi((*it)[1].str().c_str()));
    return highest;
}

// The items are the item lines between the "## Items" heading and the next "## " heading (the first one in the file
// when it has no such heading). Everything else is kept as it is: a "## " heading ends the list, and a checklist
// below it belongs to the user. A "###" heading between items stays with the item above it.
doc parse_doc(const std::string & text) {
    doc d;
    const auto L = split_raw(text, &d.final_nl);
    const size_t n = L.size();
    size_t crlf = 0;
    for (const auto & l : L) {
        if (!l.empty() && l.back() == '\r') ++crlf;
        d.highest = std::max(d.highest, id_in(l));
    }
    d.crlf = n > 0 && crlf * 2 > n;
    size_t heading = n;
    for (size_t i = 0; i < n; ++i)
        if (L[i].find('#') != std::string::npos && llm::vault::fold(trim(chomp(L[i]))).rfind("## items", 0) == 0) {
            heading = i;
            break;
        }
    d.headed = heading != n;
    const size_t scan = d.headed ? heading + 1 : 0;
    size_t first = n;
    for (size_t i = scan; i < n; ++i)
        if (is_item(chomp(L[i]))) {
            first = i;
            break;
        }
    size_t tail = n;
    for (size_t i = (first == n ? scan : first + 1); i < n; ++i)
        if (is_h2(L[i])) {
            tail = i;
            break;
        }
    if (first == n) {
        d.head.assign(L.begin(), L.begin() + long(tail));
        d.tail.assign(L.begin() + long(tail), L.end());
        return d;
    }
    d.head.assign(L.begin(), L.begin() + long(first));
    d.tail.assign(L.begin() + long(tail), L.end());
    std::vector<std::string> raw;
    for (size_t i = first; i < tail; ++i) {
        if (!raw.empty() && is_item(chomp(L[i]))) {
            d.entries.push_back(parse_entry(raw));
            raw.clear();
        }
        raw.push_back(L[i]);
    }
    if (!raw.empty()) d.entries.push_back(parse_entry(raw));
    std::set<std::string> used;
    for (auto & e : d.entries) {
        if (e.it.id.empty() || used.count(e.it.id)) {  // no ID, or an ID that a copied item has already
            e.it.id = make_id(++d.highest);
            if (e.it.source.empty()) e.it.source = "user";
            e.dirty = true;
        }
        used.insert(e.it.id);
        normalize(e);
    }
    return d;
}

std::vector<std::string> build_lines(const entry & e, bool crlf) {
    const item & it = e.it;
    std::vector<std::string> v;
    v.push_back(std::string("- [") + (it.state == "done" ? "x" : " ") + "] " + it.id + " " + one_line(it.title));
    v.push_back("  - state: " + it.state);
    if (!it.check.empty()) v.push_back("  - check: `" + one_line(it.check) + "`");
    if (!it.source.empty()) v.push_back("  - source: " + one_line(it.source));
    if (!it.why.empty()) v.push_back("  - why: " + one_line(it.why));
    v.push_back("  - tries: " + std::to_string(it.tries));
    if (!it.question.empty()) v.push_back("  - question: " + one_line(it.question));
    if (!it.options.empty()) {
        std::string o;
        for (const auto & x : it.options) o += (o.empty() ? "" : " | ") + one_line(x);
        v.push_back("  - options: " + o);
    }
    for (const auto & a : it.answers) v.push_back("  - answer: " + one_line(a));
    if (!it.done.empty()) v.push_back("  - done: " + one_line(it.done));
    for (const auto & u : it.user_lines) v.push_back(u);
    for (int i = 0; i < e.blank_after; ++i) v.push_back("");
    if (crlf)
        for (auto & l : v) l += "\r";
    return v;
}

std::string render(const doc & d) {
    std::string s;
    bool any = false;
    auto add = [&](const std::vector<std::string> & lines) {
        for (const auto & l : lines) {
            if (any) s += '\n';
            s += l;
            any = true;
        }
    };
    size_t size = 0;
    for (const auto * part : {&d.head, &d.tail})
        for (const auto & l : *part) size += l.size() + 1;
    for (const auto & e : d.entries)
        for (const auto & l : e.raw) size += l.size() + 1;
    s.reserve(size + 256);
    add(d.head);
    for (const auto & e : d.entries) {
        const bool crlf = e.raw.empty() ? d.crlf : (!e.raw[0].empty() && e.raw[0].back() == '\r');
        if (e.dirty) add(build_lines(e, crlf));
        else add(e.raw);
    }
    add(d.tail);
    if (any && d.final_nl) s += "\n";
    return s;
}

// The whole file, or false: an empty string from a file that could not be opened must not look like an empty note (a
// write would then replace the user's backlog). A reader that Obsidian or a scanner holds open gets 3 tries.
bool read_whole(const fs::path & file, std::string * out) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (read_into(file, out)) {
            std::error_code ec;
            const auto size = fs::file_size(file, ec);
            if (ec || size == out->size()) return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
}

struct stamp {
    std::uintmax_t size = 0;
    long long time = 0;
    bool operator!=(const stamp & o) const { return size != o.size || time != o.time; }
};

stamp stamp_of(const fs::path & p) {
    std::error_code ec;
    stamp s;
    s.size = fs::file_size(p, ec);
    s.time = ec ? 0 : fs::last_write_time(p, ec).time_since_epoch().count();
    return s;
}

// Reads the backlog, lets fn change it, and writes it when the text differs. A user's edit that lands between the read
// and the write makes the whole step run again on the new file.
bool transact(const fs::path & file, const std::function<bool(doc &, std::string *)> & fn, std::string * error) {
    std::error_code ec;
    if (!fs::is_regular_file(file, ec)) {
        if (error) *error = "no backlog note: " + to_utf8(file);
        return false;
    }
    note_lock lock(file);
    if (!lock.ok()) {
        if (error) *error = "the backlog is locked by another process: " + to_utf8(file);
        return false;
    }
    for (int attempt = 0; attempt < WRITE_TRIES; ++attempt) {
        const stamp before = stamp_of(file);
        std::string text;
        if (!read_whole(file, &text)) {
            if (error) *error = "cannot read " + to_utf8(file);
            return false;
        }
        doc d = parse_doc(text);
        if (!fn(d, error)) return false;
        const std::string out = render(d);
        if (out == text) return true;
        if (stamp_of(file) != before) continue;
        if (write_atomic(file, out)) return true;
        if (error) *error = "cannot write " + to_utf8(file);
        return false;
    }
    if (error) *error = "the backlog kept changing while it was written: " + to_utf8(file);
    return false;
}

goals parse_goals(const std::string & text) {
    goals g;
    const auto lines = split_lines(text);
    size_t close = 0;
    if (!lines.empty() && trim(lines[0]) == "---")
        for (size_t i = 1; i < lines.size(); ++i)
            if (trim(lines[i]) == "---") {
                close = i;
                break;
            }
    for (size_t i = 1; i < close; ++i) {
        const size_t c = lines[i].find(':');
        if (c == std::string::npos) continue;
        const std::string key = trim(lines[i].substr(0, c)), val = yaml_value(lines[i].substr(c + 1));
        if (key == "repo") g.repo = from_utf8(val);
        else if (key == "auto") {
            const std::string f = llm::vault::fold(val);
            g.on = !(f == "off" || f == "false" || f == "no");
        } else if (key == "priority") {
            const int v = std::atoi(val.c_str());
            if (v >= 1 && v <= 9) g.priority = v;
        } else if (key == "approve") g.approve_all = llm::vault::fold(val) == "all";
        else if (key == "daily_turns") {
            const int v = std::atoi(val.c_str());
            if (v > 0) g.daily_turns = v;
        }
    }
    for (size_t i = close ? close + 1 : 0; i < lines.size(); ++i) g.body += lines[i] + "\n";
    return g;
}

bool inside(const fs::path & root, const fs::path & p) {
    const fs::path r = p.lexically_normal().lexically_relative(root.lexically_normal());
    return !r.empty() && *r.begin() != "..";
}

}  // namespace

fs::path goals_path(const fs::path & vault, const project & p) { return vault / from_utf8(p.folder) / from_utf8(p.name + " goals.md"); }
fs::path backlog_path(const fs::path & vault, const project & p) { return vault / from_utf8(p.folder) / from_utf8(p.name + " backlog.md"); }

std::vector<project> projects(const fs::path & vault, std::string * warnings) {
    std::vector<project> out;
    std::error_code ec;
    for (fs::directory_iterator it(vault / "llm", ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_directory(ec)) continue;
        const std::string name = to_utf8(it->path().filename());
        if (name.empty() || name[0] == '.' || name == "daily") continue;
        const fs::path gp = it->path() / from_utf8(name + " goals.md");
        if (!fs::is_regular_file(gp, ec)) continue;
        project p;
        p.name = name;
        p.folder = "llm/" + name;
        p.g = parse_goals(read_file(gp));
        if (p.g.repo.empty() || !fs::is_directory(p.g.repo, ec)) {
            if (warnings) *warnings += "the goals note of " + name + " names no repository folder that exists\n";
            continue;
        }
        out.push_back(std::move(p));
    }
    std::sort(out.begin(), out.end(), [](const project & a, const project & b) {
        return a.g.priority != b.g.priority ? a.g.priority < b.g.priority : a.name < b.name;
    });
    return out;
}

project add(const fs::path & vault, const fs::path & repo_in, int priority, std::string * error) {
    std::error_code ec;
    fs::path repo = fs::weakly_canonical(fs::absolute(repo_in, ec), ec).lexically_normal();
    if (!repo.has_filename() && repo.has_parent_path() && repo != repo.root_path()) repo = repo.parent_path();
    if (!pipeline::is_git(repo)) {
        if (error) *error = "not a git repository: " + to_utf8(repo);
        return {};
    }
    if (inside(fs::weakly_canonical(repo, ec), fs::weakly_canonical(vault, ec))) {
        if (error) *error = "the vault is inside the repository: give a vault outside it";
        return {};
    }
    project p;
    p.folder = llm::vault::project_folder(vault, repo);
    p.name = p.folder.substr(4);
    fs::create_directories(vault / from_utf8(p.folder), ec);
    if (ec) {
        if (error) *error = "cannot write in the vault: " + ec.message();
        return {};
    }
    priority = std::clamp(priority, 1, 9);
    const fs::path gp = goals_path(vault, p), bp = backlog_path(vault, p);
    if (!fs::exists(gp, ec)) {
        const std::string t =
            "---\ntags: [llm/goals]\nrepo: " + yaml_str(to_utf8(repo)) + "\nauto: on\npriority: " + std::to_string(priority) +
            "\napprove: ask\ndaily_turns: 400\n---\n# " + p.name +
            " goals\n\nllm works on this project when you are away, and reports in the daily note. Write what you want below.\n"
            "Front matter: `auto` (on or off), `priority` (1 first), `approve` (ask: you tick each item the model proposes;\n"
            "all: it runs at once), `daily_turns` (model turns per day).\n\n## Now\n\n## Later\n\n## Never\n\n"
            "## Notes for the worker\n";
        if (!write_atomic(gp, t)) {
            if (error) *error = "cannot write " + to_utf8(gp);
            return {};
        }
    }
    if (!fs::exists(bp, ec)) {
        const std::string t =
            "---\ntags: [llm/backlog]\n---\n# " + p.name +
            " backlog\n\nItems run from the top. Move a line to change the order. Change `state` to `ready` to accept a "
            "proposed item.\n\n## Items\n\n## Notes\n\nText below this heading belongs to you. llm never changes it.\n";
        if (!write_atomic(bp, t)) {
            if (error) *error = "cannot write " + to_utf8(bp);
            return {};
        }
    }
    p.g = parse_goals(read_file(gp));
    return p;
}

std::vector<item> load(const fs::path & vault, const project & p, std::string * error) {
    std::vector<item> out;
    const bool ok = transact(backlog_path(vault, p), [&](doc & d, std::string *) {
        out.clear();
        for (const auto & e : d.entries) out.push_back(e.it);
        return true;
    }, error);
    if (!ok) out.clear();
    return out;
}

bool update(const fs::path & vault, const project & p, const std::string & id, const std::function<void(item &)> & change,
            std::string * error) {
    return transact(backlog_path(vault, p), [&](doc & d, std::string * err) {
        for (auto & e : d.entries)
            if (e.it.id == id) {
                change(e.it);
                e.it.id = id;
                e.dirty = true;
                return true;
            }
        if (err) *err = "item " + id + " is not in the backlog any more";
        return false;
    }, error);
}

std::string append(const fs::path & vault, const project & p, item it, std::string * error) {
    std::string id;
    const bool ok = transact(backlog_path(vault, p), [&](doc & d, std::string *) {
        entry e;
        e.it = it;
        e.it.id = make_id(d.highest + 1);
        if (e.it.state.empty() || !STATES.count(e.it.state)) e.it.state = e.it.check.empty() ? "proposed" : "ready";
        if (e.it.source.empty()) e.it.source = "user";
        e.dirty = true;
        e.blank_after = d.tail.empty() ? 0 : 1;
        if (d.entries.empty() && !d.headed) {
            if (!d.head.empty() && !blank(d.head.back())) d.head.push_back("");
            d.head.push_back(d.crlf ? "## Items\r" : "## Items");
            d.head.push_back(d.crlf ? "\r" : "");
            d.headed = true;
        } else if (d.entries.empty() && !d.head.empty() && !blank(d.head.back())) {
            d.head.push_back("");
        }
        id = e.it.id;
        d.entries.push_back(std::move(e));
        return true;
    }, error);
    return ok ? id : std::string();
}

std::optional<item> next_ready(const std::vector<item> & items) {
    for (const auto & it : items)
        if (it.state == "ready" && !it.check.empty()) return it;
    return std::nullopt;
}

std::string item_text(const item & it) {
    std::string s = it.title;
    std::vector<std::string> lines = it.user_lines;
    while (!lines.empty() && blank(lines.back())) lines.pop_back();
    for (const auto & l : lines) s += "\n" + l;
    return s;
}

std::string default_branch(const fs::path & repo, std::string * tip) {
    auto exists = [&](const std::string & b) {
        int rc = 1;
        const std::string out = pipeline::git(repo, {"rev-parse", "--verify", "--quiet", "refs/heads/" + b}, &rc);
        if (rc == 0 && tip) *tip = trim(out);
        return rc == 0;
    };
    if (tip) tip->clear();
    int rc = 1;
    const std::string sym = pipeline::git(repo, {"symbolic-ref", "--quiet", "--short", "refs/remotes/origin/HEAD"}, &rc);
    if (rc == 0) {
        const auto lines = split_lines(trim(sym));
        if (!lines.empty() && lines.back().rfind("origin/", 0) == 0) {
            const std::string b = lines.back().substr(7);
            if (!b.empty() && exists(b)) return b;
        }
    }
    for (const char * b : {"main", "master"})
        if (exists(b)) return b;
    rc = 1;
    const auto cur = split_lines(trim(pipeline::git(repo, {"rev-parse", "--abbrev-ref", "HEAD"}, &rc)));
    if (rc != 0 || cur.empty() || cur.back() == "HEAD" || cur.back().find(' ') != std::string::npos) return "";
    return exists(cur.back()) ? cur.back() : "";
}

}  // namespace llm::backlog
