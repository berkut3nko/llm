#include "tui_status.h"

#include "dirs.h"
#include "lineedit.h"
#include "term.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace llm::tui_status {

namespace {

const char * const MID = " \xC2\xB7 ";  // " · "

bool starts(const std::string & s, const std::string & p) { return s.compare(0, p.size(), p) == 0; }

std::string to_s(const fs::path & p) {
    const std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}

// No control characters: they would end or break an escape sequence.
std::string clean(std::string s) {
    for (auto & c : s)
        if ((unsigned char)c < 0x20 || c == 0x7F) c = ' ';
    return s;
}

std::string clock(double seconds) {
    const int s = int(std::max(0.0, seconds));
    char buf[24];
    if (s >= 3600) std::snprintf(buf, sizeof buf, "%d:%02d:%02d", s / 3600, s / 60 % 60, s % 60);
    else std::snprintf(buf, sizeof buf, "%02d:%02d", s / 60, s % 60);
    return buf;
}

long whole_minutes(double m) { return std::max(1L, std::lround(m)); }

std::string range(double lo, double hi) {
    const long a = whole_minutes(lo), b = whole_minutes(hi);
    return a >= b ? std::to_string(a) : std::to_string(a) + "-" + std::to_string(b);
}

std::string cut(const std::string & s, size_t max_chars) {
    const std::u32string u = lineedit::to_u32(s);
    if (u.size() <= max_chars) return s;
    return lineedit::to_utf8(u.substr(0, max_chars - 1)) + "\xE2\x80\xA6";
}

int width(const std::string & s) { return term::width(lineedit::to_u32(s)); }

const char * glyph(mark m) {
    switch (m) {
        case mark::running: return "\xE2\x97\x8F";  // ●
        case mark::done: return "\xE2\x9C\x93";     // ✓
        case mark::failed: return "\xE2\x9C\x97";   // ✗
        default: return "\xE2\x97\x8C";             // ◌
    }
}

// FNV-1a: a stable short name for a repository path.
std::string path_hash(const fs::path & repo) {
    std::string s = to_s(repo.lexically_normal().generic_u8string());
    while (s.size() > 1 && s.back() == '/') s.pop_back();
#if defined(_WIN32)
    for (auto & c : s) c = char(std::tolower((unsigned char)c));
#endif
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    char buf[20];
    std::snprintf(buf, sizeof buf, "%08llx", (unsigned long long)(h & 0xFFFFFFFFULL));
    return buf;
}

}  // namespace

// ------------------------------------------------------------------ time estimates

std::string kind_of(const std::string & title) {
    if (starts(title, "Continue ")) return "";
    if (starts(title, "Fix verify after") || starts(title, "Fix contract after")) return "fix";
    // Only the 4 built-in /pipeline stages: a task-file pipeline also has "Stage i/N" titles, and its times would skew
    // the history of the built-in stages.
    for (const char * s : {"Stage 1/4: Explore & Architecture Plan", "Stage 2/4: Implementation",
                           "Stage 3/4: Batched Build & Validation", "Stage 4/4: Independent QA & Runtime Verification"})
        if (starts(title, s)) return std::string("stage") + title[6];
    if (starts(title, "Endless [") && title.size() > 9 && title[9] >= '1' && title[9] <= '5')
        return std::string("endless") + title[9];
    return "task";
}

std::string kind_label(const std::string & kind) {
    if (starts(kind, "stage")) return "stage " + kind.substr(5);
    if (starts(kind, "endless")) return "endless phase " + kind.substr(7);
    if (kind == "fix") return "fix task";
    return "task";
}

fs::path history_file(const fs::path & repo) {
    fs::path q = repo;
    if (!q.has_filename()) q = q.parent_path();
    std::string name = to_s(q.filename());
    for (auto & c : name)
        if (!std::isalnum((unsigned char)c) && c != '-' && c != '_' && c != '.') c = '_';
    if (name.size() > 40) name.resize(40);
    return dirs::state() / "estimates" / (name + "-" + path_hash(repo) + ".jsonl");
}

