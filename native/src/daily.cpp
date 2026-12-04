#include "daily.h"

#include "backlog.h"
#include "dirs.h"
#include "pipeline.h"
#include "server-common.h"
#include "vault.h"
#include "vault_text.h"

#include <algorithm>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <set>

namespace fs = std::filesystem;

namespace llm::daily {
namespace {

using namespace llm::vault::detail;

constexpr size_t LINE_MAX_BYTES = 8192;
constexpr size_t REPORT_MAX = 4000;
constexpr size_t QUESTIONS_SHOWN = 5;
constexpr size_t PROPOSALS_SHOWN = 10;
constexpr size_t MERGE_SHOWN = 20;
constexpr int ANSWER_DAYS = 7;

std::string str_of(const json & j, const char * key) {
    return j.is_object() && j.contains(key) && j.at(key).is_string() ? j.at(key).get<std::string>() : std::string();
}

long long num_of(const json & j, const char * key) {
    return j.is_object() && j.contains(key) && j.at(key).is_number() ? j.at(key).get<long long>() : 0;
}

// The last `max` bytes: the end of a report holds the worker's last words (a QUESTION line), and the end of a command's
// output holds the failure.
std::string cut_head(const std::string & s, size_t max) {
    if (s.size() <= max) return s;
    size_t from = s.size() - max;
    while (from < s.size() && (static_cast<unsigned char>(s[from]) & 0xC0) == 0x80) ++from;
    return "[...]\n" + s.substr(from);
}

std::string line_of(const run_record & r, size_t report_max) {
    json j = json::object();
    j["time"] = r.time;
    j["run"] = r.run;
    j["source"] = r.source;
    j["project"] = r.project;
    j["repo"] = cut(r.repo, 500);
    j["worktree"] = cut(r.worktree, 500);
    j["branch"] = cut(r.branch, 200);
    j["item"] = cut(r.item, 40);
    j["title"] = cut(r.title, 300);
    j["outcome"] = r.outcome;
    j["model"] = cut(r.model, 100);
    j["effort"] = cut(r.effort, 20);
    j["turns"] = r.turns;
    j["budget"] = r.budget;
    j["seconds"] = r.seconds;
    j["head_before"] = cut(r.head_before, 64);
    j["head_after"] = cut(r.head_after, 64);
    j["verify"] = cut(r.verify, 20);
    j["report"] = cut_head(r.report, report_max);
    j["check_tail"] = cut_head(r.check_tail, report_max);
    j["step"] = cut(r.step, 40);
    return j.dump_safe();
}

run_record record_of(const json & j) {
    run_record r;
    r.time = str_of(j, "time");
    r.run = str_of(j, "run");
    r.source = str_of(j, "source");
    r.project = str_of(j, "project");
    r.repo = str_of(j, "repo");
    r.worktree = str_of(j, "worktree");
    r.branch = str_of(j, "branch");
    r.item = str_of(j, "item");
    r.title = str_of(j, "title");
    r.outcome = str_of(j, "outcome");
    r.model = str_of(j, "model");
    r.effort = str_of(j, "effort");
    r.turns = int(num_of(j, "turns"));
    r.budget = int(num_of(j, "budget"));
    r.seconds = num_of(j, "seconds");
    r.head_before = str_of(j, "head_before");
    r.head_after = str_of(j, "head_after");
    r.verify = str_of(j, "verify");
    r.report = str_of(j, "report");
    r.check_tail = str_of(j, "check_tail");
    r.step = str_of(j, "step");
    return r;
}

std::string duration(long long seconds) {
    const long long m = (seconds + 30) / 60;
    if (m < 60) return std::to_string(m) + " min";
    return std::to_string(m / 60) + " h " + std::to_string(m % 60) + " min";
}

std::string last_line(const std::string & s) {
    const auto lines = split_lines(s);
    for (size_t i = lines.size(); i-- > 0;)
        if (!trim(lines[i]).empty()) return trim(lines[i]);
    return "";
}

std::string plural(size_t n, const char * one, const char * many) { return std::to_string(n) + " " + (n == 1 ? one : many); }

// What the user typed into a daily note.
// A question is named by its project and its ID: two projects can both have an item B-0005.
std::string question_key(const std::string & project, const std::string & qid) { return project + "\x1f" + qid; }

struct input {
    std::set<std::string> qids;                              // the key of every "### Q-..." heading
    std::map<std::string, std::vector<std::string>> ticked;  // question key -> options that carry a tick, as written
    std::map<std::string, std::string> answers;              // question key -> the text after "answer:"
    std::set<std::string> proposals;                         // "<project>\x1f<item id>" of a ticked proposal
};

std::string strip_label(const std::string & s) {
    static const std::regex re(R"(^[A-Za-z0-9]\) )");
    return std::regex_replace(s, re, "");
}

input parse_input(const std::string & text) {
    static const std::regex q_re(R"(^### (Q-\d+-\d+) (.+?) (B-\d{4,})(?: .*)?$)");
    static const std::regex more_re(R"(^\d+ more questions? waits?\.$)");
    static const std::regex tick_re(R"(^- \[[xX]\] (.+)$)");
    static const std::regex prop_re(R"(^- \[[xX]\] (.+?) (B-\d{4,}) .*$)");
    input in;
    std::string qid, section;
    bool in_answer = false;
    for (const auto & line : split_lines(text)) {
        std::smatch m;
        if (std::regex_match(line, m, q_re)) {
            qid = question_key(m[2].str(), m[1].str());
            in.qids.insert(qid);
            in_answer = false;
            continue;
        }
        if (!line.empty() && line[0] == '#') {
            qid.clear();
            in_answer = false;
            section = llm::vault::fold(trim(line));
            continue;
        }
        if (!qid.empty()) {
            if (std::regex_match(line, more_re)) {
                in_answer = false;  // the note's own line below the last question, not an answer
            } else if (std::regex_match(line, m, tick_re)) {
                in.ticked[qid].push_back(m[1].str());
                in_answer = false;
            } else if (line.rfind("- [ ]", 0) == 0) {
                in_answer = false;
            } else if (line.rfind("answer:", 0) == 0) {
                in.answers[qid] = line.substr(7);
                in_answer = true;
            } else if (in_answer) {
                in.answers[qid] += "\n" + line;
            }
        } else if (section.rfind("## proposed items", 0) == 0 && std::regex_match(line, m, prop_re)) {
            in.proposals.insert(m[1].str() + "\x1f" + m[2].str());
        }
    }
    for (auto & a : in.answers) a.second = trim(a.second);
    return in;
}

// The id of a question: the first word of an item's question field.
std::string question_id(const std::string & q) { return q.substr(0, q.find(' ')); }

std::string question_text(const std::string & q) {
    const size_t sp = q.find(' ');
    return sp == std::string::npos ? "" : trim(q.substr(sp + 1));
}

// An item that waits for a check command: the user is asked for it.
void ask_for_checks(const fs::path & vault, const std::vector<backlog::project> & projs, std::string * warnings) {
    for (const auto & p : projs) {
        std::string err;
        const auto items = backlog::load(vault, p, &err);
        if (!err.empty() && warnings) *warnings += "backlog of " + p.name + ": " + err + "\n";
        for (const auto & it : items) {
            if ((it.state != "proposed" && it.state != "ready") || !it.check.empty() || !it.question.empty()) continue;
            backlog::update(vault, p, it.id, [](backlog::item & x) {
                if ((x.state != "proposed" && x.state != "ready") || !x.check.empty() || !x.question.empty()) return;
                x.state = "blocked";
                x.question = "Q-" + x.id.substr(2) + "-" + std::to_string(x.answers.size() + 1) +
                             " The item has no check command. Give a command that fails now and passes when the item is done.";
                x.options.clear();
            }, &err);
        }
    }
}

struct question {
    std::string project, id, item_id, title, text;
    std::vector<std::string> options;
};

}  // namespace

fs::path runs_file() {
    const fs::path d = dirs::state() / "auto";
    std::error_code ec;
    fs::create_directories(d, ec);
    return d / "runs.jsonl";
}

std::string now_iso() { return now_text("%Y-%m-%dT%H:%M:%S"); }
std::string today() { return now_text("%Y-%m-%d"); }

void append_run(const run_record & r) {
    run_record x = r;
    if (x.time.empty()) x.time = now_iso();
    std::string line;
    try {
        line = line_of(x, REPORT_MAX);
        for (size_t report = REPORT_MAX; line.size() >= LINE_MAX_BYTES && report > 0; report /= 2) line = line_of(x, report);
        if (line.size() >= LINE_MAX_BYTES) {
            x.report.clear();
            x.check_tail.clear();
            line = line_of(x, 0);
        }
    } catch (const std::exception &) {
        return;
    }
    line += "\n";
    std::ofstream f(runs_file(), std::ios::binary | std::ios::app);
    f.write(line.data(), std::streamsize(line.size()));
}

namespace {

// The parsed records of runs.jsonl, kept between calls. The file is only appended: a file that grew is read from where
// the last read stopped, after a check that the last line read is still in its place. Any other change reads it all.
struct runs_cache {
    std::mutex mu;
    std::shared_ptr<std::vector<run_record>> records = std::make_shared<std::vector<run_record>>();
    std::uintmax_t offset = 0;  // the bytes parsed: whole lines only
    long long mtime = 0;
    std::uintmax_t size = 0;
    std::string last;  // the last whole line parsed, with its "\n"
    std::string rest;  // bytes after the last "\n": a line that is being written, or a file without a final "\n"
};

runs_cache & cache() {
    static runs_cache c;
    return c;
}

void add_lines(std::vector<run_record> & out, const std::string & text, size_t from, size_t to) {
    for (size_t b = from; b < to;) {
        size_t e = text.find('\n', b);
        if (e == std::string::npos || e > to) e = to;
        if (e > b) {
            const json j = json::parse_no_throw(text.substr(b, e - b));
            if (!j.is_discarded() && j.is_object()) out.push_back(record_of(j));
        }
        b = e + 1;
    }
}

// Reads the bytes from `from` to the end of the file.
bool read_from(const fs::path & file, std::uintmax_t from, std::string * out) {
    out->clear();
    std::ifstream f(file, std::ios::binary);
    if (!f) return false;
    f.seekg(std::streamoff(from));
    if (!f) return false;
    for (;;) {
        const size_t at = out->size();
        out->resize(at + 65536);
        f.read(out->data() + at, 65536);
        out->resize(at + size_t(f.gcount()));
        if (!f) break;
    }
    return true;
}

// Every record, in file order. The vector is shared: the caller must not keep it longer than it needs it.
std::shared_ptr<const std::vector<run_record>> all_records() {
    runs_cache & c = cache();
    std::lock_guard<std::mutex> lk(c.mu);
    const fs::path file = runs_file();
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(file, ec);
    if (ec) {  // no file: no records
        c.records = std::make_shared<std::vector<run_record>>();
        c.offset = c.size = 0;
        c.mtime = 0;
        c.last.clear();
        c.rest.clear();
        return c.records;
    }
    const auto t = fs::last_write_time(file, ec);
    const long long mtime = ec ? 0 : static_cast<long long>(t.time_since_epoch().count());
    if (ec || size != c.size || mtime != c.mtime) {
        std::string text;
        bool appended = false;
        if (!ec && c.offset > 0 && size >= c.offset && read_from(file, c.offset - c.last.size(), &text) &&
            text.compare(0, c.last.size(), c.last) == 0) {
            appended = true;
            text.erase(0, c.last.size());
        }
        if (!appended && !read_from(file, 0, &text)) text.clear();
        if (!appended || c.records.use_count() > 1) {  // a caller still reads the old vector: change a copy
            auto fresh = std::make_shared<std::vector<run_record>>();
            if (appended) *fresh = *c.records;
            c.records = fresh;
        }
        if (!appended) {
            c.offset = 0;
            c.last.clear();
        }
        // `text` starts at a line start: the end of the last whole line, or the start of the file.
        const size_t end = text.rfind('\n');
        const size_t whole = end == std::string::npos ? 0 : end + 1;
        add_lines(*c.records, text, 0, whole);
        if (whole > 0) {
            const size_t prev = whole >= 2 ? text.rfind('\n', whole - 2) : std::string::npos;
            const size_t from = prev == std::string::npos ? 0 : prev + 1;
            c.last = text.substr(from, whole - from);
        }
        c.offset += whole;
        c.rest = text.substr(whole);
        c.size = ec ? 0 : size;
        c.mtime = mtime;
        if (c.last.empty()) c.offset = 0, c.size = 0;  // nothing to check an append against: read it all next time
    }
    if (c.rest.empty()) return c.records;
    // The original reader parsed a last line without "\n" too; it is not kept, since it may still grow.
    auto with_rest = std::make_shared<std::vector<run_record>>(*c.records);
    add_lines(*with_rest, c.rest, 0, c.rest.size());
    return with_rest;
}

}  // namespace

std::shared_ptr<const std::vector<run_record>> runs_shared() { return all_records(); }

std::vector<run_record> runs_on(const std::string & date) {
    std::vector<run_record> out;
    const auto all = all_records();
    for (const auto & r : *all)
        if (r.time.compare(0, date.size(), date) == 0) out.push_back(r);
    return out;
}

namespace {

struct tally {
    int accepted = 0, failed = 0, questions = 0;
    std::set<std::string> tried, accepted_items;
    std::map<std::string, std::string> first_outcome;  // item -> the outcome of its first run
    long long turns_of_accepted = 0, seconds = 0;
};

bool failure_outcome(const std::string & o) { return o == "check_failed" || o == "rejected" || o == "timeout" || o == "crashed"; }

std::string percent(int a, int b) { return b ? std::to_string(int(100.0 * a / b + 0.5)) + "%" : std::string("n/a"); }

// Local seconds since 1970 of "YYYY-MM-DDTHH:MM:SS"; 0 for a bad text.
long long epoch_of(const std::string & t) {
    std::tm tm{};
    if (std::sscanf(t.c_str(), "%d-%d-%dT%d:%d:%d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec) != 6)
        return 0;
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
    tm.tm_isdst = -1;
    return static_cast<long long>(std::mktime(&tm));
}

void add_to(tally & t, const run_record & r, const std::set<std::string> & accepted_items) {
    const std::string key = r.project + "/" + r.item;
    if (r.item.empty()) return;
    t.tried.insert(key);
    t.first_outcome.emplace(key, r.outcome);
    if (r.outcome == "accepted") ++t.accepted, t.accepted_items.insert(key);
    else if (failure_outcome(r.outcome)) ++t.failed;
    else if (r.outcome == "question") ++t.questions;
    t.seconds += r.seconds;
    if (accepted_items.count(key)) t.turns_of_accepted += r.turns;
}

std::string tally_line(const std::string & name, const tally & t) {
    int first_try = 0;
    for (const auto & k : t.tried)
        if (t.first_outcome.count(k) && t.first_outcome.at(k) == "accepted") ++first_try;
    char turns[32];
    std::snprintf(turns, sizeof turns, "%.1f", t.accepted ? double(t.turns_of_accepted) / t.accepted : 0.0);
    return "  " + name + ": " + std::to_string(t.tried.size()) + " items tried, " + std::to_string(t.accepted) + " accepted, pass rate " +
           percent(t.accepted, t.accepted + t.failed) + ", first-try rate " + percent(first_try, int(t.tried.size())) + ", " +
           std::to_string(t.questions) + " questions, " + (t.accepted ? std::string(turns) : std::string("n/a")) +
           " turns for each accepted item, model time " + duration(t.seconds) + "\n";
}

}  // namespace

std::string stats(int days, const std::string & project) {
    const std::string first_date = date_minus(today(), std::max(0, days - 1));
    std::vector<run_record> runs;
    const std::string want = llm::vault::fold(project);
    const auto all = runs_shared();
    for (const auto & r : *all)
        if (r.time.compare(0, 10, first_date) >= 0 && (project.empty() || llm::vault::fold(r.project) == want))
            runs.push_back(r);
    std::set<std::string> accepted_items;
    std::map<std::string, std::string> model_of;  // run id -> the model of the child that did it
    for (const auto & r : runs) {
        if (r.source == "supervisor" && r.outcome == "accepted") accepted_items.insert(r.project + "/" + r.item);
        if (r.source == "auto" && !r.run.empty()) model_of[r.run] = r.model;
    }
    std::map<std::string, tally> per_project, per_model;
    tally total;
    long long ran = 0, started_at = 0;
    for (const auto & r : runs) {
        if (r.source != "supervisor") continue;
        if (r.outcome == "started") started_at = epoch_of(r.time);
        else if (r.outcome == "stopped" && started_at) ran += std::max(0LL, epoch_of(r.time) - started_at), started_at = 0;
        if (r.item.empty()) continue;
        add_to(per_project[r.project], r, accepted_items);
        add_to(total, r, accepted_items);
        const auto m = model_of.find(r.run);
        add_to(per_model[m == model_of.end() || m->second.empty() ? std::string("unknown") : m->second], r, accepted_items);
    }
    if (started_at) ran += std::max(0LL, static_cast<long long>(std::time(nullptr)) - started_at);  // a supervisor still running
    std::string out = "Auto mode, last " + std::to_string(days) + (days == 1 ? " day" : " days") + (project.empty() ? "" : ", project " + project) + "\n";
    if (total.tried.empty()) out += "  no item was tried\n";
    else out += tally_line("all", total);
    for (const auto & kv : per_project) out += tally_line("project " + kv.first, kv.second);
    for (const auto & kv : per_model) out += tally_line("model " + kv.first, kv.second);
    if (ran > 0) {
        const double idle = std::max(0.0, 1.0 - double(total.seconds) / double(ran));
        out += "  the supervisor ran " + duration(ran) + ", model time " + duration(total.seconds) + ", idle share " +
               std::to_string(int(idle * 100 + 0.5)) + "%\n";
    }
    return out;
}

std::vector<run_record> runs_all() { return *all_records(); }

std::string write(const fs::path & vault, const std::string & date, std::string * error) {
    static const std::regex date_re(R"(^\d{4}-\d{2}-\d{2}$)");
    if (!std::regex_match(date, date_re)) {
        if (error) *error = "the date is YYYY-MM-DD: " + date;
        return "";
    }
    const fs::path path = vault / "llm" / "daily" / from_utf8(date + ".md");
    std::string warnings;
    const auto projs = backlog::projects(vault, &warnings);
    ask_for_checks(vault, projs, &warnings);
    std::map<std::string, std::string> bases;  // repository -> its default branch: git is asked once per note
    auto base_of = [&](const fs::path & repo) {
        const std::string key = to_utf8(repo);
        auto at = bases.find(key);
        if (at == bases.end()) at = bases.emplace(key, backlog::default_branch(repo)).first;
        return at->second;
    };
    for (const auto & p : projs)
        if (p.g.on && (!pipeline::is_git(p.g.repo) || base_of(p.g.repo).empty()))
            warnings += p.name + ": the repository is not a git repository with a commit; auto mode skips it\n";
    const std::vector<run_record> runs = runs_on(date);
    std::error_code ec;
    const input prior = parse_input(fs::is_regular_file(path, ec) ? read_file(path) : "");

    // questions and proposals
    std::vector<question> questions;
    struct proposal { std::string project, id, title, check; };
    std::vector<proposal> proposals;
    std::vector<std::vector<backlog::item>> loaded;  // by the index in projs, in file order: the merge list reads them too
    loaded.reserve(projs.size());
    for (const auto & p : projs) {
        std::string err;
        loaded.push_back(backlog::load(vault, p, &err));
        auto items = loaded.back();
        std::stable_sort(items.begin(), items.end(), [](const backlog::item & a, const backlog::item & b) { return a.id < b.id; });
        for (const auto & it : items) {
            if (it.state == "blocked" && !it.question.empty())
                questions.push_back({p.name, question_id(it.question), it.id, it.title, question_text(it.question), it.options});
            else if (it.state == "proposed" && !it.check.empty())
                proposals.push_back({p.name, it.id, it.title, it.check});
        }
    }

    // numbers
    struct sums { int runs = 0, accepted = 0, failed = 0, turns = 0, tasks = 0, tasks_done = 0; long long seconds = 0; };
    std::map<std::string, sums> per;
    int accepted = 0, failed = 0;
    long long worked = 0;
    for (const auto & r : runs) {
        if (r.source == "supervisor" && r.project.empty()) continue;
        sums & s = per[r.project];
        if (r.source == "supervisor") {
            if (r.outcome == "accepted") ++s.accepted, ++accepted;
            else if (r.outcome == "check_failed" || r.outcome == "rejected" || r.outcome == "timeout" || r.outcome == "crashed")
                ++s.failed, ++failed;
            continue;
        }
        ++s.runs;
        s.turns += r.turns;
        s.seconds += r.seconds;
        worked += r.seconds;
        if (r.source == "tui") {
            ++s.tasks;
            if (r.outcome == "finished") ++s.tasks_done;
        }
    }
    int working_projects = 0;
    for (const auto & kv : per)
        if (kv.second.runs > 0) ++working_projects;

    std::string t = "---\ntags: [llm/daily]\ndate: " + date + "\nwritten: " + yaml_str(now_text("%Y-%m-%d %H:%M")) +
                    "\n---\n# " + date + "\n\n";
    const std::string waits =
        std::to_string(questions.size()) + (questions.size() == 1 ? " question waits" : " questions wait") + " for you.";
    if (runs.empty()) {
        t += "No work was recorded on this day." + (questions.empty() ? std::string() : " " + waits);
    } else {
        t += "Worked " + duration(worked) + " on " + plural(size_t(working_projects), "project", "projects") + ". " +
             plural(size_t(accepted), "item", "items") + " accepted, " + std::to_string(failed) + " failed" +
             (questions.empty() ? std::string(".") : ", " + waits);
    }
    t += "\n\n";

    if (!warnings.empty()) {
        t += "## Warnings\n\n";
        for (const auto & w : split_lines(warnings))
            if (!trim(w).empty()) t += "- " + w + "\n";
        t += "\n";
    }

    if (!questions.empty()) {
        t += "## Questions (" + std::to_string(questions.size()) + ")\n\n";
        for (size_t i = 0; i < questions.size() && i < QUESTIONS_SHOWN; ++i) {
            const question & q = questions[i];
            t += "### " + q.id + " " + q.project + " " + q.item_id + " " + q.title + "\n" + q.text + "\n";
            const std::string key = question_key(q.project, q.id);
            const auto tk = prior.ticked.find(key);
            for (const auto & o : q.options) {
                const bool on = tk != prior.ticked.end() && std::find(tk->second.begin(), tk->second.end(), o) != tk->second.end();
                t += std::string(on ? "- [x] " : "- [ ] ") + o + "\n";
            }
            const auto a = prior.answers.find(key);
            t += "answer:" + (a != prior.answers.end() && !a->second.empty() ? " " + a->second : std::string()) + "\n\n";
        }
        if (questions.size() > QUESTIONS_SHOWN) {
            const size_t more = questions.size() - QUESTIONS_SHOWN;
            t += std::to_string(more) + " more " + (more == 1 ? "question waits" : "questions wait") + ".\n\n";
        }
    }

    if (!proposals.empty()) {
        t += "## Proposed items (" + std::to_string(proposals.size()) + ")\n\nTick an item to accept it.\n\n";
        for (size_t i = 0; i < proposals.size() && i < PROPOSALS_SHOWN; ++i) {
            const proposal & p = proposals[i];
            const bool on = prior.proposals.count(p.project + "\x1f" + p.id) > 0;
            t += std::string(on ? "- [x] " : "- [ ] ") + p.project + " " + p.id + " " + p.title + " (check: `" + p.check + "`)\n";
        }
        t += "\n";
    }

    // work on llm/auto that the default branch does not have
    std::string merge;
    for (size_t pi = 0; pi < projs.size(); ++pi) {
        const backlog::project & p = projs[pi];
        const fs::path & repo = p.g.repo;
        int rc = 1;
        if (!pipeline::is_git(repo)) continue;
        pipeline::git(repo, {"rev-parse", "--verify", "--quiet", "refs/heads/llm/auto"}, &rc);
        if (rc != 0) continue;
        const std::string base = base_of(repo);
        if (base.empty() || base == "llm/auto") continue;
        rc = 1;
        const std::string log = pipeline::git(repo, {"log", "--no-color", "--date=format:%Y-%m-%d %H:%M",
                                                     "--format=%H%x1f%ad%x1f%s%x1e", base + "..llm/auto"}, &rc);
        if (rc != 0) continue;
        std::string lines;
        size_t count = 0;
        // The check command of each accepted item, by the short hash of its commit.
        std::map<std::string, std::string> checks;
        {
            for (const auto & it : loaded[pi]) {
                const size_t at = it.done.find("commit ");
                if (it.state == "done" && at != std::string::npos) checks[trim(it.done.substr(at + 7))] = it.check;
            }
        }
        for (const auto & rec : split(log, '\x1e')) {
            const auto f = split(trim(rec), '\x1f');
            if (f.size() < 3) continue;
            const std::string h = f[0].size() >= 40 ? f[0].substr(f[0].size() - 40) : "";
            if (h.empty() || h.find_first_not_of("0123456789abcdef") != std::string::npos) continue;
            if (++count > MERGE_SHOWN) continue;
            // A commit that changes a test, a check or the file that its own check names needs a closer look.
            bool own_check = false;
            const std::string check = checks.count(h.substr(0, 10)) ? checks[h.substr(0, 10)] : "";
            for (const auto & file : split_lines(pipeline::git(repo, {"show", "--name-only", "--format=", h}))) {
                const std::string low = llm::vault::fold(trim(file));
                if (low.empty()) continue;
                if (low.find("test") != std::string::npos || low.find("check") != std::string::npos ||
                    (!check.empty() && check.find(trim(file)) != std::string::npos))
                    own_check = true;
            }
            lines += "- " + f[2] + ": [[" + p.folder + "/commits/" + llm::vault::commit_note_stem(f[1], h, f[2]) + "|" +
                     h.substr(0, 10) + "]]" + (own_check ? " (changes its own check, look closely)" : "") + "\n";
        }
        if (count == 0) continue;
        merge += "### " + p.name + ": " + plural(count, "commit", "commits") + " on `llm/auto`\n" + lines;
        if (count > MERGE_SHOWN) merge += std::to_string(count - MERGE_SHOWN) + " older commits are not listed.\n";
        merge += "\nTo take the work: `git -C \"" + to_utf8(repo) + "\" merge llm/auto`\n\n";
    }
    if (!merge.empty()) t += "## Ready to merge\n\n" + merge;

    // failed or parked
    std::vector<std::string> bad;
    {
        std::map<std::string, size_t> at;  // key -> index in bad
        for (const auto & r : runs) {
            std::string key, line;
            if (r.source == "supervisor" &&
                (r.outcome == "check_failed" || r.outcome == "rejected" || r.outcome == "timeout" || r.outcome == "crashed" ||
                 r.outcome == "question")) {
                key = "s\x1f" + r.project + "\x1f" + r.item;
                line = "- " + r.project + " " + r.item + ": " + r.outcome;
                const std::string tail = last_line(r.check_tail.empty() ? r.report : r.check_tail);
                if (!tail.empty()) line += ". Last output: `" + cut(tail, 160) + "`";
            } else if (r.source == "tui" && (r.outcome == "incomplete" || r.outcome == "stopped")) {
                key = "t\x1f" + r.project + "\x1f" + r.title;
                line = "- " + r.project + " \"" + cut(r.title, 80) + "\": " + r.outcome;
            } else {
                continue;
            }
            const auto f = at.find(key);
            if (f == at.end()) at[key] = bad.size(), bad.push_back(line);
            else bad[f->second] = line;
        }
    }
    if (!bad.empty()) {
        t += "## Failed or parked\n\n";
        for (const auto & l : bad) t += l + "\n";
        t += "\n";
    }

    t += "## Numbers\n\n";
    if (per.empty()) {
        t += "No runs.\n";
    } else {
        t += "| Project | Runs | Accepted | Failed | Turns | Model time |\n|---|---|---|---|---|---|\n";
        for (const auto & kv : per)
            t += "| " + kv.first + " | " + std::to_string(kv.second.runs) + " | " + std::to_string(kv.second.accepted) + " | " +
                 std::to_string(kv.second.failed) + " | " + std::to_string(kv.second.turns) + " | " +
                 duration(kv.second.seconds) + " |\n";
    }
    {
        int ta = 0, tf = 0, pa = 0, pf = 0;
        const std::string from = date_minus(date, 7);
        const auto all = runs_shared();
        for (const auto & r : *all) {
            if (r.source != "supervisor" || (r.outcome != "accepted" && !failure_outcome(r.outcome))) continue;
            const std::string d = r.time.substr(0, 10);
            int & a = d == date ? ta : pa;
            int & f = d == date ? tf : pf;
            if (d != date && !(d >= from && d < date)) continue;
            (r.outcome == "accepted" ? a : f) += 1;
        }
        t += "\nPass rate today: " + percent(ta, ta + tf) + " (" + std::to_string(ta) + " of " + std::to_string(ta + tf) +
             "). The 7 days before: " + percent(pa, pa + pf) + " (" + std::to_string(pa) + " of " + std::to_string(pa + pf) + ").\n";
    }
    bool any_tui = false;
    for (const auto & kv : per) any_tui = any_tui || kv.second.tasks > 0;
    if (any_tui) {
        t += "\n## Your tasks today\n\n";
        for (const auto & kv : per)
            if (kv.second.tasks > 0)
                t += "- " + kv.first + ": " + plural(size_t(kv.second.tasks), "task", "tasks") + " in the TUI, " +
                     std::to_string(kv.second.tasks_done) + " finished.\n";
    }

    if (!write_if_changed(path, t)) {
        if (error) *error = "cannot write " + to_utf8(path);
        return "";
    }
    return "llm/daily/" + date;
}

std::vector<std::string> take_answers(const fs::path & vault) {
    std::vector<std::string> changes;
    std::string warnings;
    const auto projs = backlog::projects(vault, &warnings);
    const std::string now = today();
    // A backlog read here stays valid until an update below writes it: the same open question shows in several notes.
    std::map<std::string, std::vector<backlog::item>> loaded;
    for (int back = 0; back < ANSWER_DAYS; ++back) {
        const std::string date = date_minus(now, back);
        std::error_code ec;
        const fs::path note = vault / "llm" / "daily" / from_utf8(date + ".md");
        if (!fs::is_regular_file(note, ec)) continue;
        const input in = parse_input(read_file(note));

        for (const auto & qkey : in.qids) {
            const size_t sep = qkey.find('\x1f');
            const std::string qproject = qkey.substr(0, sep), qid = qkey.substr(sep + 1);
            std::vector<std::string> parts;
            bool drop = false;
            if (const auto tk = in.ticked.find(qkey); tk != in.ticked.end())
                for (const auto & o : tk->second) {
                    const std::string text = trim(strip_label(o));
                    if (text.empty()) continue;
                    parts.push_back(text);
                    if (llm::vault::fold(text).rfind("drop", 0) == 0) drop = true;
                }
            std::string typed;
            if (const auto a = in.answers.find(qkey); a != in.answers.end()) typed = a->second;
            for (char & c : typed)
                if (c == '\n' || c == '\r') c = ' ';
            typed = trim(typed);
            if (!typed.empty()) {
                parts.push_back(typed);
                if (llm::vault::fold(typed).rfind("drop", 0) == 0) drop = true;
            }
            if (parts.empty()) continue;
            std::string answer;
            for (const auto & x : parts) answer += (answer.empty() ? "" : "; ") + x;

            for (const auto & p : projs) {
                if (p.name != qproject) continue;
                std::string err;
                std::vector<backlog::item> items;
                if (const auto at = loaded.find(p.name); at != loaded.end()) {
                    items = at->second;
                } else {
                    items = backlog::load(vault, p, &err);
                    if (err.empty()) loaded[p.name] = items;
                }
                for (const auto & it : items) {
                    if (it.state != "blocked" || it.question.empty() || question_id(it.question) != qid) continue;
                    std::string result;
                    const bool ok = backlog::update(vault, p, it.id, [&](backlog::item & x) {
                        x.answers.push_back(date + ": " + answer);
                        x.question.clear();
                        x.options.clear();
                        static const std::regex tick(R"(`([^`]+)`)");
                        std::smatch m;
                        if (x.check.empty() && std::regex_search(typed, m, tick)) x.check = trim(m[1].str());
                        x.tries = 0;
                        // An item that llm made for itself (a merge conflict) is settled by the answer: llm reads the
                        // answer and does what it says. The user's items go back to work.
                        x.state = drop ? "dropped" : x.source == "supervisor" ? "done" : "ready";
                        result = x.state;
                    }, &err);
                    loaded.erase(p.name);
                    if (ok) changes.push_back(it.id + " " + p.name + ": answered " + qid + ", now " + result);
                }
            }
        }

        for (const auto & key : in.proposals) {
            const size_t sep = key.find('\x1f');
            const std::string pname = key.substr(0, sep), id = key.substr(sep + 1);
            for (const auto & p : projs) {
                if (p.name != pname) continue;
                std::string err;
                bool changed = false;
                backlog::update(vault, p, id, [&](backlog::item & x) {
                    if (x.state == "proposed" && !x.check.empty()) {
                        x.state = "ready";
                        x.tries = 0;
                        changed = true;
                    }
                }, &err);
                loaded.erase(p.name);
                if (changed) changes.push_back(id + " " + p.name + ": accepted, now ready");
            }
        }
    }
    return changes;
}

}  // namespace llm::daily
