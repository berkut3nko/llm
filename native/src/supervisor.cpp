#include "supervisor.h"

#include "agent.h"
#include "backlog.h"
#include "check.h"
#include "daily.h"
#include "dirs.h"
#include "host.h"
#include "ipc.h"
#include "memory.h"
#include "permissions.h"
#include "pipeline.h"
#include "proc.h"
#include "server-common.h"
#include "settings.h"
#include "vault.h"
#include "vault_text.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>

namespace fs = std::filesystem;

namespace llm::supervisor {
namespace {

using namespace llm::vault::detail;

constexpr int NAP_SLICE_MS = 200;
constexpr int BUSY_NAP_S = 60;
constexpr int IDLE_NAP_S = 300;
constexpr int MAX_TRIES = 3;
constexpr size_t WORKER_TASKS_MAX = 3;  // TASK: lines taken from 1 report
constexpr int MAX_FAILS_PER_DAY = 2;
constexpr int KEEP_LOG_DAYS = 14;
constexpr size_t GOALS_TEXT_MAX = 6000;
constexpr size_t RECENT_MAX = 3;
const char * const BRANCH = "llm/auto";

// What the control socket reads and what the loop reads: a few flags and the line of the item that runs.
struct control {
    std::atomic<bool> paused{false}, stop_after{false}, stop_now{false}, child_stop{false}, interrupted{false};
    std::mutex mu;
    std::string project, item, title;
    double started = 0;
    std::vector<std::string> recent;
};

double now_s() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void say(const std::string & s) {
    std::printf("[%s] %s\n", now_text("%H:%M:%S").c_str(), s.c_str());
    std::fflush(stdout);
}

std::string path_text(const fs::path & p) { return to_utf8(p); }

// The seconds since 1970 of the next HH:MM on this machine's clock; 0 for a bad text.
long long next_clock(const std::string & hhmm) {
    int h = 0, m = 0;
    if (std::sscanf(hhmm.c_str(), "%d:%d", &h, &m) != 2 || h < 0 || h > 23 || m < 0 || m > 59) return 0;
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    tm.tm_hour = h;
    tm.tm_min = m;
    tm.tm_sec = 0;
    tm.tm_isdst = -1;
    std::time_t t = std::mktime(&tm);
    if (t <= now) {
        tm.tm_mday += 1;
        tm.tm_isdst = -1;
        t = std::mktime(&tm);
    }
    return static_cast<long long>(t);
}

long long now_epoch() { return static_cast<long long>(std::time(nullptr)); }

// The default branch of each repository, asked from git once in one pass of the loop. Each pass starts empty: the user
// may change the branches between passes.
std::map<std::string, std::string> & pass_bases() {
    static std::map<std::string, std::string> m;
    return m;
}

void new_pass() { pass_bases().clear(); }

std::string base_branch(const fs::path & repo) {
    auto & m = pass_bases();
    const std::string key = to_utf8(repo);
    auto at = m.find(key);
    if (at == m.end()) at = m.emplace(key, backlog::default_branch(repo)).first;
    return at->second;
}

// A number that changes when a note that the supervisor depends on changes.
long long notes_stamp(const fs::path & vault, const std::vector<backlog::project> & projs) {
    long long sum = 0;
    for (const auto & p : projs) {  // a new commit on the default branch is new work too
        std::string h;
        if (backlog::default_branch(p.g.repo, &h).empty()) continue;
        for (unsigned char ch : h) sum += ch;
    }
    std::error_code ec;
    auto add = [&](const fs::path & p) {
        const auto t = fs::last_write_time(p, ec);
        if (!ec) sum += static_cast<long long>(t.time_since_epoch().count() % 1000000007LL);
        ec.clear();
    };
    add(vault / "llm" / "daily" / from_utf8(daily::today() + ".md"));
    for (const auto & p : projs) {
        add(backlog::goals_path(vault, p));
        add(backlog::backlog_path(vault, p));
    }
    return sum;
}

std::string git_line(const fs::path & repo, const std::vector<std::string> & args, int * rc = nullptr) {
    int code = 1;
    const std::string out = pipeline::git(repo, args, &code);
    if (rc) *rc = code;
    std::string last;
    for (const auto & ln : split_lines(out))
        if (!trim(ln).empty()) last = trim(ln);
    return last;
}

bool git_ok(const fs::path & repo, const std::vector<std::string> & args) {
    int rc = 1;
    pipeline::git(repo, args, &rc);
    return rc == 0;
}

// The text of the last `n` lines.
std::string tail_text(const std::string & s, size_t n) {
    const auto ls = split_lines(s);
    std::string out;
    for (size_t i = ls.size() > n ? ls.size() - n : 0; i < ls.size(); ++i) out += ls[i] + "\n";
    return trim(out);
}

std::string last_line(const std::string & s) {
    const auto ls = split_lines(s);
    for (size_t i = ls.size(); i-- > 0;)
        if (!trim(ls[i]).empty()) return trim(ls[i]);
    return "";
}

// The "QUESTION: ..." line at the end of a worker's report, and the "OPTIONS: a) ... | b) ..." line after it.
bool parse_question(const std::string & report, std::string * question, std::vector<std::string> * options) {
    const auto lines = split_lines(report);
    for (size_t i = lines.size(); i-- > 0;) {
        const std::string l = trim(lines[i]);
        if (l.rfind("QUESTION:", 0) != 0) continue;
        *question = trim(l.substr(9));
        options->clear();
        for (size_t k = i + 1; k < lines.size(); ++k) {
            const std::string o = trim(lines[k]);
            if (o.rfind("OPTIONS:", 0) != 0) continue;
            for (const auto & x : split(o.substr(8), '|'))
                if (!trim(x).empty()) options->push_back(trim(x));
            break;
        }
        return !question->empty();
    }
    return false;
}

bool fails_today(const std::vector<daily::run_record> & runs, const std::string & project, const std::string & item, int * n) {
    int count = 0;
    for (const auto & r : runs)
        if (r.source == "supervisor" && r.project == project && r.item == item &&
            (r.outcome == "check_failed" || r.outcome == "rejected" || r.outcome == "timeout" || r.outcome == "crashed"))
            ++count;
    *n = count;
    return count >= MAX_FAILS_PER_DAY;
}

// ------------------------------------------------------------------ the worktree

struct prepared {
    fs::path wt;
    std::string base;
    bool conflict = false;
    std::string error;
};

// "discard the auto work" is an answer to the merge question: llm acts on it here, before it merges.
void apply_merge_answer(const fs::path & vault, const backlog::project & p, const fs::path & wt, const std::string & base) {
    std::string err;
    for (const auto & it : backlog::load(vault, p, &err)) {
        if (it.source != "supervisor" || it.state != "done" || !it.done.empty() || it.answers.empty()) continue;
        const bool discard = llm::vault::fold(it.answers.back()).find("discard") != std::string::npos;
        if (discard) {
            git_ok(wt, {"reset", "--hard", base});
            say(p.name + ": the auto work was discarded as you answered; llm/auto starts again from " + base);
        }
        backlog::update(vault, p, it.id, [&](backlog::item & x) { x.done = daily::today() + " applied"; }, &err);
    }
}

// Own files of the harness that must not carry over from one item to the next.
void clear_harness_state(const fs::path & wt) {
    std::error_code ec;
    for (const char * f : {".llm-memory.md", ".llm-pipeline-plan.md", ".llm-contract.json", ".llm-tui-state.json"})
        fs::remove(wt / f, ec);
    fs::remove_all(wt / ".scratch", ec);
}

prepared prepare_worktree(const fs::path & vault, const backlog::project & p) {
    prepared out;
    const fs::path repo = p.g.repo;
    out.base = base_branch(repo);
    if (out.base.empty()) {
        out.error = "the repository has no commit or no default branch";
        return out;
    }
    out.wt = worktree_dir(p.name);
    std::error_code ec;
    auto make = [&]() {
        fs::create_directories(out.wt.parent_path(), ec);
        const std::string ref = std::string("refs/heads/") + BRANCH;
        const bool has_branch = git_ok(repo, {"rev-parse", "--verify", "--quiet", ref});
        int rc = 1;
        const std::string msg = has_branch ? pipeline::git(repo, {"worktree", "add", path_text(out.wt), BRANCH}, &rc)
                                           : pipeline::git(repo, {"worktree", "add", "-B", BRANCH, path_text(out.wt), out.base}, &rc);
        if (rc != 0) out.error = "git worktree add failed: " + tail_text(msg, 3);
        else if (fs::exists(out.wt / ".gitmodules", ec)) git_ok(out.wt, {"submodule", "update", "--init", "--recursive"});
    };
    if (!fs::exists(out.wt, ec)) {
        git_ok(repo, {"worktree", "prune"});  // a folder that was deleted by hand is still registered
        make();
    } else if (git_line(out.wt, {"rev-parse", "--is-inside-work-tree"}) != "true") {
        git_ok(repo, {"worktree", "prune"});
        fs::remove_all(out.wt, ec);
        make();
    }
    if (!out.error.empty()) return out;
    pipeline::exclude_own_files(out.wt);
    git_ok(out.wt, {"reset", "--hard"});
    git_ok(out.wt, {"clean", "-fd"});
    clear_harness_state(out.wt);
    apply_merge_answer(vault, p, out.wt, out.base);

    // The user's new work comes in; a merge needs an identity, also when the repository has none configured.
    std::vector<std::string> merge = {"merge", "--no-edit", out.base};
    if (git_line(out.wt, {"config", "user.email"}).empty())
        merge = {"-c", "user.name=llm auto", "-c", "user.email=llm@localhost", "merge", "--no-edit", out.base};
    int rc = 1;
    const std::string msg = pipeline::git(out.wt, merge, &rc);
    if (rc != 0) {
        const bool conflict = !trim(pipeline::git(out.wt, {"diff", "--name-only", "--diff-filter=U"})).empty();
        git_ok(out.wt, {"merge", "--abort"});
        if (conflict) out.conflict = true;
        else out.error = "git merge failed: " + tail_text(msg, 3);
    }
    return out;
}

// The merge conflict is a question for the user, once.
void park_conflict(const fs::path & vault, const backlog::project & p, const std::string & base) {
    std::string err;
    for (const auto & it : backlog::load(vault, p, &err))
        if (it.source == "supervisor" && it.state == "blocked") return;
    backlog::item it;
    it.title = std::string("Merge ") + base + " into " + BRANCH;
    it.state = "blocked";
    it.source = "supervisor";
    const std::string id = backlog::append(vault, p, it, &err);
    if (id.empty()) return;
    backlog::update(vault, p, id, [&](backlog::item & x) {
        x.question = "Q-" + id.substr(2) + "-1 The branch " + BRANCH + " conflicts with " + base +
                     ". Discard the unmerged auto work, or will you merge by hand?";
        x.options = {"a) discard the auto work", "b) I merge by hand"};
    }, &err);
}

// ------------------------------------------------------------------ one item

// The handoff note that the last try of an item left (LLM_HANDOFF_FILE of its TUI).
fs::path handoff_file(const backlog::project & p, const std::string & id) {
    return dirs::state() / "auto" / "handoffs" / from_utf8(p.name + "-" + id + ".md");
}

// The "## Facts" and "## Decisions" sections of a handoff note: what stays true after the try's code was rolled back.
std::string learned_part(const std::string & note) {
    std::string out;
    bool keep = false;
    for (const auto & ln : split_lines(note)) {
        if (ln.rfind("## ", 0) == 0) keep = ln == "## Facts" || ln == "## Decisions";
        if (keep) out += ln + "\n";
    }
    return trim(out);
}

// The card of a task pack that an item made by `llm auto split` stands for; empty for any other item.
std::string card_of(const backlog::item & it) {
    if (it.why.rfind("card ", 0) != 0) return "";
    const size_t of = it.why.find(" of ");
    if (of == std::string::npos) return "";
    const int n = std::atoi(it.why.c_str() + 5);
    const fs::path pack = from_utf8(it.why.substr(of + 4));
    for (const auto & c : pipeline::split_cards(read_file(pack)))
        if (c.number == n) return pipeline::card_task(pack, c);
    return "";
}

struct proposal {
    std::string title, why, check, source;
    std::vector<std::string> lines;
    bool force_proposed = false;  // a model-made check or no check at all: the user looks first
};

int add_items(const options & opt, const backlog::project & p, const std::vector<proposal> & list, int max_items);

// "TASK: <title> | check: <command>" lines of a worker's report: work that it found outside its item.
struct found_task {
    std::string title, check;
};
std::vector<found_task> found_tasks(const std::string & report) {
    std::vector<found_task> out;
    for (const auto & ln : split_lines(report)) {
        const std::string l = trim(ln);
        if (l.rfind("TASK:", 0) != 0 || out.size() >= WORKER_TASKS_MAX) continue;
        found_task f;
        f.title = trim(l.substr(5));
        if (const size_t at = f.title.find("| check:"); at != std::string::npos) {
            f.check = trim(f.title.substr(at + 8));
            f.title = trim(f.title.substr(0, at));
            if (f.check.find('`') != std::string::npos) f.check.clear();
        }
        if (!f.title.empty()) out.push_back(f);
    }
    return out;
}

std::string task_text(const fs::path & vault, const backlog::project & p, const backlog::item & it) {
    std::string t = "You work alone. No person will read your messages before the work is checked. Do 1 backlog item.\n\n"
                    "Item " + it.id + ": " + backlog::item_text(it) + "\n";
    if (const std::string card = card_of(it); !card.empty()) t += "\n" + card + "\n";
    if (const std::string learned = learned_part(read_file(handoff_file(p, it.id))); !learned.empty())
        t += "\nAn earlier try of this item was rolled back. What it learned:\n" + learned + "\n";
    if (!it.answers.empty()) {
        t += "\nAnswers of the user:\n";
        for (const auto & a : it.answers) t += "- " + a + "\n";
    }
    t += "\nThe harness will run this command at the repository root when you finish. The item is done only when the command "
         "exits with code 0:\n" + it.check + "\n\n"
         "Rules:\n"
         "- Change only what the item needs. Do not change the check command's meaning (do not delete or weaken a test to make it pass).\n"
         "- Do not run git commit, git push or a command that changes git history. The harness commits your work.\n"
         "- Run the check command yourself before you stop.\n"
         "- If you cannot go on without a decision of the user, stop and end your last message with 1 line that starts with "
         "\"QUESTION: \". Add \"OPTIONS: a) ... | b) ...\" on the next line when a choice helps.\n"
         "- Work that you find outside this item and that must be done: add at most 3 lines \"TASK: <title> | check: "
         "<command>\" to your last message. They become backlog items.\n";
    std::string goals = cut(p.g.body, GOALS_TEXT_MAX);
    if (!trim(goals).empty()) t += "\nGoals of the project:\n" + goals + "\n";
    std::error_code ec;
    const fs::path lessons = vault / from_utf8(p.folder) / from_utf8(p.name + " lessons.md");
    if (fs::is_regular_file(lessons, ec)) {
        std::string rules;
        size_t n = 0;
        for (const auto & ln : split_lines(read_file(lessons)))
            if (ln.rfind("- ", 0) == 0 && n++ < 15) rules += ln + "\n";
        if (!rules.empty()) t += "\nLessons from earlier work on this project:\n" + rules;
    }
    return t;
}

std::vector<daily::run_record> records_of(const std::string & run_id) {
    std::vector<daily::run_record> out;
    const auto all = daily::runs_shared();
    for (const std::string & date : {date_minus(daily::today(), 1), daily::today()})
        for (const auto & r : *all)
            if (r.run == run_id && r.source == "auto" && r.time.compare(0, date.size(), date) == 0) out.push_back(r);
    return out;
}

void set_env(const char * name, const std::string & value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

struct result {
    std::string outcome;  // accepted, check_failed, rejected, question, timeout, crashed, stopped
    int turns = 0;
    long long seconds = 0;
    std::string head_before, head_after, report, check_tail, verify, run_id;
};

// Back to the state before the item. The failed work stays reachable as refs/llm/failed/<run>.
void roll_back(const fs::path & wt, const std::string & head_before, const std::string & run_id, const std::string & id,
               bool keep) {
    if (keep) {
        if (!pipeline::tree_clean(wt)) pipeline::checkpoint(wt, "failed " + id, true);
        git_ok(wt, {"update-ref", "refs/llm/failed/" + run_id, "HEAD"});
    }
    if (!head_before.empty()) git_ok(wt, {"reset", "--hard", head_before});
    git_ok(wt, {"clean", "-fd"});
}

result run_item(const options & opt, control & ctl, const backlog::project & p, const backlog::item & it,
                const prepared & prep) {
    result res;
    const fs::path & wt = prep.wt;
    const std::string date = daily::today();
    res.run_id = now_text("%Y%m%d-%H%M%S") + "-" + it.id;
    res.head_before = pipeline::head(wt);
    std::string err;
    backlog::update(opt.vault, p, it.id, [](backlog::item & x) { x.state = "running"; }, &err);

    const fs::path logdir = dirs::state() / "auto" / "logs" / from_utf8(date);
    std::error_code ec;
    fs::create_directories(logdir, ec);
    const fs::path task_file = logdir / from_utf8(res.run_id + ".task.md");
    write_atomic(task_file, task_text(opt.vault, p, it));

    std::vector<std::string> argv = {path_text(opt.self), "tui", path_text(wt), "--task-file", path_text(task_file),
                                     "--task-title", cut(it.id + " " + it.title, 100), "--effort", "auto", "--vault",
                                     path_text(opt.vault)};
    if (!opt.script_model.empty()) argv.insert(argv.end(), {"--script-model", opt.script_model});
    set_env("LLM_RUN_ID", res.run_id);
    set_env("LLM_RUN_ITEM", it.id);
    fs::create_directories(handoff_file(p, it.id).parent_path(), ec);
    set_env("LLM_HANDOFF_FILE", path_text(handoff_file(p, it.id)));
    set_env("LLM_PRIORITY", "background");
    set_env("NO_COLOR", "1");
    {
        std::lock_guard<std::mutex> lk(ctl.mu);
        ctl.project = p.name;
        ctl.item = it.id;
        ctl.title = it.title;
        ctl.started = now_s();
    }
    ctl.child_stop = ctl.stop_now.load() || ctl.interrupted.load();  // a stop that came first stays
    say(p.name + " " + it.id + ": " + it.title);
    std::ofstream log(logdir / from_utf8(res.run_id + ".log"), std::ios::binary | std::ios::app);
    const double t0 = now_s();
    const proc::result child = proc::run(argv, wt, opt.item_timeout_s * 1000, &ctl.child_stop, 64 * 1024, nullptr,
                                         [&](const char * d, size_t n) { log.write(d, std::streamsize(n)); log.flush(); }, true);
    res.seconds = static_cast<long long>(now_s() - t0);
    {
        std::lock_guard<std::mutex> lk(ctl.mu);
        ctl.project.clear();
        ctl.item.clear();
        ctl.title.clear();
    }

    const auto recs = records_of(res.run_id);
    for (const auto & r : recs) res.turns += r.turns;
    const daily::run_record * last = recs.empty() ? nullptr : &recs.back();
    if (last) {
        res.report = last->report;
        res.verify = last->verify;
    }
    std::string question;
    std::vector<std::string> choices;

    if (child.stopped) res.outcome = "stopped";
    else if (child.timed_out) res.outcome = "timeout";
    else if (child.exit_code != 0 || !last) res.outcome = "crashed";
    else if (parse_question(last->report, &question, &choices)) res.outcome = "question";
    else if (last->outcome != "finished" || last->verify == "fail") res.outcome = "rejected";
    else {
        const check::command_result c = check::run_command(wt, it.check, pipeline::CRITERION_TIMEOUT_S, &ctl.child_stop, 40);
        res.check_tail = c.tail;
        if (c.stopped) res.outcome = "stopped";
        else if (c.exit_code != 0 || c.timed_out) res.outcome = "check_failed";
        else {
            if (!pipeline::tree_clean(wt)) pipeline::checkpoint(wt, it.id + " " + it.title, true);
            bool docs_only = true;
            if (it.source == "ladder/docs")
                for (const auto & f : split_lines(pipeline::git(wt, {"diff", "--name-only", res.head_before, "HEAD"}))) {
                    const std::string name = trim(f);
                    const bool md = name.size() > 3 && name.compare(name.size() - 3, 3, ".md") == 0;
                    if (!name.empty() && !md && name.rfind("docs/", 0) != 0) docs_only = false;
                }
            if (!docs_only) {
                res.outcome = "rejected";
                res.check_tail = "a documentation item changed a file that is not documentation";
            } else if (pipeline::head(wt) == res.head_before) {
                res.outcome = "rejected";
                question = "The check passes without any change. Is the item done already, or is the check too weak?";
                choices = {"a) it is done", "b) I will change the check"};
                res.check_tail = "the check passed and nothing changed";
            } else {
                res.outcome = "accepted";
            }
        }
    }
    res.head_after = pipeline::head(wt);

    const std::string id = it.id;
    std::vector<proposal> found;
    for (const auto & f : found_tasks(res.report)) {
        proposal pr;
        pr.title = f.title;
        pr.check = f.check;
        pr.source = "worker";
        pr.why = "the worker found it during " + id;
        found.push_back(pr);
    }
    if (!found.empty()) add_items(opt, p, found, int(WORKER_TASKS_MAX));
    if (res.outcome == "accepted") {
        fs::remove(handoff_file(p, id), ec);
        const std::string hash = res.head_after.substr(0, 10);
        backlog::update(opt.vault, p, id, [&](backlog::item & x) {
            x.state = "done";
            x.done = date + " commit " + hash;
            x.question.clear();
            x.options.clear();
        }, &err);
    } else if (res.outcome == "stopped") {
        roll_back(wt, res.head_before, res.run_id, id, false);
        backlog::update(opt.vault, p, id, [](backlog::item & x) { x.state = "ready"; }, &err);
    } else if (!question.empty()) {
        roll_back(wt, res.head_before, res.run_id, id, true);
        backlog::update(opt.vault, p, id, [&](backlog::item & x) {
            x.state = "blocked";
            x.question = "Q-" + id.substr(2) + "-" + std::to_string(x.answers.size() + 1) + " " + question;
            x.options = choices;
        }, &err);
    } else {
        roll_back(wt, res.head_before, res.run_id, id, true);
        std::string why = last_line(res.check_tail.empty() ? res.report : res.check_tail);
        backlog::update(opt.vault, p, id, [&](backlog::item & x) {
            ++x.tries;
            if (x.tries < MAX_TRIES) {
                x.state = "ready";
            } else {
                x.state = "blocked";
                x.question = "Q-" + id.substr(2) + "-" + std::to_string(x.answers.size() + 1) +
                             " The item failed 3 times. The last output is: `" + cut(why, 200) +
                             "`. Change the item, or drop it?";
                x.options = {"a) I will change the item", "b) drop the item"};
            }
        }, &err);
    }
    return res;
}

// ------------------------------------------------------------------ the loop

struct candidate {
    backlog::project project;
    backlog::item item;
};

std::vector<backlog::project> eligible_projects(const options & opt, const std::set<std::string> & parked,
                                                const std::vector<daily::run_record> & runs) {
    std::string warnings;
    const auto projs = backlog::projects(opt.vault, &warnings);
    std::map<std::string, std::string> last_time;
    std::map<std::string, int> turns;
    for (const auto & r : runs) {
        if (r.source == "supervisor") continue;
        if (r.time > last_time[r.project]) last_time[r.project] = r.time;
        if (r.source == "auto") turns[r.project] += r.turns;
    }
    std::vector<backlog::project> list;
    for (const auto & p : projs) {
        if (!p.g.on || parked.count(p.name)) continue;
        if (!pipeline::is_git(p.g.repo) || base_branch(p.g.repo).empty()) continue;  // the daily note warns
        if (!opt.project.empty() && llm::vault::fold(p.name) != llm::vault::fold(opt.project)) continue;
        if (turns[p.name] >= p.g.daily_turns) continue;
        list.push_back(p);
    }
    std::stable_sort(list.begin(), list.end(), [&](const backlog::project & a, const backlog::project & b) {
        if (a.g.priority != b.g.priority) return a.g.priority < b.g.priority;
        return last_time[a.name] < last_time[b.name];
    });
    return list;
}

// The size and the write time of a file; zeros when it is not there.
std::pair<std::uintmax_t, long long> file_stamp(const fs::path & p) {
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(p, ec);
    if (ec) return {0, 0};
    const auto t = fs::last_write_time(p, ec);
    return {size, ec ? 0 : static_cast<long long>(t.time_since_epoch().count())};
}

// What pick reads and the idle-work ladder reads again in the same pass: today's records, the eligible projects, and the
// backlogs that pick loaded (by project name, with the file's stamp from before the load; a load that failed is not kept).
struct pass_data {
    std::vector<daily::run_record> runs;
    std::vector<backlog::project> projects;
    struct loaded {
        std::vector<backlog::item> items;
        std::pair<std::uintmax_t, long long> stamp;
    };
    std::map<std::string, loaded> backlogs;
};

// The items of a backlog: the copy that pick loaded when the file did not change since, else a new load.
std::vector<backlog::item> pass_items(const options & opt, const pass_data & d, const backlog::project & p) {
    const auto at = d.backlogs.find(p.name);
    if (at != d.backlogs.end() && at->second.stamp == file_stamp(backlog::backlog_path(opt.vault, p))) return at->second.items;
    std::string err;
    return backlog::load(opt.vault, p, &err);
}

pass_data start_pass(const options & opt, const std::set<std::string> & parked) {
    pass_data d;
    d.runs = daily::runs_on(daily::today());
    d.projects = eligible_projects(opt, parked, d.runs);
    return d;
}

std::optional<candidate> pick(const options & opt, pass_data & d) {
    for (const auto & p : d.projects) {
        std::string err;
        const auto stamp = file_stamp(backlog::backlog_path(opt.vault, p));  // before the load: a later edit makes a mismatch
        auto items = backlog::load(opt.vault, p, &err);
        for (const auto & it : items) {
            if (it.state != "ready" || it.check.empty()) continue;
            int n = 0;
            if (fails_today(d.runs, p.name, it.id, &n)) continue;
            return candidate{p, it};
        }
        if (err.empty()) d.backlogs[p.name] = {std::move(items), stamp};
    }
    return std::nullopt;
}

void log_recent(control & ctl, const std::string & line) {
    std::lock_guard<std::mutex> lk(ctl.mu);
    ctl.recent.insert(ctl.recent.begin(), line);
    if (ctl.recent.size() > RECENT_MAX) ctl.recent.resize(RECENT_MAX);
}

// Waits up to `seconds`; returns early when asked to stop, or when `watch` is set and a note changed.
void nap(control & ctl, int seconds, const options & opt, bool watch) {
    std::string w;
    const long long stamp = watch ? notes_stamp(opt.vault, backlog::projects(opt.vault, &w)) : 0;
    // The nap also ends at --until and at --report-at.
    long long wake = now_epoch() + seconds;
    if (!opt.until.empty()) wake = std::min(wake, next_clock(opt.until));
    if (!opt.report_at.empty()) wake = std::min(wake, next_clock(opt.report_at));
    for (int waited = 0; now_epoch() < wake; waited += NAP_SLICE_MS) {
        if (ctl.stop_after || ctl.interrupted) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(NAP_SLICE_MS));
        if (watch && waited % 10000 == 0 && notes_stamp(opt.vault, backlog::projects(opt.vault, &w)) != stamp) return;
    }
}

std::string status_line(control & ctl, bool running) {
    json j = json::object();
    j["running"] = running;
    j["paused"] = bool(ctl.paused);
    j["stopping"] = bool(ctl.stop_after);
    std::lock_guard<std::mutex> lk(ctl.mu);
    j["project"] = ctl.project;
    j["item"] = ctl.item;
    j["title"] = ctl.title;
    j["seconds"] = ctl.item.empty() ? 0 : static_cast<long long>(now_s() - ctl.started);
    json recent = json::array();
    for (const auto & r : ctl.recent) recent.push_back(r);
    j["recent"] = recent;
    return j.dump_safe();
}

void remove_old_logs() {
    std::error_code ec;
    const fs::path root = dirs::state() / "auto" / "logs";
    const std::string oldest = date_minus(daily::today(), KEEP_LOG_DAYS);
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
        if (it->is_directory(ec) && to_utf8(it->path().filename()) < oldest) fs::remove_all(it->path(), ec);
}

void remove_old_failed_refs(const backlog::project & p) {
    const fs::path repo = p.g.repo;
    const std::string oldest = date_minus(daily::today(), KEEP_LOG_DAYS);
    for (const auto & ln : split_lines(pipeline::git(repo, {"for-each-ref", "--format=%(refname)", "refs/llm/failed/"}))) {
        const std::string name = ln.substr(ln.rfind('/') + 1);  // 20261121-140012-B-0007
        if (name.size() < 8) continue;
        const std::string d = name.substr(0, 4) + "-" + name.substr(4, 2) + "-" + name.substr(6, 2);
        if (d < oldest) git_ok(repo, {"update-ref", "-d", ln});
    }
}


// ------------------------------------------------------------------ work when the backlog is empty

constexpr int REVIEW_PER_DAY = 10;
constexpr int PROPOSED_MAX = 10;
constexpr int NEW_ITEMS_MAX = 3;
constexpr size_t REVIEW_DIFF_MAX = 40000;
constexpr int LADDER_NAP_S = 1800;
const char * const STEP_NAMES[] = {"repair", "review", "docs", "tests", "propose"};

bool step_enabled(const options & opt, const std::string & step) {
    if (opt.steps.empty()) return true;
    for (const auto & s : split(opt.steps, ','))
        if (trim(s) == step) return true;
    return false;
}

int steps_today(const std::vector<daily::run_record> & runs, const std::string & project, const std::string & step) {
    int n = 0;
    for (const auto & r : runs)
        if (r.source == "supervisor" && r.project == project && r.step == step) ++n;
    return n;
}

void record_step(const backlog::project & p, const std::string & step, const std::string & outcome, const std::string & note) {
    daily::run_record r;
    r.source = "supervisor";
    r.project = p.name;
    r.repo = path_text(p.g.repo);
    r.step = step;
    r.outcome = outcome;
    r.report = note;
    daily::append_run(r);
}

// The JSON object in a model's reply: the text of the first choice, from the first "{" to the last "}".
json reply_object(const std::string & response) {
    const json j = json::parse_no_throw(response);
    std::string text;
    if (j.is_object() && j.contains("choices") && j.at("choices").is_array() && j.at("choices").size() > 0) {
        const json & c = j.at("choices").at(size_t(0));
        if (c.is_object() && c.contains("message") && c.at("message").is_object() && c.at("message").contains("content") &&
            c.at("message").at("content").is_string())
            text = c.at("message").at("content").get<std::string>();
    }
    const size_t a = text.find('{'), b = text.rfind('}');
    if (a == std::string::npos || b == std::string::npos || b < a) return json::parse_no_throw("x");
    return json::parse_no_throw(text.substr(a, b - a + 1));
}

// One request to a model; the answer must be a JSON object. False (and the reason in the log) when it is not.
bool ask_json(const options & opt, bool light, const std::string & system, const std::string & user, json * out) {
    if (!opt.model) return false;
    const std::string body = "{\"messages\":[{\"role\":\"system\",\"content\":" + json_str(system) + "},{\"role\":\"user\",\"content\":" +
                             json_str(user) + "}],\"max_tokens\":1500,\"temperature\":0,\"stream\":false,"
                             "\"chat_template_kwargs\":{\"enable_thinking\":false}}";
    std::string response;
    if (!opt.model(light, body, response)) {
        say("model request failed: " + cut(response, 200));
        return false;
    }
    *out = reply_object(response);
    if (out->is_discarded() || !out->is_object()) {
        say("the model's answer is not a JSON object; dropped");
        return false;
    }
    return true;
}

// Text from a model goes into a note, a title and a check: one line, no backticks, no markup of its own.
std::string one_line_text(std::string s) {
    for (char & c : s)
        if (c == '\n' || c == '\r' || c == '`' || c == '|' || c == '#') c = ' ';
    return trim(s);
}

std::string str_field(const json & j, const char * key) {
    return j.is_object() && j.contains(key) && j.at(key).is_string() ? trim(j.at(key).get<std::string>()) : std::string();
}

// A check command of a model keeps its backticks out: the backlog writes it between two of them.
std::string check_field(const json & j) {
    std::string c = str_field(j, "check");
    for (char & x : c)
        if (x == '\n' || x == '\r' || x == '`') x = ' ';
    return trim(c);
}

int count_state(const std::vector<backlog::item> & items, const std::string & state) {
    int n = 0;
    for (const auto & it : items) n += it.state == state;
    return n;
}

// Adds the items that no item of any state has by title already. Returns how many were added.
int add_items(const options & opt, const backlog::project & p, const std::vector<proposal> & list, int max_items) {
    std::string err;
    auto items = backlog::load(opt.vault, p, &err);
    std::set<std::string> have;
    for (const auto & it : items) have.insert(llm::vault::fold(it.title));
    int added = 0;
    for (const auto & pr : list) {
        const std::string title = cut(one_line_text(pr.title), 200);  // the stored title is what the next pass compares
        if (added >= max_items || title.empty() || !have.insert(llm::vault::fold(title)).second) continue;
        backlog::item it;
        it.title = title;
        it.why = pr.why;
        it.check = pr.check;
        it.source = pr.source;
        it.user_lines = pr.lines;
        const bool ready = (p.g.approve_all && !pr.force_proposed) || pr.source == "ladder/repair" || pr.source == "ladder/docs";
        it.state = ready && !pr.check.empty() ? "ready" : "proposed";
        if (!backlog::append(opt.vault, p, it, &err).empty()) ++added;
    }
    return added;
}

bool step_repair(const options & opt, control & ctl, const backlog::project & p, prepared & prep) {
    prep = prepare_worktree(opt.vault, p);
    if (prep.conflict || !prep.error.empty()) return false;
    const auto v = pipeline::verify_gate(opt.self, prep.wt, ctl.child_stop);
    if (v.stopped || v.ok) {
        record_step(p, "repair", v.ok ? "step_none" : "stopped", "");
        return false;
    }
    proposal pr;
    pr.title = "Fix the failing build or tests (" + daily::today() + ")";
    pr.check = "llm verify .";
    pr.why = cut(last_line(v.tail), 200);
    pr.source = "ladder/repair";
    const int n = add_items(opt, p, {pr}, NEW_ITEMS_MAX);
    record_step(p, "repair", n ? "step_items" : "step_none", pr.why);
    if (n) say(p.name + ": verify fails on " + BRANCH + "; a repair item is ready");
    return n > 0;
}

std::set<std::string> read_lines_set(const fs::path & f) {
    std::set<std::string> out;
    for (const auto & ln : split_lines(read_file(f)))
        if (!trim(ln).empty()) out.insert(trim(ln));
    return out;
}

bool step_review(const options & opt, control & ctl, const backlog::project & p, const std::vector<daily::run_record> & runs,
                 bool may_propose) {
    if (!opt.have_light) return false;
    int done = steps_today(runs, p.name, "review");
    if (done >= REVIEW_PER_DAY) return false;
    const fs::path repo = p.g.repo;
    if (!git_ok(repo, {"rev-parse", "--verify", "--quiet", std::string("refs/heads/") + BRANCH})) return false;
    const std::string base = base_branch(repo);
    if (base.empty() || base == BRANCH) return false;
    const fs::path listfile = dirs::state() / "auto" / "reviewed" / from_utf8(p.name + ".txt");
    std::set<std::string> reviewed = read_lines_set(listfile);
    std::vector<std::string> todo;
    for (const auto & ln : split_lines(pipeline::git(repo, {"log", "--no-merges", "--format=%H", base + ".." + BRANCH})))
        if (ln.size() == 40 && ln.find_first_not_of("0123456789abcdef") == std::string::npos && !reviewed.count(ln)) todo.push_back(ln);
    if (todo.empty()) return false;
    std::string e;
    vault::sync(opt.vault, repo, 40, &e);  // the commit notes exist before the review is written into them
    int processed = 0;
    for (const auto & hash : todo) {
        if (done >= REVIEW_PER_DAY || ctl.stop_after || ctl.interrupted) break;
        const std::string subject = trim(pipeline::git(repo, {"show", "-s", "--format=%s", hash}));
        const std::string date = trim(pipeline::git(repo, {"show", "-s", "--date=format:%Y-%m-%d %H:%M", "--format=%ad", hash}));
        const std::string message = trim(pipeline::git(repo, {"show", "-s", "--format=%B", hash}));
        const std::string diff = cut(pipeline::git(repo, {"show", "--format=", "--patch", "--no-color", "-M", hash}), REVIEW_DIFF_MAX);
        json answer;
        const bool ok = ask_json(opt, true,
                                 "You review 1 commit. Report only defects that you can point to in the diff: a wrong result, a "
                                 "crash, a lost error, a test that cannot fail. Do not report style. Reply with JSON only: "
                                 "{\"findings\":[{\"file\":\"...\",\"line\":N,\"severity\":\"high|low\",\"defect\":\"...\","
                                 "\"failing_input\":\"...\"}]}. Reply {\"findings\":[]} when there is no defect.",
                                 "Commit message:\n" + message + "\n\nDiff:\n" + diff, &answer);
        ++done;
        if (!ok || !answer.contains("findings") || !answer.at("findings").is_array()) {
            record_step(p, "review", "dropped", hash.substr(0, 10));
            continue;
        }
        std::string section = "\n## Review by the helper model\n\n";
        std::vector<proposal> found;
        const json & fs_ = answer.at("findings");
        for (size_t i = 0; i < fs_.size(); ++i) {
            const json & f = fs_.at(i);
            const std::string sev = one_line_text(str_field(f, "severity")), defect = one_line_text(str_field(f, "defect")),
                              file = one_line_text(str_field(f, "file"));
            if (defect.empty()) continue;
            const long long line = f.is_object() && f.contains("line") && f.at("line").is_number() ? f.at("line").get<long long>() : 0;
            section += "- [" + (sev.empty() ? std::string("low") : sev) + "] `" + file + ":" + std::to_string(line) + "` " + defect;
            const std::string input = one_line_text(str_field(f, "failing_input"));
            if (!input.empty()) section += " (failing input: " + input + ")";
            section += "\n";
            if (sev == "high") {
                proposal pr;
                pr.title = "Fix: " + cut(defect, 80);
                pr.why = file + ":" + std::to_string(line) + ", found in the review of " + hash.substr(0, 10);
                pr.source = "ladder/review";
                pr.force_proposed = true;
                found.push_back(pr);
            }
        }
        if (fs_.size() == 0 || section.find("- [") == std::string::npos) section += "No defect found.\n";
        if (may_propose) add_items(opt, p, found, REVIEW_PER_DAY);
        std::string err;
        vault::write_note(opt.vault, p.folder + "/commits/" + vault::commit_note_stem(date, hash, subject), section, true, &err);
        {
            std::error_code ec;
            fs::create_directories(listfile.parent_path(), ec);
            std::ofstream f(listfile, std::ios::app | std::ios::binary);
            f << hash << "\n";
        }
        record_step(p, "review", "step_items", hash.substr(0, 10) + ": " + std::to_string(found.size()) + " high");
        ++processed;
    }
    if (processed) say(p.name + ": reviewed " + std::to_string(processed) + " commits");
    return processed > 0;
}

bool step_docs(const options & opt, const backlog::project & p) {
    std::string last_docs;
    bool accepted = false;
    {
        const auto all = daily::runs_shared();
        for (const auto & r : *all)
            if (r.source == "supervisor" && r.project == p.name && r.step == "docs" && r.time > last_docs) last_docs = r.time;
        for (const auto & r : *all)
            if (r.source == "supervisor" && r.project == p.name && r.outcome == "accepted" && r.time > last_docs &&
                r.title.rfind("Bring the documentation in line", 0) != 0) {
                accepted = true;
                break;
            }
    }
    if (!accepted) return false;
    const fs::path repo = p.g.repo;
    const std::string base = base_branch(repo);
    std::string subjects;
    if (!base.empty() && base != BRANCH)
        for (const auto & ln : split_lines(pipeline::git(repo, {"log", "-n", "20", "--format=%s", base + ".." + BRANCH})))
            if (!trim(ln).empty()) subjects += "  - " + trim(ln) + "\n";
    proposal pr;
    pr.title = "Bring the documentation in line with the code changes since " + (last_docs.empty() ? std::string("the start") : last_docs.substr(0, 10));
    pr.check = "llm verify .";
    pr.source = "ladder/docs";
    pr.lines = {"  Change only documentation files (`*.md`, `docs/`). Correct statements that the listed commits made wrong. Do not add new sections."};
    for (const auto & ln : split_lines(subjects)) pr.lines.push_back(ln);
    const int n = add_items(opt, p, {pr}, NEW_ITEMS_MAX);
    record_step(p, "docs", n ? "step_items" : "step_none", "");
    return n > 0;
}

std::vector<proposal> items_from(const json & answer, const char * source, bool force_proposed, const char * why_suffix) {
    std::vector<proposal> out;
    if (!answer.contains("items") || !answer.at("items").is_array()) return out;
    const json & arr = answer.at("items");
    for (size_t i = 0; i < arr.size() && int(i) < NEW_ITEMS_MAX; ++i) {
        const json & x = arr.at(i);
        proposal pr;
        pr.title = str_field(x, "title");
        pr.check = check_field(x);
        pr.source = source;
        pr.force_proposed = force_proposed;
        const std::string file = str_field(x, "file");
        pr.why = one_line_text(file.empty() ? str_field(x, "why") : file + why_suffix);
        if (!pr.title.empty()) out.push_back(pr);
    }
    return out;
}

bool step_tests(const options & opt, control & ctl, const backlog::project & p, prepared & prep) {
    prep = prepare_worktree(opt.vault, p);
    if (prep.conflict || !prep.error.empty()) return false;
    const auto m = proc::run({path_text(opt.self), "map", path_text(prep.wt), "--max-chars", "12000"}, prep.wt, 120000, &ctl.child_stop);
    std::string files;
    int n = 0;
    for (const auto & f : split_lines(pipeline::git(prep.wt, {"ls-files"})))
        if (llm::vault::fold(f).find("test") != std::string::npos && n++ < 200) files += f + "\n";
    json answer;
    const bool ok = ask_json(opt, false,
                             "You find code that has no test. Propose at most 3 small tasks that each write tests for 1 file. Each task "
                             "names the file under test and a command that fails now (no test exists) and passes when the tests are "
                             "written. Reply with JSON only: {\"items\":[{\"title\":\"...\",\"file\":\"...\",\"check\":\"...\"}]}",
                             "Repository map:\n" + m.output + "\n\nTest files:\n" + (files.empty() ? std::string("(none)\n") : files), &answer);
    if (!ok) {
        record_step(p, "tests", "dropped", "");
        return false;
    }
    const int added = add_items(opt, p, items_from(answer, "ladder/tests", true, " has no test"), NEW_ITEMS_MAX);
    record_step(p, "tests", added ? "step_items" : "step_none", "");
    return added > 0;
}

bool step_propose(const options & opt, const pass_data & d, const backlog::project & p) {
    const auto items = pass_items(opt, d, p);
    std::string list;
    for (const auto & it : items) list += "- " + it.title + " (" + it.state + ")\n";
    std::string commits;
    for (const auto & ln : split_lines(pipeline::git(p.g.repo, {"log", "-n", "20", "--format=%s", "HEAD"})))
        if (!trim(ln).empty()) commits += "- " + trim(ln) + "\n";
    std::string lessons;
    std::error_code ec;
    const fs::path lf = opt.vault / from_utf8(p.folder) / from_utf8(p.name + " lessons.md");
    if (fs::is_regular_file(lf, ec)) lessons = read_file(lf);
    json answer;
    const bool ok = ask_json(opt, false,
                             "Propose the next small steps toward the goals under 'Now'. Each step must be doable in 1 session of about 25 "
                             "model turns and must have a command that fails now and passes when the step is done. Propose nothing that "
                             "'Never' forbids. Propose nothing when the goals are met. Reply with JSON only: "
                             "{\"items\":[{\"title\":\"...\",\"why\":\"...\",\"check\":\"...\"}]}",
                             "Goals:\n" + cut(p.g.body, GOALS_TEXT_MAX) + "\n\nBacklog items:\n" + (list.empty() ? "(none)\n" : list) +
                             "\nRecent commits:\n" + commits + (lessons.empty() ? "" : "\nLessons:\n" + lessons), &answer);
    if (!ok) {
        record_step(p, "propose", "dropped", "");
        return false;
    }
    const int added = add_items(opt, p, items_from(answer, "ladder/propose", false, ""), NEW_ITEMS_MAX);
    record_step(p, "propose", added ? "step_items" : "step_none", "");
    return added > 0;
}

std::vector<backlog::project> eligible_projects(const options & opt, const std::set<std::string> & parked,
                                                const std::vector<daily::run_record> & runs);

bool failure_outcome_name(const std::string & o) { return o == "check_failed" || o == "rejected" || o == "timeout" || o == "crashed"; }

// ------------------------------------------------------------------ lessons

constexpr size_t LESSON_MAX = 200;
constexpr int LESSON_LINES_MAX = 30;

// What a lesson line says: the text after "- <date> (<item>) ".
std::string lesson_text(const std::string & line) {
    const size_t at = line.find(") ");
    return at == std::string::npos ? trim(line.substr(std::min<size_t>(2, line.size()))) : trim(line.substr(at + 2));
}

// Adds a lesson at the top of the project's lessons note. Empty, long and repeated lessons are not added.
bool add_lesson(const options & opt, const backlog::project & p, const std::string & item_id, const std::string & lesson_in) {
    const std::string lesson = trim(lesson_in);
    if (lesson.empty() || lesson.size() > LESSON_MAX || lesson.find('\n') != std::string::npos) return false;
    const fs::path path = opt.vault / from_utf8(p.folder) / from_utf8(p.name + " lessons.md");
    std::error_code ec;
    std::vector<std::string> lines;
    if (fs::is_regular_file(path, ec)) lines = split_lines(read_file(path));
    else lines = {"---", "tags: [llm/lessons]", "---", "# " + p.name + " lessons", ""};
    const std::string key = llm::vault::fold(cut(lesson, 60));
    for (const auto & l : lines)
        if (l.rfind("- ", 0) == 0 && llm::vault::fold(cut(lesson_text(l), 60)) == key) return false;
    size_t first = lines.size();
    for (size_t i = 0; i < lines.size(); ++i)
        if (lines[i].rfind("- ", 0) == 0) {
            first = i;
            break;
        }
    lines.insert(lines.begin() + long(first), "- " + daily::today() + " (" + item_id + ") " + lesson);
    int n = 0;
    for (size_t i = 0; i < lines.size(); ++i)
        if (lines[i].rfind("- ", 0) == 0 && ++n > LESSON_LINES_MAX) {
            lines.erase(lines.begin() + long(i));
            --i;
        }
    std::string text;
    for (const auto & l : lines) text += l + "\n";
    return write_if_changed(path, text);
}

// After an item that took more than one try was accepted, or was parked after its third failure: one request for one
// rule that would have prevented the failure.
void learn(const options & opt, const backlog::project & p, const backlog::item & it, const result & r, const std::string & accepting_head) {
    if (!opt.model) return;
    std::string failed;
    const auto all = daily::runs_shared();
    for (const auto & x : *all)
        if (x.source == "supervisor" && x.project == p.name && x.item == it.id && failure_outcome_name(x.outcome) && !x.check_tail.empty())
            failed += "- " + cut(x.check_tail, 2000) + "\n";
    if (!r.check_tail.empty() && failure_outcome_name(r.outcome) && failed.find(r.check_tail) == std::string::npos)
        failed += "- " + cut(r.check_tail, 2000) + "\n";
    std::string user = "Item " + it.id + ": " + it.title + "\nCheck: " + it.check + "\n\nOutput of the failed runs:\n" +
                       (failed.empty() ? std::string("(none)\n") : failed);
    if (r.outcome == "accepted" && !accepting_head.empty())
        user += "\nThe accepted change:\n" + cut(pipeline::git(p.g.repo, {"show", "--format=", "--patch", "--no-color", accepting_head}), 8000);
    json answer;
    if (!ask_json(opt, true,
                  "Write 1 rule that would have prevented the failure. The rule must be about this project, must name the file, "
                  "command or setting it is about, and must be at most 200 characters. Reply with JSON: {\"lesson\":\"...\"}. "
                  "Reply {\"lesson\":\"\"} when the failure teaches nothing reusable.",
                  user, &answer))
        return;
    if (add_lesson(opt, p, it.id, str_field(answer, "lesson"))) say(p.name + " " + it.id + ": a lesson was added");
}

// One pass of the idle-work ladder over the projects, in the order of pick. A step that makes work ends the pass.
bool ladder_pass(const options & opt, control & ctl, std::set<std::string> & parked, const pass_data & d) {
    const auto & runs = d.runs;
    for (const auto & p : d.projects) {
        const int proposed = count_state(pass_items(opt, d, p), "proposed");
        for (const char * step : STEP_NAMES) {
            if (ctl.stop_after || ctl.interrupted) return false;
            if (!step_enabled(opt, step)) continue;
            const std::string name = step;
            if (name != "review" && steps_today(runs, p.name, name) >= 1) continue;
            if ((name == "tests" || name == "propose") && proposed >= PROPOSED_MAX) continue;
            prepared prep;
            bool did = false;
            if (name == "repair") did = step_repair(opt, ctl, p, prep);
            else if (name == "review") did = step_review(opt, ctl, p, runs, proposed < PROPOSED_MAX);
            else if (name == "docs") did = step_docs(opt, p);
            else if (name == "tests") did = step_tests(opt, ctl, p, prep);
            else did = step_propose(opt, d, p);
            if (prep.conflict) {
                park_conflict(opt.vault, p, prep.base);
                parked.insert(p.name);
                break;
            }
            if (!prep.error.empty()) {
                say(p.name + ": " + prep.error);
                parked.insert(p.name);
                break;
            }
            if (did) return true;
        }
    }
    return false;
}

}  // namespace

fs::path worktree_dir(const std::string & project) { return dirs::state() / "auto" / "worktrees" / from_utf8(project); }

fs::path control_socket() { return dirs::runtime() / "auto.sock"; }

std::string card_why(const fs::path & pack, int number) {
    return "card " + std::to_string(number) + " of " + to_utf8(fs::path(pack.generic_u8string()));
}

std::string request(const std::string & op) {
    ipc::net_init();
    ipc::conn c = ipc::connect(control_socket());
    if (!c.valid() || !c.send_line("{\"op\":" + json_str(op) + "}")) return "";
    std::string line;
    return c.recv_line(line) ? line : "";
}

int run(const options & opt_in, const std::atomic<bool> & interrupted) {
    options opt = opt_in;
    if (opt.vault.empty()) {
        std::fputs("llm auto run: no vault\n", stderr);
        return 2;
    }
    {
        perm::policy policy;
        policy.load();
        for (const auto a : {perm::action::git_push, perm::action::admin, perm::action::delete_tree})
            if (policy.allowed(a)) {
                std::fprintf(stderr,
                             "llm auto run: the permission '%s' is allowed. Unattended work needs git_push, admin and "
                             "delete_tree off: run `llm permissions %s off`.\n",
                             perm::key_of(a), perm::key_of(a));
                return 2;
            }
    }
    const long long until = opt.until.empty() ? 0 : next_clock(opt.until);
    const long long report_at_first = opt.report_at.empty() ? 0 : next_clock(opt.report_at);
    if ((!opt.until.empty() && !until) || (!opt.report_at.empty() && !report_at_first)) {
        std::fputs("llm auto run: --until and --report-at are HH:MM\n", stderr);
        return 2;
    }

    if (opt.dry_run) {
        std::set<std::string> none;
        pass_data d = start_pass(opt, none);
        if (const auto c = pick(opt, d)) {
            say("would run " + c->project.name + " " + c->item.id + ": " + c->item.title);
            say("check: " + c->item.check);
        } else {
            say("nothing to run");
        }
        return 0;
    }

    control ctl;
    ipc::net_init();
    ipc::listener lis;
    if (const std::string e = lis.listen(control_socket()); !e.empty()) {
        if (e == "busy") std::fputs("llm auto run: busy: another supervisor runs (llm auto status)\n", stderr);
        else std::fprintf(stderr, "llm auto run: %s\n", e.c_str());
        return 1;
    }
    std::atomic<bool> done{false};
    std::thread server([&] {
        for (;;) {
            ipc::conn c = lis.accept();
            if (!c.valid()) {
                if (done) break;
                continue;
            }
            std::string line;
            c.set_recv_timeout(5000);  // a client that says nothing must not block the control socket
            if (!c.recv_line(line)) continue;
            const json req = json::parse_no_throw(line);
            const std::string op = req.is_object() && req.contains("op") && req.at("op").is_string() ? req.at("op").get<std::string>() : "";
            if (op == "pause") ctl.paused = true;
            else if (op == "resume") ctl.paused = false;
            else if (op == "stop") ctl.stop_after = true;
            else if (op == "stop_now") ctl.stop_after = true, ctl.stop_now = true, ctl.child_stop = true;
            else if (op != "status") {
                c.send_line("{\"error\":\"unknown op\"}");
                continue;
            }
            c.send_line(status_line(ctl, true));
        }
    });
    std::thread watcher([&] {
        while (!done) {
            if (interrupted) {
                ctl.interrupted = true;
                ctl.child_stop = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(NAP_SLICE_MS));
        }
    });

    say("supervisor started; vault " + path_text(opt.vault));
    daily::run_record start;
    start.source = "supervisor";
    start.outcome = "started";
    daily::append_run(start);
    remove_old_logs();
    agent::remove_old_transcripts(KEEP_LOG_DAYS);
    {
        std::string warnings;
        for (const auto & p : backlog::projects(opt.vault, &warnings)) {
            remove_old_failed_refs(p);
            std::string err;
            // An item that was running when an earlier supervisor died goes back to work.
            for (const auto & it : backlog::load(opt.vault, p, &err))
                if (it.state == "running")
                    backlog::update(opt.vault, p, it.id, [](backlog::item & x) { x.state = "ready"; }, &err);
        }
        for (const auto & w : split_lines(warnings))
            if (!trim(w).empty()) say("warning: " + w);
        for (const auto & c : daily::take_answers(opt.vault)) say("answer: " + c);
    }

    std::set<std::string> parked;
    std::string parked_date = daily::today(), reported_date;
    long long report_at = report_at_first;
    int exit_code = 0;
    long long daily_stamp = 0;
    bool finished_once = false;
    while (!ctl.stop_after && !ctl.interrupted && !finished_once) {
        new_pass();
        if (until && now_epoch() >= until) break;
        if (parked_date != daily::today()) {
            parked.clear();
            parked_date = daily::today();
        }
        if (report_at && now_epoch() >= report_at && reported_date != daily::today()) {
            std::string e;
            daily::take_answers(opt.vault);
            say("daily note: " + (daily::write(opt.vault, daily::today(), &e).empty() ? e : daily::today()));
            reported_date = daily::today();
            report_at = next_clock(opt.report_at);
        }
        {
            std::error_code ec;
            const auto stamp = fs::last_write_time(opt.vault / "llm" / "daily" / from_utf8(daily::today() + ".md"), ec);
            const long long now_stamp = ec ? 0 : static_cast<long long>(stamp.time_since_epoch().count());
            if (now_stamp != daily_stamp) {  // the user answered or ticked something
                daily_stamp = now_stamp;
                for (const auto & c : daily::take_answers(opt.vault)) say("answer: " + c);
            }
        }
        if (ctl.paused) {
            nap(ctl, 1, opt, false);
            continue;
        }
        {
            std::error_code ec;
            const mem::info m = mem::query();
            const uint64_t reserve = uint64_t(llm::engine_settings::default_reserve_gb() * double(mem::GiB)) + 2 * mem::GiB;
            if (m.available < reserve || fs::exists(dirs::state() / "auto" / "hold", ec)) {
                nap(ctl, BUSY_NAP_S, opt, false);
                continue;
            }
        }
        pass_data pass = start_pass(opt, parked);
        const auto c = pick(opt, pass);
        if (!c) {
            if (ladder_pass(opt, ctl, parked, pass)) continue;
            if (opt.once) {
                say("nothing to run");
                break;
            }
            nap(ctl, LADDER_NAP_S, opt, true);
            continue;
        }
        const prepared prep = prepare_worktree(opt.vault, c->project);
        if (prep.conflict) {
            say(c->project.name + ": " + BRANCH + " conflicts with " + prep.base + "; asking you in the daily note");
            park_conflict(opt.vault, c->project, prep.base);
            parked.insert(c->project.name);
            continue;
        }
        if (!prep.error.empty()) {
            say(c->project.name + ": " + prep.error);
            parked.insert(c->project.name);
            exit_code = 1;
            continue;
        }
        if (ctl.stop_after || ctl.interrupted) break;
        const result r = run_item(opt, ctl, c->project, c->item, prep);
        say(c->project.name + " " + c->item.id + ": " + r.outcome + " (" + std::to_string(r.turns) + " turns, " +
            std::to_string(r.seconds) + " s)");
        daily::run_record rec;
        rec.run = r.run_id;
        rec.source = "supervisor";
        rec.project = c->project.name;
        rec.repo = path_text(c->project.g.repo);
        rec.worktree = path_text(prep.wt);
        rec.branch = BRANCH;
        rec.item = c->item.id;
        rec.title = c->item.title;
        rec.outcome = r.outcome;
        rec.turns = r.turns;
        rec.seconds = r.seconds;
        rec.head_before = r.head_before;
        rec.head_after = r.head_after;
        rec.verify = r.verify;
        rec.report = r.report;
        rec.check_tail = r.check_tail;
        daily::append_run(rec);
        log_recent(ctl, c->project.name + " " + c->item.id + " " + r.outcome);
        if ((r.outcome == "accepted" && c->item.tries > 0) ||
            (failure_outcome_name(r.outcome) && c->item.tries + 1 >= MAX_TRIES))
            learn(opt, c->project, c->item, r, r.outcome == "accepted" ? r.head_after : std::string());
        std::string e;
        const std::string line = vault::sync(opt.vault, prep.wt, 40, &e);
        say("vault: " + (line.empty() ? e : line));
        if (opt.once) finished_once = true;
    }

    say("supervisor stops");
    {
        daily::run_record stop;
        stop.source = "supervisor";
        stop.outcome = "stopped";
        daily::append_run(stop);
    }
    for (const auto & c : daily::take_answers(opt.vault)) say("answer: " + c);
    std::string e;
    const std::string note = daily::write(opt.vault, daily::today(), &e);
    say("daily note: " + (note.empty() ? e : note));
    done = true;
    lis.close();
    server.join();
    watcher.join();
    return exit_code;
}

}  // namespace llm::supervisor