std::map<std::string, std::vector<sample>> load_history(const fs::path & file) {
    std::map<std::string, std::vector<sample>> out;
    std::ifstream f(file, std::ios::binary);
    for (std::string line; std::getline(f, line);) {
        const auto j = nlohmann::json::parse(line, nullptr, false);
        if (!j.is_object() || !j.contains("kind") || !j["kind"].is_string() || !j.contains("minutes") ||
            !j["minutes"].is_number())
            continue;
        sample s;
        s.minutes = j["minutes"].get<double>();
        s.turns = j.contains("turns") && j["turns"].is_number_integer() ? j["turns"].get<int>() : 0;
        if (s.minutes > 0) out[j["kind"].get<std::string>()].push_back(s);
    }
    return out;
}

void append_history(const fs::path & file, const std::string & kind, const sample & s) {
    std::vector<std::string> lines;
    {
        std::ifstream f(file, std::ios::binary);
        for (std::string line; std::getline(f, line);)
            if (!line.empty()) lines.push_back(line);
    }
    nlohmann::json j = {{"kind", kind},
                        {"minutes", std::round(s.minutes * 100) / 100},
                        {"turns", s.turns},
                        {"at", (long long)std::chrono::duration_cast<std::chrono::seconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count()}};
    lines.push_back(j.dump());
    if (lines.size() > HISTORY_LINES) lines.erase(lines.begin(), lines.end() - long(HISTORY_LINES));
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::ofstream f(file, std::ios::binary | std::ios::trunc);
    for (const auto & l : lines) f << l << "\n";
}

double percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    const double pos = std::clamp(p, 0.0, 100.0) / 100.0 * double(v.size() - 1);
    const size_t lo = size_t(pos);
    const size_t hi = std::min(lo + 1, v.size() - 1);
    return v[lo] + (v[hi] - v[lo]) * (pos - double(lo));
}

estimate estimate_for(const std::vector<sample> & history, double elapsed_min, int turns_left,
                      const std::vector<double> & turn_minutes) {
    estimate e;
    std::vector<double> mins;
    for (const auto & s : history) mins.push_back(s.minutes);
    if (!mins.empty()) {
        e.runs = int(mins.size());
        e.p25 = percentile(mins, 25);
        e.p50 = percentile(mins, 50);
        e.p75 = percentile(mins, 75);
        e.p90 = percentile(mins, 90);
        e.longer = mins.size() >= MIN_LONGER_RUNS && elapsed_min > e.p90;
    }
    if (turn_minutes.size() >= MIN_TURN_SAMPLES && turns_left >= 0)
        e.upper = elapsed_min + double(turns_left) * percentile(turn_minutes, 90);
    return e;
}

std::string time_line(const std::string & kind, double elapsed_s, const estimate & e, double pipe_lo, double pipe_hi) {
    std::string s = kind_label(kind) + ": " + clock(elapsed_s) + " so far";
    if (e.runs > 0)
        s += MID + std::string("usually ") + range(e.p25, e.p75) + " min (" + std::to_string(e.runs) +
             (e.runs == 1 ? " run)" : " runs)");
    if (e.longer) s += MID + std::string("longer than usual");
    if (e.upper >= 0) s += MID + std::string("at most ") + std::to_string(whole_minutes(e.upper)) + " min (turn budget)";
    if (pipe_lo >= 0) s += MID + std::string("pipeline ~") + range(pipe_lo, pipe_hi) + " min";
    return s;
}

// ------------------------------------------------------------------ prompt reading

double read_tokens(const read_stats & rs, size_t body_chars) {
    const size_t fresh = body_chars > rs.body_chars ? body_chars - rs.body_chars : body_chars;
    return double(fresh) / rs.chars_per_token;
}

void learn_read(read_stats & rs, size_t body_chars, const std::string & response_json) {
    rs.body_chars = body_chars;
    const auto j = nlohmann::json::parse(response_json, nullptr, false);
    if (!j.is_object() || !j.contains("timings") || !j.at("timings").is_object()) return;
    const auto & t = j.at("timings");
    const double read = t.value("prompt_n", 0.0), cached = t.value("cache_n", 0.0);
    const double per_s = t.value("prompt_per_second", 0.0);
    // Short prompts give ratios and speeds that say little: the fixed cost of a request rules them.
    if (read + cached >= 200) rs.chars_per_token = std::clamp(double(body_chars) / (read + cached), 2.0, 8.0);
    if (read >= 300 && per_s > 0) rs.tokens_per_s = rs.tokens_per_s > 0 ? 0.7 * rs.tokens_per_s + 0.3 * per_s : per_s;
}

std::string reading_text(double tokens, double tokens_per_s) {
    char count[32];
    if (tokens >= 10000) std::snprintf(count, sizeof count, "%.0fK", tokens / 1000);
    else std::snprintf(count, sizeof count, "%.1fK", tokens / 1000);
    std::string s = std::string("reading ~") + count + " new tokens";
    if (tokens_per_s > 0) s += " (about " + clock(tokens / tokens_per_s) + ")";
    return s + ", then writing";
}

// ------------------------------------------------------------------ plan band

std::string plan_label(const std::string & title) {
    if (starts(title, "Continue ")) return plan_label(title.substr(9));
    if (starts(title, "Fix verify after")) return "fix verify";
    if (starts(title, "Fix contract after")) return "fix contract";
    const std::string kind = kind_of(title);
    if (starts(kind, "stage")) {
        const size_t colon = title.find(':');
        std::string name = colon == std::string::npos ? "" : title.substr(colon + 1);
        name.erase(0, name.find_first_not_of(' '));
        return kind.substr(5) + (name.empty() ? "" : " " + cut(name, 22));
    }
    if (starts(kind, "endless")) return cut(title.substr(8), 26);
    return cut(title, 24);
}

std::string plan_band(const std::vector<plan_item> & items, int cols) {
    std::string full;
    for (size_t i = 0; i < items.size(); ++i)
        full += (i ? "   " : "") + std::string(glyph(items[i].state)) + " " + plan_label(clean(items[i].title));
    if (width(full) <= cols) return full;
    size_t cur = items.size();
    for (size_t i = 0; i < items.size() && cur == items.size(); ++i)
        if (items[i].state == mark::running) cur = i;
    for (size_t i = 0; i < items.size() && cur == items.size(); ++i)
        if (items[i].state == mark::waiting) cur = i;
    int done = 0, failed = 0;
    for (const auto & it : items) {
        done += it.state == mark::done;
        failed += it.state == mark::failed;
    }
    std::string s;
    if (cur < items.size()) {
        s = "step " + std::to_string(cur + 1) + "/" + std::to_string(items.size()) + ": " +
            plan_label(clean(items[cur].title));
        for (size_t i = cur + 1; i < items.size(); ++i)
            if (items[i].state == mark::waiting) {
                s += " -> next: " + plan_label(clean(items[i].title));
                break;
            }
    } else {
        s = std::to_string(items.size()) + " steps";
    }
    if (done || failed) {
        s += " (";
        if (done) s += std::string(glyph(mark::done)) + std::to_string(done);
        if (failed) s += std::string(done ? " " : "") + glyph(mark::failed) + std::to_string(failed);
        s += ")";
    }
    return s;
}

int pipeline_percent(const std::vector<plan_item> & items) {
    int total = 0, done = 0;
    for (const auto & it : items)
        if (starts(kind_of(it.title), "stage")) {
            ++total;
            done += it.state == mark::done;
        }
    return total ? done * 100 / total : -1;
}

// ------------------------------------------------------------------ terminal sequences

std::string progress_seq(int state, int percent) {
    return "\x1b]9;4;" + std::to_string(std::clamp(state, 0, 4)) + ";" + std::to_string(std::clamp(percent, 0, 100)) +
           "\x07";
}

std::string notify_seq(const std::string & title, const std::string & body, bool osc777) {
    if (osc777) {
        std::string t = clean(title);
        std::replace(t.begin(), t.end(), ';', ',');
        return "\x1b]777;notify;" + t + ";" + clean(body) + "\x07";
    }
    // The text starts with the title, never with a digit: ConEmu reads "OSC 9;<number>" as its own commands.
    return "\x1b]9;" + clean(title) + ": " + clean(body) + "\x07";
}

bool prefers_osc777() {
    const char * vte = std::getenv("VTE_VERSION");
    const char * t = std::getenv("TERM");
    const std::string term = t ? t : "";
    return (vte && *vte) || starts(term, "foot") || term.find("rxvt") != std::string::npos;
}

std::string title_seq(const std::string & text) { return "\x1b]0;" + clean(text) + "\x07"; }

std::string event_json(const std::string & event, const std::string & repo, const std::string & text) {
    nlohmann::json j = {{"event", event},
                        {"repo", repo},
                        {"text", text},
                        {"time", (long long)std::chrono::duration_cast<std::chrono::seconds>(
                                     std::chrono::system_clock::now().time_since_epoch())
                                     .count()}};
    return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

// ------------------------------------------------------------------ recap

std::vector<std::string> recap_lines(const recap_input & r) {
    auto count = [](size_t n, const char * one, const char * many) {
        return std::to_string(n) + " " + (n == 1 ? one : many);
    };
    auto names = [](const std::vector<std::string> & v) {
        std::string s;
        for (size_t i = 0; i < v.size() && i < 3; ++i) s += (i ? "; " : "") + cut(v[i], 50);
        if (v.size() > 3) s += "; +" + std::to_string(v.size() - 3) + " more";
        return s;
    };
    std::vector<std::string> out;
    std::string head = "While you were away (" + std::to_string(std::max(1L, std::lround(r.away_s / 60))) + " min): ";
    if (r.done.empty() && r.failures.empty() && !r.commits) head += "nothing finished";
    else
        head += count(r.done.size(), "step done", "steps done") + ", " + count(size_t(r.commits), "commit", "commits") +
                ", " + count(r.failures.size(), "failure", "failures");
    out.push_back(head);
    if (!r.done.empty()) out.push_back("  done: " + names(r.done));
    if (!r.failures.empty()) out.push_back("  failed or stopped: " + names(r.failures));
    if (!r.now.empty()) out.push_back("  now: " + r.now);
    if (r.questions > 0) out.push_back("  " + count(size_t(r.questions), "question waits", "questions wait") +
                                       ": type the answer, or /answer");
    return out;
}

// ------------------------------------------------------------------ key hints

std::string hint_text(ui_state s, bool endless) {
    switch (s) {
        case ui_state::busy:
            return std::string("Esc stop this step") + (endless ? MID + std::string("Esc Esc also stop endless") : "") +
                   MID + "Enter queue a task" + MID + "/steer <msg> guide it" + MID + "? help";
        case ui_state::question:
            return std::string("click an option or type its number") + MID + "or type your own answer" + MID +
                   "/auto let the worker decide";
        case ui_state::sessions:
            return std::string("click [join] or [delete]") + MID + "Esc close the list";
        case ui_state::idle: break;
    }
    return std::string("Enter run a task") + MID + "@ attach a file" + MID + "/ commands (Tab completes)" + MID +
           "! run a command" + (endless ? MID + std::string("Esc Esc stop endless") : "") + MID + "? help" + MID +
           "Ctrl+Q leave";
}

std::vector<help_line> help_lines(ui_state s, bool endless, bool saved_work) {
    std::vector<help_line> h;
    auto now = [&](const std::string & t) { h.push_back({t, true}); };
    auto later = [&](const std::string & t) { h.push_back({t, false}); };
    switch (s) {
        case ui_state::busy:
            now("Esc              stop this step (the queue goes on)");
            if (endless) now("Esc Esc          stop the step and endless mode");
            now("type + Enter     queue a task: it runs after this step");
            now("/steer <msg>     a message to the worker, read at its next step");
            now("/interrupt <t>   stop this step and run <t> first");
            now("/tasks, /drop N  the queue and how to remove from it");
            now("/status          turns, effort, queue, goal");
            later("/resume, /continue, /repo, /new   when the step has ended (or after Esc)");
            break;
        case ui_state::question:
            now("click an option, or type its number + Enter   answer with that option");
            now("type any text + Enter                         your own answer");
            now("/auto                                         let the worker decide; no more questions");
            now("Esc                                           stop the step instead");
            break;
        case ui_state::sessions:
            now("click [join]     continue that session");
            now("click [delete]   move it to sessions/deleted (it can be put back)");
            now("Esc              close the list");
            break;
        case ui_state::idle:
            now("type + Enter     run a task");
            now("/pipeline <goal> plan, build, check and QA in 4 stages");
            now("@part + Tab      attach a file;  !cmd  run a command here");
            now("/sessions        earlier sessions, with join and delete");
            if (saved_work) now("/continue        go on with the work the last TUI left;  /forget  drop it");
            now(endless ? "/endless         turn endless mode off (Esc Esc too)" : "/endless         improve the code until a sweep finds nothing");
            now("/help            every command;  Ctrl+Q  leave");
            later("Esc stop, /steer, /interrupt   while a step runs");
            break;
    }
    return h;
}

// ------------------------------------------------------------------ unfinished work

fs::path resume_file(const fs::path & repo) {
    const fs::path h = history_file(repo);  // the same <folder>-<hash> name
    fs::path name = h.filename();
    name.replace_extension(".json");
    return dirs::state() / "resume" / name;
}

std::vector<saved_task> load_saved(const fs::path & file, double * saved_at) {
    std::vector<saved_task> out;
    if (saved_at) *saved_at = 0;
    std::ifstream f(file, std::ios::binary);
    if (!f) return out;
    std::stringstream ss;
    ss << f.rdbuf();
    const auto j = nlohmann::json::parse(ss.str(), nullptr, false);
    if (!j.is_object() || !j.contains("tasks") || !j["tasks"].is_array()) return out;
    if (saved_at) *saved_at = j.value("saved", 0.0);
    for (const auto & t : j["tasks"]) {
        if (!t.is_object() || !t.contains("title") || !t["title"].is_string()) continue;
        saved_task s;
        s.title = t.value("title", "");
        s.task = t.value("task", "");
        s.interrupted = t.value("interrupted", false);
        s.transcript = t.value("transcript", "");
        s.turns = t.value("turns", 0);
        s.budget = t.value("budget", 0);
        s.effort = t.value("effort", "");
        s.light = t.value("light", false);
        s.clean_start = t.value("clean_start", false);
        if (!s.title.empty()) out.push_back(std::move(s));
    }
    return out;
}

long saved_owner(const fs::path & file) {
    std::ifstream f(file, std::ios::binary);
    if (!f) return 0;
    std::stringstream ss;
    ss << f.rdbuf();
    const auto j = nlohmann::json::parse(ss.str(), nullptr, false);
    return j.is_object() && j.contains("pid") && j["pid"].is_number_integer() ? j["pid"].get<long>() : 0;
}

void write_saved(const fs::path & file, const std::vector<saved_task> & tasks, long owner_pid) {
    std::error_code ec;
    if (tasks.empty()) {
        fs::remove(file, ec);
        return;
    }
    nlohmann::json arr = nlohmann::json::array();
    for (const auto & s : tasks) {
        nlohmann::json t = {{"title", s.title}, {"task", s.task}};
        if (s.interrupted) {
            t["interrupted"] = true;
            t["transcript"] = s.transcript;
            t["turns"] = s.turns;
            t["budget"] = s.budget;
            t["effort"] = s.effort;
            t["light"] = s.light;
            t["clean_start"] = s.clean_start;
        }
        arr.push_back(std::move(t));
    }
    const double now = double(std::chrono::duration_cast<std::chrono::seconds>(
                                  std::chrono::system_clock::now().time_since_epoch()).count());
    const nlohmann::json j = {{"saved", now}, {"pid", owner_pid}, {"tasks", arr}};
    fs::create_directories(file.parent_path(), ec);
    fs::path tmp = file;
    tmp += ".tmp";
    {
        std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
        if (!o) return;
        o << j.dump(1, ' ', false, nlohmann::json::error_handler_t::replace) << "\n";
        if (!o) return;
    }
    fs::rename(tmp, file, ec);
    if (ec) fs::remove(tmp, ec);
}

int continue_turns(const saved_task & t) { return std::max(CONTINUE_TURNS_MIN, t.budget - t.turns); }

std::string continue_text(const saved_task & t) {
    std::string when = t.turns > 0 ? "after " + std::to_string(t.turns) + " of " + std::to_string(t.budget) + " turns"
                                   : "before its first turn ended";
    return "The TUI stopped while you worked on this task (" + when +
           "), so your last step may be unfinished. Look at what you changed (`git status`, `git diff`, the files you "
           "wrote) before you go on. Continue the task from where it stopped; you have " +
           std::to_string(continue_turns(t)) + " turns. If something blocks you, stop and say exactly what.\n\n"
           "The task, word for word:\n" + t.task;
}

std::string load_conversation(const fs::path & transcript, size_t * messages) {
    if (messages) *messages = 0;
    nlohmann::json msgs = nlohmann::json::array();
    std::ifstream f(transcript, std::ios::binary);
    for (std::string line; std::getline(f, line);) {
        const auto j = nlohmann::json::parse(line, nullptr, false);
        if (j.is_object() && j.contains("role")) msgs.push_back(j);
    }
    // A compact starts a fresh context with a new system message: the conversation is what follows the last one.
    for (size_t i = msgs.size(); i-- > 1;)
        if (msgs[i].value("role", "") == "system") {
            msgs.erase(msgs.begin(), msgs.begin() + long(i));
            break;
        }
    // Back to the last assistant tool call that has all its results; a later call without them is the open end.
    for (size_t i = msgs.size(); i-- > 0;) {
        const auto & m = msgs[i];
        if (m.value("role", "") != "assistant" || !m.contains("tool_calls") || !m["tool_calls"].is_array()) continue;
        size_t results = 0;
        for (size_t k = i + 1; k < msgs.size() && msgs[k].value("role", "") == "tool"; ++k) ++results;
        if (results < m["tool_calls"].size()) msgs.erase(msgs.begin() + long(i), msgs.end());
        break;
    }
    if (messages) *messages = msgs.size();
    return msgs.empty() ? std::string() : msgs.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

namespace {

// A message's text: a string, or the text parts of a content array (images and other parts are left out).
std::string content_text(const nlohmann::json & m) {
    if (!m.contains("content")) return "";
    const auto & c = m["content"];
    if (c.is_string()) return c.get<std::string>();
    std::string out;
    if (c.is_array())
        for (const auto & p : c)
            if (p.is_object() && p.value("type", "") == "text" && p.contains("text") && p["text"].is_string())
                out += (out.empty() ? "" : "\n") + p["text"].get<std::string>();
    return out;
}

std::string strip(const std::string & s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

}  // namespace

std::vector<history_item> history_items(const fs::path & transcript, size_t max_items, size_t * skipped) {
    if (skipped) *skipped = 0;
    std::vector<history_item> items;
    std::ifstream f(transcript, std::ios::binary);
    bool next_ok = true;  // from the meta line of the tool call whose result comes next
    for (std::string line; std::getline(f, line);) {
        const auto m = nlohmann::json::parse(line, nullptr, false);
        if (!m.is_object()) continue;
        if (m.contains("meta") && m["meta"].is_object()) {
            if (m["meta"].contains("tool")) next_ok = m["meta"].value("ok", true);
            continue;
        }
        const std::string role = m.value("role", "");
        if (role == "user") {
            std::string t = content_text(m);
            const size_t task = t.rfind("TASK:\n");
            if (task != std::string::npos) t = t.substr(task + 6);
            t = strip(t);
            if (!t.empty()) items.push_back({history_item::user, t, "", true});
        } else if (role == "assistant") {
            const std::string t = strip(content_text(m));
            if (!t.empty()) items.push_back({history_item::assistant, t, "", true});
            if (m.contains("tool_calls") && m["tool_calls"].is_array())
                for (const auto & c : m["tool_calls"]) {
                    if (!c.is_object() || !c.contains("function") || !c["function"].is_object()) continue;
                    const auto & fn = c["function"];
                    const nlohmann::json a = fn.contains("arguments") ? fn["arguments"] : nlohmann::json();
                    items.push_back({history_item::call, a.is_string() ? a.get<std::string>() : a.dump(),
                                     fn.value("name", "?"), true});
                }
        } else if (role == "tool") {
            items.push_back({history_item::result, strip(content_text(m)), "", next_ok});
            next_ok = true;
        }
    }
    if (items.size() > max_items) {
        if (skipped) *skipped = items.size() - max_items;
        items.erase(items.begin(), items.end() - long(max_items));
    }
    return items;
}

}  // namespace llm::tui_status
