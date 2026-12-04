#include "tui.h"

#include "agent.h"
#include "daily.h"
#include "dirs.h"
#include "lineedit.h"
#include "permissions.h"
#include "proc.h"
#include "repomap.h"
#include "repos.h"
#include "server-common.h"
#include "term.h"
#include "tui_status.h"
#include "vault.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace llm::tui {

namespace {

fs::path utf8_path(const std::string & s) { return fs::path(std::u8string(s.begin(), s.end())); }

using lineedit::to_u32;
using lineedit::to_utf8;
using pipeline::stage;

const std::vector<std::string> SLASH_COMMANDS = {
    "/help", "/pipeline", "/endless", "/stop", "/abort", "/effort", "/auto", "/answer", "/status", "/contract", "/probe",
    "/steer", "/ask", "/interrupt", "/tasks", "/drop", "/clear", "/sessions", "/resume", "/continue", "/forget",
    "/new", "/compact",
    "/map", "/slice", "/shader", "/render", "/shot", "/web", "/lib", "/fetch", "/profile", "/quit",
    "/repo", "/cd", "/repos", "/verify", "/ls", "/find", "/vault", "/exit"};
const std::vector<std::string> PATH_COMMANDS = {"/repo", "/cd", "/ls", "/probe", "/render", "/shot"};
const std::vector<std::string> MENTION_COMMANDS = {"/steer", "/ask", "/interrupt", "/pipeline"};
const char * const SPINNER[] = {"\xE2\xA0\x8B", "\xE2\xA0\x99", "\xE2\xA0\xB9", "\xE2\xA0\xB8", "\xE2\xA0\xBC",
                                "\xE2\xA0\xB4", "\xE2\xA0\xA6", "\xE2\xA0\xA7", "\xE2\xA0\x87", "\xE2\xA0\x8F"};
constexpr size_t HISTORY_KEEP = 150;
constexpr size_t SESSION_CHARS_MAX = 224000;  // about 56K tokens: past this the next task starts a fresh session
constexpr int VAULT_COMMITS = 40;  // commits in a project's vault review area
constexpr size_t LIGHT_SESSION_CHARS_MAX = 96000;  // about 24K tokens: the helper's context is 64K
constexpr long LIGHT_COMPACT_TOKENS = 40000;       // the helper's context is 64K: room for the reply and tool results
constexpr int WORKER_TASKS_PER_REPORT = 3;
constexpr int WORKER_TASKS_MAX = 20;  // in 1 TUI: a worker that adds tasks in a loop stops at this many
constexpr int TRANSCRIPT_DAYS = 14;   // older session transcripts are deleted when a TUI starts
constexpr size_t SHELL_LINES_MAX = 400;
constexpr int JOIN_W = 6, DELETE_W = 8;  // the buttons "[join]" and "[delete]" of a session row
constexpr size_t OPTIONS_SHOWN_MAX = 9;  // options of a question in the lines above the prompt (digits 1-9)
constexpr int AREA_MIN_COLS = 60;       // narrower: no lines above the prompt, the prompt line keeps the status
constexpr double RECAP_AFTER_S = 180;    // out of focus this long: a recap on the next focus
constexpr double PROGRESS_EVERY_S = 5;   // some terminals clear the taskbar progress after about 15 s
constexpr size_t PLAN_DONE_KEEP = 8;     // finished steps the plan band still shows
constexpr size_t EVENTS_KEEP = 200;      // events kept for the recap
constexpr size_t TURN_SAMPLES_KEEP = 200;

std::string to_s(const fs::path & p) {
    const std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}

std::string folder_name(const fs::path & p) {
    fs::path q = p;
    if (!q.has_filename()) q = q.parent_path();
    return to_s(q.filename());
}

bool starts(const std::string & s, const std::string & p) { return s.compare(0, p.size(), p) == 0; }

std::string trim(std::string s) {
    s.erase(0, s.find_first_not_of(" \t\r\n"));
    while (!s.empty() && std::isspace((unsigned char)s.back())) s.pop_back();
    return s;
}

std::string first_line(const std::string & s, size_t max = 160) {
    std::string l = s.substr(0, s.find('\n'));
    if (!l.empty() && l.back() == '\r') l.pop_back();
    return l.size() > max ? l.substr(0, max) + "..." : l;
}

// At most max bytes of a text, cut between two UTF-8 characters.
std::string head_bytes(const std::string & s, size_t max) {
    if (s.size() <= max) return s;
    size_t n = max;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    return s.substr(0, n);
}

std::vector<std::string> lines_of(const std::string & s) {
    std::vector<std::string> out;
    std::stringstream ss(s);
    for (std::string ln; std::getline(ss, ln);) {
        if (!ln.empty() && ln.back() == '\r') ln.pop_back();
        out.push_back(ln);
    }
    return out;
}

// The first word and the rest of a command line.
std::pair<std::string, std::string> head_rest(const std::string & s) {
    const size_t sp = s.find_first_of(" \t");
    if (sp == std::string::npos) return {s, ""};
    return {s.substr(0, sp), trim(s.substr(sp))};
}

// Splits arguments at spaces, keeping "quoted parts" together (the quotes go).
std::vector<std::string> split_args(const std::string & s) {
    std::vector<std::string> out;
    std::string cur;
    bool q = false, any = false;
    for (char c : s) {
        if (c == '"') { q = !q; any = true; continue; }
        if (!q && std::isspace((unsigned char)c)) {
            if (any) out.push_back(cur);
            cur.clear();
            any = false;
            continue;
        }
        cur += c;
        any = true;
    }
    if (any) out.push_back(cur);
    return out;
}

bool is_number(const std::string & s) {
    return !s.empty() && s.size() < 6 && std::all_of(s.begin(), s.end(), [](char c) { return std::isdigit((unsigned char)c); });
}

// The git repository that holds p (the folder with .git), or p itself.
fs::path repo_root(const fs::path & p) {
    std::error_code ec;
    for (fs::path q = p; !q.empty(); q = q.parent_path()) {
        if (fs::exists(q / ".git", ec)) return q;
        if (q == q.parent_path()) break;
    }
    return p;
}

// A folder that is not a project: a drive or file-system root, or the home folder itself.
std::string unsafe_repo(const fs::path & p) {
    if (p == p.root_path() || p.parent_path() == p) return "a file-system root is not a project";
    const char * home = std::getenv("USERPROFILE");
    if (!home) home = std::getenv("HOME");
    std::error_code ec;
    if (home && fs::equivalent(p, home, ec)) return "the home folder is not a project";
    return "";
}

std::string clock(double seconds) {
    const int s = int(std::max(0.0, seconds));
    char buf[16];
    std::snprintf(buf, sizeof buf, "%02d:%02d", s / 60, s % 60);
    return buf;
}

double now_s() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

class app {
public:
    app(const options & opt, const backend & be) : opt_(opt), be_(be), repo_(opt.repo), shell_cwd_(opt.repo) {
        mem_ = pipeline::load_state(repo_);
        effort_mode_ = !opt.effort.empty() ? opt.effort : mem_.effort_mode;
        if (effort_mode_ != "low" && effort_mode_ != "medium" && effort_mode_ != "high") effort_mode_ = "auto";
        endless_ = opt.endless;
        ask_mode_ = opt.ask;
        policy_.load();
        vault_ = vault::find(opt.vault, &vault_error_);
        vault_on_ = !vault_.empty();
    }

    int run() {
        load_history();
        agent::remove_old_transcripts(TRANSCRIPT_DAYS);
        ed_ = std::make_unique<lineedit::editor>(history_, [this](const std::string & b) { return complete(b); });
        auto reader = term::open_reader();
        tty_ = reader != nullptr && term::enable_vt_output();
        color_ = tty_ && !std::getenv("NO_COLOR");
        // LLM_LINKS=0 for a terminal that shows OSC 8 as text; LLM_LINKS=1 also without a terminal (tests).
        const char * lk = std::getenv("LLM_LINKS");
        links_ = lk && *lk ? std::string(lk) != "0" : tty_;
        // Notifications, taskbar progress and focus reports: only in a terminal; LLM_NOTIFY=0 turns them off.
        const char * nf = std::getenv("LLM_NOTIFY");
        notify_ = tty_ && !(nf && std::string(nf) == "0");
        if (notify_) {
            osc777_ = tui_status::prefers_osc777();
            if (const char * cmd = std::getenv("LLM_NOTIFY_CMD")) notify_cmd_ = trim(cmd);
            reader->report_focus(true);
            out(term::FOCUS_ON);
        }
        const char * ms = std::getenv("LLM_MOUSE");
        mouse_ok_ = tty_ && !(ms && std::string(ms) == "0");
        const char * hs = std::getenv("LLM_HINTS");
        hints_ = tty_ && !(hs && std::string(hs) == "0");
        pipeline::exclude_own_files(repo_);
        repos::remember(repo_);
        vulkan_ = pipeline::repo_has_vulkan(repo_);
        load_files();
        build_vocabulary();
        banner();
        load_saved_work();
        if (opt_.resume) continue_saved();  // before the worker starts and before --task-file: the old work goes first
        for (const auto & s : opt_.initial) enqueue(s.title, s.task);

        proc::full_speed();  // an unattended run sits in a background window that Windows would otherwise throttle
        worker_ = std::thread([this] { worker_loop(); });
        ticker_ = std::thread([this] { ticker_loop(); });
        if (reader) read_keys(*reader);
        else read_plain();

        quit_ = true;
        abort_ = true;
        shell_stop_ = true;
        endless_ = false;
        wake_.notify_all();
        if (worker_.joinable()) worker_.join();
        if (ticker_.joinable()) ticker_.join();
        for (auto & t : aux_)
            if (t.joinable()) t.join();
        {
            std::lock_guard<std::recursive_mutex> lk(ui_mu_);
            if (tty_) out(clear_area());
            if (notify_) out(tui_status::progress_seq(0, 0) + term::FOCUS_OFF);
        }
        title("closed");
        return 0;
    }

private:
    // ------------------------------------------------------------------ input

    void read_keys(term::key_reader & reader) {
        draw();
        while (!quit_) {
            const lineedit::key k = reader.read(100);
            sync_mouse(reader);
            if (k.none()) continue;
            if (k.name == "eof") break;
            if (k.name == "focus-in" || k.name == "focus-out") {
                focus(k.name == "focus-in");
                continue;
            }
            if (k.name == "click") {
                click(reader, k.col, k.row);
                continue;
            }
            if (k.name == "esc" && picker_open()) {
                close_picker();
                continue;
            }
            if (k.name == "esc" && input_empty() && escape()) continue;
            if (k.name == "?" && input_empty()) {  // help for now, at once; a "?" inside a line stays text
                show_help();
                continue;
            }
            std::string submitted;
            {
                std::lock_guard<std::recursive_mutex> lk(ui_mu_);
                const lineedit::action a = ed_->feed(k);
                if (a.kind == "interrupt") break;
                if (a.kind == "clear_screen") {
                    out("\x1b[2J\x1b[H");
                    area_drawn_ = 0;
                }
                if (a.kind == "show") show(a.candidates);
                if (a.kind == "submit") {
                    picker_.clear();  // a typed command or task closes the session list
                    out(clear_area() + prefix() + a.line + "\n");
                    submitted = a.line;
                }
                draw();
            }
            if (!submitted.empty()) handle(submitted);
        }
    }

    // Clicks are reported only while options are on the screen: at all other times a drag selects text as usual.
    // No selection while work runs: in a conhost window a selection blocks every console write, and the worker
    // prints under ui_mu_, so one click on the window stopped the run until a key was pressed.
    void sync_mouse(term::key_reader & reader) {
        bool want = false;
        if (mouse_ok_) {
            std::lock_guard<std::recursive_mutex> lk(ui_mu_);
            want = area_opts_n_ > 0 || picker_n_ > 0;
        }
        reader.report_mouse(want);
        reader.allow_selection(!busy_ && !endless_ && aux_running_ == 0 && vault_running_ == 0);
    }

    // A click on an option line above the prompt answers with that option. The prompt is one line and holds the
    // cursor, so the option rows count up from the cursor row.
    // A click on a session row's [join] or [delete] does that to the session.
    void click(term::key_reader & reader, int col, int row) {
        const int prompt = reader.cursor_row();
        if (prompt <= 0) return;
        int answer = 0;
        fs::path join, drop;
        {
            std::lock_guard<std::recursive_mutex> lk(ui_mu_);
            const int top = prompt - area_drawn_;
            const int first = top + area_opts_at_;
            if (area_opts_n_ > 0 && row >= first && row < first + area_opts_n_) answer = row - first + 1;
            const int pfirst = top + picker_at_;
            if (picker_n_ > 0 && row >= pfirst && row < pfirst + picker_n_ && size_t(row - pfirst) < picker_.size()) {
                const pick_row & r = picker_[size_t(row - pfirst)];
                if (!r.current && col >= join_col_ && col < join_col_ + JOIN_W) join = r.path;
                if (!r.current && col >= delete_col_ && col < delete_col_ + DELETE_W) drop = r.path;
            }
        }
        if (answer > 0) {
            take_answer(std::to_string(answer));
        } else if (!join.empty()) {
            close_picker();
            resume(to_s(join.stem()));
        } else if (!drop.empty()) {
            delete_session(drop);
            open_picker(sessions());  // the list without it
        }
    }

    bool input_empty() {
        std::lock_guard<std::recursive_mutex> lk(ui_mu_);
        return ed_->text().empty();
    }

    // Esc on an empty prompt: stops the running step or command (endless mode goes on with its next phase). A second
    // Esc within 1 s also stops endless mode. False when there was nothing to stop: the key then does its usual job.
    bool escape() {
        const double t = now_s();
        const bool twice = t - last_esc_ < 1.0;
        last_esc_ = t;
        if (aux_running_ > 0) {
            shell_stop_ = true;
            print(red("Stopping the running command (Esc)..."));
        } else if (busy_) {
            if (!abort_) print(red("Stopping the current step (Esc)..."));
            abort_ = true;
        } else if (!(endless_ && twice)) {
            return false;
        }
        if (twice && endless_) {
            endless_ = false;
            wake_.notify_all();
            print(yellow("Endless mode off (Esc Esc)."));
        }
        return true;
    }

    tui_status::ui_state ui_state_now() {
        bool asking = false;
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            asking = awaiting_;
        }
        if (asking) return tui_status::ui_state::question;
        {
            std::lock_guard<std::recursive_mutex> lk(ui_mu_);
            if (!picker_.empty()) return tui_status::ui_state::sessions;
        }
        return busy_ || aux_running_ > 0 ? tui_status::ui_state::busy : tui_status::ui_state::idle;
    }

    // `?`: what works now, then (dimmed) what does not and when it does.
    void show_help() {
        bool saved = false;
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            saved = !saved_.empty();
        }
        print(cyan("Now:"));
        bool later_head = false;
        for (const auto & l : tui_status::help_lines(ui_state_now(), endless_, saved)) {
            if (!l.now && !later_head) {
                print(dim("Not now:"));
                later_head = true;
            }
            print(l.now ? "  " + l.text : dim("  " + l.text));
        }
    }

    // ------------------------------------------------------------------ the session list above the prompt

    bool picker_open() {
        std::lock_guard<std::recursive_mutex> lk(ui_mu_);
        return !picker_.empty();
    }

    void close_picker() {
        {
            std::lock_guard<std::recursive_mutex> lk(ui_mu_);
            picker_.clear();
        }
        draw();
    }

    // Pins the sessions above the prompt with their buttons. Not without a terminal, a mouse, or another session.
    void open_picker(const std::vector<fs::path> & list) {
        std::vector<pick_row> rows;
        bool others = false;
        if (tty_ && mouse_ok_)
            for (size_t i = 0; i < list.size(); ++i) {
                const auto [task, n] = session_info(list[i]);
                const bool current = list[i] == transcript_ || list[i] == light_transcript_;
                others = others || !current;
                rows.push_back({list[i], "[" + std::to_string(i + 1) + "] " + to_s(list[i].stem()) + " | " +
                                             std::to_string(n) + " messages | " + task, current});
            }
        {
            std::lock_guard<std::recursive_mutex> lk(ui_mu_);
            picker_ = others ? std::move(rows) : std::vector<pick_row>();
        }
        draw();
    }

    // Moves a transcript to sessions/deleted: a click can be a mistake, and the file stays there to restore.
    void delete_session(const fs::path & p) {
        if (p == transcript_ || p == light_transcript_) {
            print(yellow("That is the active session: /new starts another one first."));
            return;
        }
        std::error_code ec;
        const fs::path dir = dirs::state() / "sessions" / "deleted";
        fs::create_directories(dir, ec);
        fs::rename(p, dir / p.filename(), ec);
        if (ec) print(red("Could not delete " + to_s(p.stem()) + ": " + ec.message()));
        else print("Deleted session " + to_s(p.stem()) + dim(" (moved to " + to_s(dir) + ")"));
    }

    // Without a terminal (a pipe or a file) one input line is one submitted line. At the end of the input the queued
    // work still runs; the TUI ends when it is done (a scripted session).
    void read_plain() {
        std::string line;
        bool first = true;
        while (!quit_ && std::getline(std::cin, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (first && line.compare(0, 3, "\xEF\xBB\xBF") == 0) line.erase(0, 3);  // PowerShell pipes start with one
            first = false;
            print("> " + line);
            handle(line);
        }
        std::unique_lock<std::mutex> lk(q_mu_);
        idle_.wait(lk, [this] {
            return quit_ || (queue_.empty() && !busy_ && !endless_ && aux_running_ == 0 && vault_running_ == 0);
        });
    }

    // ------------------------------------------------------------------ output

    void out(const std::string & s) {
        std::fwrite(s.data(), 1, s.size(), stdout);
        std::fflush(stdout);
    }

    std::string paint(const char * code, const std::string & s) const {
        return color_ ? std::string("\x1b[") + code + "m" + s + "\x1b[0m" : s;
    }
    std::string dim(const std::string & s) const { return paint("2", s); }
    std::string green(const std::string & s) const { return paint("32", s); }
    std::string yellow(const std::string & s) const { return paint("33", s); }
    std::string red(const std::string & s) const { return paint("31", s); }
    std::string cyan(const std::string & s) const { return paint("36", s); }
    std::string magenta(const std::string & s) const { return paint("35", s); }

    // Prints above the prompt and draws the prompt again.
    void print(const std::string & raw) {
        std::lock_guard<std::recursive_mutex> lk(ui_mu_);
        const std::string text = links_ ? term::linkify(raw, repo_, shell_cwd_) : raw;
        if (!tty_) {
            out(text + "\n");
            return;
        }
        out(clear_area() + text + "\n");
        draw();
    }

    // Moves to the top of the lines above the prompt and clears from there to the end of the screen. Scrollback
    // output then goes where they were, and draw() puts them back below it.
    std::string clear_area() {
        std::lock_guard<std::recursive_mutex> lk(ui_mu_);
        std::string s = "\r";
        if (area_drawn_ > 0) s += "\x1b[" + std::to_string(area_drawn_) + "A";
        area_drawn_ = 0;
        return s + "\x1b[J";
    }

    // The window title. It starts with "llm tui" (the screen tools know the TUI's own window by it); "?" marks a
    // question that waits.
    void title(const std::string & state) {
        if (!tty_) return;
        bool asking = false;
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            asking = awaiting_;
        }
        std::lock_guard<std::recursive_mutex> lk(ui_mu_);
        last_title_ = state;
        out(tui_status::title_seq("llm tui \xC2\xB7 " + std::string(asking ? "? " : "") + folder_name(repo_) +
                                  (state.empty() ? "" : " \xC2\xB7 " + state)));
    }

    void retitle() {
        std::string s;
        {
            std::lock_guard<std::recursive_mutex> lk(ui_mu_);
            s = last_title_;
        }
        title(s);
    }

    std::string prefix() {
        std::lock_guard<std::mutex> lk(q_mu_);
        const std::string q = queue_.empty() ? "" : "|Q:" + std::to_string(queue_.size());
        const std::string inf = endless_ ? "|\xE2\x88\x9E" : "";
        if (busy_) {
            const std::string spin = SPINNER[spin_ % std::size(SPINNER)];
            return spin + " [" + inf.substr(inf.empty() ? 0 : 1) + (inf.empty() ? "" : "|") + "t" +
                   std::to_string(turns_) + "/" + std::to_string(budget_) + "|E:" +
                   std::string(1, char(std::toupper((unsigned char)active_effort_[0]))) + q + "|" +
                   (gen_.empty() ? active_model_ : gen_) + "|" + clock(now_s() - busy_t0_) + " " + action_ +
                   "] > ";
        }
        const std::string cwd = cwd_label();
        return "[" + folder_name(repo_) + "|" + pipeline::short_model(be_.model) +
               (be_.light ? "+" + pipeline::short_model(be_.light_model) : "") + "|E:" + effort_mode_ + inf + q +
               (session_.empty() ? "" : "|S") +
               (cwd.empty() ? "" : "|" + cwd) + "] > ";
    }

    // Redraws the prompt line: the prefix, the text around the cursor that fits, then the dimmed hint.
    void draw() {
        std::lock_guard<std::recursive_mutex> lk(ui_mu_);
        if (!tty_ || !ed_) return;
        const int cols = std::max(20, term::size().first);
        drawn_cols_ = cols;
        std::string area = clear_area();
        const std::vector<std::string> lines = area_lines(cols);
        for (const auto & l : lines) area += l + "\r\n";
        area_drawn_ = int(lines.size());
        std::u32string pre = to_u32(prefix());
        if (term::width(pre) > cols * 2 / 3) {  // a long action text must leave room to type
            while (!pre.empty() && term::width(pre) > cols * 2 / 3 - 4) pre.pop_back();
            pre += U"…] > ";
        }
        const std::u32string text = to_u32(ed_->text());
        const size_t cur = std::min(ed_->cursor(), text.size());
        auto visible = [](std::u32string s) {
            for (auto & c : s)
                if (c == '\n') c = U'↵';  // a line break shows as one character
            return s;
        };
        std::u32string before = visible(text.substr(0, cur)), after = visible(text.substr(cur));
        std::u32string ghost = to_u32(ed_->ghost());
        const int room = cols - 1 - term::width(pre);
        bool cut_left = false;
        while (!before.empty() && term::width(before) > room - 8) {
            before.erase(0, 1);
            cut_left = true;
        }
        if (cut_left) before.insert(0, U"…");
        int left = room - term::width(before);
        while (!after.empty() && term::width(after) > left) after.pop_back();
        left -= term::width(after);
        while (!ghost.empty() && term::width(ghost) > left) ghost.pop_back();
        std::string s = area + "\x1b[2K" + to_utf8(pre) + to_utf8(before) + to_utf8(after);
        if (!ghost.empty()) s += "\x1b[2m" + to_utf8(ghost) + "\x1b[0m";
        const int back = term::width(after) + term::width(ghost);
        if (back > 0) s += "\x1b[" + std::to_string(back) + "D";
        // Synchronized output (CSI ?2026): the cleared lines and the new ones show at once, without a flicker.
        // Terminals without it ignore the mode.
        out(lines.empty() ? s : "\x1b[?2026h" + s + "\x1b[?2026l");
    }

    // Cut to one column less than the terminal: a line that wraps would move the prompt and break clear_area().
    static std::string fit(const std::string & s, int cols) {
        std::u32string u = to_u32(s);
        if (term::width(u) <= cols - 1) return s;
        while (!u.empty() && term::width(u) > cols - 2) u.pop_back();
        return to_utf8(u) + "\xE2\x80\xA6";
    }

    // The lines above the prompt: the plan band, the time line, and while a question waits the attention line and the
    // options, one per line, so that a click on one answers. ui_mu_ held (it sets the option rows).
    std::vector<std::string> area_lines(int cols) {
        std::vector<std::string> lines;
        area_opts_at_ = area_opts_n_ = picker_at_ = picker_n_ = 0;
        if (cols < AREA_MIN_COLS) return lines;
        std::vector<tui_status::plan_item> items;
        std::vector<std::string> opts;
        std::string time, attention;
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            items = plan_items_locked();
            if (busy_) time = time_text_locked();
            if (awaiting_) {
                opts = question_opts_;
                attention = "? 1 question waiting (since " + clock(now_s() - awaiting_t0_) + ") \xC2\xB7 " +
                            (mouse_ok_ && !opts.empty() ? "click an option, type its number or the answer, or /answer"
                                                        : "type the answer, or /answer");
            }
        }
        if (items.size() >= 2) lines.push_back(dim(fit(" " + tui_status::plan_band(items, cols - 2), cols)));
        if (!time.empty()) lines.push_back(dim(fit(" " + time, cols)));
        if (!attention.empty()) lines.push_back(yellow(fit(" " + attention, cols)));
        // At most the screen less the prompt line, the hint line and the lines above: the rest stays in the scrollback.
        const int hint_rows = hints_ ? 1 : 0;
        const size_t room = size_t(std::max(0, term::size().second - 1 - hint_rows - int(lines.size())));
        const size_t shown = std::min({opts.size(), room, OPTIONS_SHOWN_MAX});
        if (shown > 0) {
            area_opts_at_ = int(lines.size());
            area_opts_n_ = int(shown);
            for (size_t i = 0; i < shown; ++i)
                lines.push_back(cyan(fit("   [" + std::to_string(i + 1) + "] " + opts[i], cols)));
        }
        // The session list (after /sessions), while no question waits: each row ends with its buttons at fixed columns,
        // so that a click is found by its column.
        const size_t prow = size_t(std::max(0, term::size().second - 2 - hint_rows - int(lines.size())));
        if (area_opts_n_ == 0 && !picker_.empty() && prow > 0) {
            lines.push_back(yellow(fit(" Sessions: click [join] to continue one, [delete] to remove it; Esc closes "
                                       "this list", cols)));
            const int text_w = cols - 1 - (2 + JOIN_W + 2 + DELETE_W);
            join_col_ = text_w + 3;
            delete_col_ = join_col_ + JOIN_W + 2;
            picker_at_ = int(lines.size());
            picker_n_ = int(std::min(picker_.size(), prow));
            for (int i = 0; i < picker_n_; ++i) {
                const pick_row & r = picker_[size_t(i)];
                const std::string text = pad(" " + r.text, text_w);
                lines.push_back(r.current ? dim(text + "  (active)")
                                          : text + "  " + cyan("[join]") + "  " + red("[delete]"));
            }
        }
        // Last, right above the prompt: the keys that work now.
        if (hints_) {
            const auto state = !opts.empty() || !attention.empty() ? tui_status::ui_state::question
                               : picker_n_ > 0                     ? tui_status::ui_state::sessions
                               : busy_ || aux_running_ > 0         ? tui_status::ui_state::busy
                                                                   : tui_status::ui_state::idle;
            lines.push_back(dim(fit(" " + tui_status::hint_text(state, endless_), cols)));
        }
        return lines;
    }

    // Exactly w columns: cut with an ellipsis, or filled with spaces.
    static std::string pad(const std::string & s, int w) {
        std::u32string u = to_u32(s);
        if (term::width(u) > w) {
            while (!u.empty() && term::width(u) > w - 1) u.pop_back();
            u += U'…';
        }
        return to_utf8(u) + std::string(size_t(std::max(0, w - term::width(u))), ' ');
    }

    // The steps of this batch: finished ones, the running one, then the queue. q_mu_ held.
    std::vector<tui_status::plan_item> plan_items_locked() const {
        std::vector<tui_status::plan_item> items = plan_done_;
        if (busy_ && !stage_.empty()) items.push_back({stage_, tui_status::mark::running});
        for (const auto & s : queue_) items.push_back({s.title, tui_status::mark::waiting});
        return items;
    }

    // The running step's time line, or "" without history and without enough turns for the budget bound. A
    // continuation shows only the bound: its history is that of whole steps. q_mu_ held.
    std::string time_text_locked() const {
        const bool cont = starts(stage_, pipeline::CONTINUE_PREFIX);
        const std::string kind = tui_status::kind_of(cont ? stage_.substr(std::string(pipeline::CONTINUE_PREFIX).size()) : stage_);
        if (kind.empty()) return "";
        static const std::vector<tui_status::sample> none;
        const auto it = hist_.find(kind);
        const auto & hist = cont || it == hist_.end() ? none : it->second;
        const double elapsed = now_s() - busy_t0_;
        const auto e = tui_status::estimate_for(hist, elapsed / 60, budget_ - turns_, turn_minutes_);
        if (e.runs == 0 && e.upper < 0) return "";
        double lo = -1, hi = -1;
        if (e.runs > 0 && starts(kind, "stage")) {
            lo = std::max(0.0, e.p25 - elapsed / 60);
            hi = std::max(0.0, e.p75 - elapsed / 60);
            for (const auto & s : queue_) {
                const std::string k = tui_status::kind_of(s.title);
                if (!starts(k, "stage")) continue;
                const auto h = hist_.find(k);
                if (h == hist_.end() || h->second.empty()) {
                    lo = hi = -1;
                    break;
                }
                const auto q = tui_status::estimate_for(h->second, 0, -1, {});
                lo += q.p25;
                hi += q.p75;
            }
        }
        return tui_status::time_line(kind, elapsed, e, lo, hi);
    }

    // ------------------------------------------------------------------ notifications, progress, recap

    // Out of focus: BEL and a desktop notification. LLM_NOTIFY_CMD: the event as JSON, in focus too (for a phone).
    void notify(const std::string & event, const std::string & text) {
        if (!notify_) return;
        if (!focused_) {
            std::lock_guard<std::recursive_mutex> lk(ui_mu_);
            out("\x07" + tui_status::notify_seq("llm " + folder_name(repo_), text, osc777_));
        }
        if (!notify_cmd_.empty()) {
            std::vector<std::string> argv = split_args(notify_cmd_);
            if (!argv.empty()) {
                argv.push_back(tui_status::event_json(event, to_s(repo_), text));
                const long pid = proc::spawn(argv, repo_, dirs::state() / "notify.log");
                std::lock_guard<std::mutex> lk(q_mu_);
                if (pid > 0) notify_pids_.push_back(pid);
            }
        }
        send_progress(true);
    }

    // Ended notify commands are let go (on POSIX this also reaps them).
    void reap_notify() {
        std::lock_guard<std::mutex> lk(q_mu_);
        std::erase_if(notify_pids_, [](long pid) { return !proc::alive(pid); });
    }

    // Taskbar progress: paused while a question waits, the percent of stages done in a pipeline, indeterminate while
    // working, error after a failure, none when idle. Sent on a change, and again every PROGRESS_EVERY_S unless idle.
    void send_progress(bool force = false) {
        if (!notify_) return;
        int state = 0, pct = 0;
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            if (awaiting_) {
                state = 4;
            } else if (busy_) {
                const int p = tui_status::pipeline_percent(plan_items_locked());
                state = p >= 0 ? 1 : 3;
                pct = std::max(p, 0);
            } else if (error_) {
                state = 2;
                pct = 100;
            }
        }
        const double t = now_s();
        std::lock_guard<std::recursive_mutex> lk(ui_mu_);
        const bool changed = state != progress_state_ || pct != progress_pct_;
        if (!force && !changed && (state == 0 || t - progress_t_ < PROGRESS_EVERY_S)) return;
        progress_state_ = state;
        progress_pct_ = pct;
        progress_t_ = t;
        out(tui_status::progress_seq(state, pct));
    }

    void record_event(char kind, const std::string & text) {
        std::lock_guard<std::mutex> lk(q_mu_);
        events_.push_back({now_s(), kind, text});
        if (events_.size() > EVENTS_KEEP) events_.erase(events_.begin());
    }

    void show_checkpoint(const std::string & m) {
        if (m.empty()) return;
        print(dim("  " + m));
        if (starts(m, "[git checkpoint committed")) record_event('c', m);
    }

    // UI thread: a focus change from the terminal. Back after RECAP_AFTER_S or more: a recap of what happened.
    void focus(bool in) {
        const double t = now_s();
        if (!in) {
            if (focused_) away_since_ = t;
            focused_ = false;
            return;
        }
        const bool was_away = !focused_;
        focused_ = true;
        if (was_away && t - away_since_ >= RECAP_AFTER_S) recap(away_since_);
    }

    // Built from what the TUI recorded, not by the model: a model-written recap would cost minutes.
    void recap(double since) {
        tui_status::recap_input r;
        r.away_s = now_s() - since;
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            for (const auto & e : events_) {
                if (e.t < since) continue;
                if (e.kind == 'd') r.done.push_back(e.text);
                else if (e.kind == 'c') ++r.commits;
                else if (e.kind == 'f') r.failures.push_back(e.text);
            }
            r.questions = awaiting_ ? 1 : 0;
            if (busy_) {
                const std::string tl = time_text_locked();
                r.now = stage_ + " \xC2\xB7 " + (tl.empty() ? clock(now_s() - busy_t0_) + " so far" : tl);
            }
        }
        const auto lines = tui_status::recap_lines(r);
        for (size_t i = 0; i < lines.size(); ++i) print(i == 0 ? cyan(lines[i]) : dim(lines[i]));
    }

    // Worker thread, queue empty: the batch is over. Its plan band goes, and the user hears about it.
    void end_batch() {
        std::vector<tui_status::plan_item> done;
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            if (batch_idle_) return;
            batch_idle_ = true;
            done.swap(plan_done_);
        }
        draw();
        if (done.empty()) return;
        const auto failed = std::count_if(done.begin(), done.end(),
                                          [](const auto & it) { return it.state == tui_status::mark::failed; });
        const bool pipe = tui_status::pipeline_percent(done) >= 0;
        notify("done", std::string(pipe ? "the pipeline is done: " : "the queue is done: ") + std::to_string(done.size()) +
                           (done.size() == 1 ? " step" : " steps") +
                           (failed ? ", " + std::to_string(failed) + " failed" : std::string()));
    }

    void show(const std::vector<std::string> & cands) {
        std::string line;
        for (size_t i = 0; i < cands.size() && i < 24; ++i) line += (i ? "  " : "") + cands[i];
        if (cands.size() > 24) line += "  (" + std::to_string(cands.size() - 24) + " more)";
        out(clear_area() + line + "\n");
    }

    void banner() {
        title("idle");
        print(cyan("llm tui") + "  " + folder_name(repo_) + dim("  = " + to_s(repo_)) + "  model " +
              (be_.model.empty() ? "(none)" : be_.model) +
              (be_.light ? dim(" + " + be_.light_model + " (operate tasks, questions, small changes)") : std::string()) + "  " +
              (vulkan_ ? "Vulkan/shader" : "C++/console") + " repo");
        print(dim("effort " + effort_mode_ + " | endless " + (endless_ ? "on" : "off") + " | questions " +
                  (ask_mode_ ? "on" : "off (/auto)") + " | max turns " + std::to_string(opt_.max_turns)));
        print(dim("Keys      Tab completes /cmd, @file, paths (Tab again cycles) | Alt+Enter or \\ new line | "
                  "Up/Down history | Ctrl+Q leave"));
        print(dim("Tasks     type a task | /pipeline <goal> | /endless | /steer <msg> | /interrupt <msg> | /abort | "
                  "/tasks | /drop N | /clear | /auto | /answer <text>"));
        print(dim("Files     @part<Tab> attach a file | !cmd run a command here | /ls [dir] | /cd <dir> | /find <name>"));
        print(dim("Checks    /verify | /shader | /probe <exe> [stdin] | /render <exe> [question] | /shot <title> "
                  "[question] | /map | /slice <file> <sym> | /contract"));
        print(dim("Web       /web <query> | /lib <package> | /fetch <url> [focus]"));
        print(dim("Vault     " + (vault_.empty() ? "none (" + vault_error_ + ")"
                                                 : to_s(vault_) + " | notes after each task " + (vault_on_ ? "on" : "off") +
                                                       " | /vault [sync|search|read|on|off]")));
        print(dim("Sessions  /status | /effort <auto|low|medium|high> | /new | /compact | /sessions | /resume N | "
                  "/continue | /forget | /repo <name|N|path> | /repos | /quit"));
    }

    // ------------------------------------------------------------------ queue

    void enqueue(const std::string & t, const std::string & task, bool front = false) {
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            if (front) queue_.push_front({t, task});
            else queue_.push_back({t, task});
        }
        save_resume();
        wake_.notify_all();
        draw();
    }

    // ------------------------------------------------------------------ unfinished work across TUI runs
    // The running task and the queue are in a file per repository from the moment they change. A TUI that ends during
    // a task (the console closed, /quit, a crash) leaves them there; the next TUI lists them, and /continue (or
    // `llm tui --continue`) goes on with them. Work from that file that waits for /continue stays in it.

    void save_resume() {
        std::vector<tui_status::saved_task> all;
        fs::path repo;
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            all = saved_;
            if (running_saved_) all.push_back(*running_saved_);
            for (const auto & s : queue_) {
                tui_status::saved_task t;
                t.title = s.title;
                t.task = s.task;
                all.push_back(std::move(t));
            }
            repo = repo_;
        }
        bool foreign = false;
        long owner = 0;
        {
            std::lock_guard<std::mutex> lk(resume_mu_);
            const fs::path file = tui_status::resume_file(repo);
            owner = tui_status::saved_owner(file);
            foreign = other_tui(owner);
            if (!foreign) tui_status::write_saved(file, all, proc::self_pid());
        }
        if (foreign && !resume_foreign_warned_.exchange(true)) print(yellow(foreign_text(owner)));
    }

    // True when pid is another running llm TUI: the file of unfinished work is that TUI's, not this one's. The program
    // name check keeps a process id that an unrelated program got after a reboot from hiding real saved work.
    static bool other_tui(long pid) {
        return pid > 0 && pid != proc::self_pid() && proc::alive(pid) &&
               proc::exe_name(pid) == proc::exe_name(proc::self_pid());
    }

    static std::string foreign_text(long pid) {
        return "Another llm tui (process " + std::to_string(pid) +
               ") works in this repository: its queue stays with it, and the work of this TUI is not saved for "
               "/continue. Two TUIs in one repository build and test the same tree at the same time.";
    }

    // Reads what the last TUI in this repository left, and lists it.
    void load_saved_work() {
        double at = 0;
        const fs::path file = tui_status::resume_file(repo_);
        if (const long owner = tui_status::saved_owner(file); other_tui(owner)) {
            {
                std::lock_guard<std::mutex> lk(q_mu_);
                saved_.clear();
            }
            resume_foreign_warned_ = true;
            print(yellow(foreign_text(owner)));
            return;
        }
        auto tasks = tui_status::load_saved(file, &at);
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            saved_ = tasks;
        }
        if (tasks.empty()) return;
        const double now = double(std::chrono::duration_cast<std::chrono::seconds>(
                                      std::chrono::system_clock::now().time_since_epoch()).count());
        print(yellow("Unfinished work from the last TUI here" + (at > 0 ? " (" + ago(now - at) + ")" : std::string()) +
                     ":"));
        for (const auto & t : tasks)
            print("  - " + t.title + ": " + first_line(t.task, 70) +
                  dim(t.interrupted ? "  (stopped after " + std::to_string(t.turns) + " of " + std::to_string(t.budget) +
                                          " turns)"
                                    : "  (queued)"));
        print(dim("/continue goes on with it; /forget drops it. New tasks run first if you type them now."));
    }

    static std::string ago(double s) {
        if (s < 120) return "just now";
        if (s < 7200) return std::to_string(long(s / 60)) + " min ago";
        if (s < 2 * 86400) return std::to_string(long(s / 3600)) + " h ago";
        return std::to_string(long(s / 86400)) + " days ago";
    }

    // Queues the saved work: an interrupted task as a continuation in its own conversation, a queued one as it was.
    void continue_saved() {
        std::vector<tui_status::saved_task> tasks;
        bool nothing = false, waits = false;
        {
            // No print() under q_mu_: in a terminal it draws the prompt, which locks q_mu_ again.
            std::lock_guard<std::mutex> lk(q_mu_);
            nothing = saved_.empty();
            // The continuation settings and the conversation belong to the worker: change them only while it waits.
            waits = !nothing && (busy_ || !queue_.empty());
            if (!nothing && !waits) tasks.swap(saved_);
        }
        if (nothing) {
            print("Nothing to continue.");
            return;
        }
        if (waits) {
            print(yellow("A task runs or waits: /continue when the queue is empty, or /abort and /clear first."));
            return;
        }
        bool main_loaded = false, light_loaded = false;
        std::vector<stage> add;
        for (const auto & t : tasks) {
            if (!t.interrupted) {
                add.push_back({t.title, t.task});
                continue;
            }
            // The stopped step's changes go into a WIP commit, as for a stage that ran out of turns: the continued
            // step then starts on a clean tree, and its own checkpoint can commit.
            if (t.clean_start && pipeline::is_git(repo_) && !pipeline::tree_clean(repo_))
                show_checkpoint(pipeline::checkpoint(repo_, "WIP (interrupted) " + t.title, true));
            const std::string ct =
                starts(t.title, pipeline::CONTINUE_PREFIX) ? t.title : (pipeline::CONTINUE_PREFIX + t.title).substr(0, 120);
            const bool light = t.light && bool(be_.light);  // the helper may be gone since
            extension_[ct] = {tui_status::continue_turns(t), t.effort.empty() ? std::string("medium") : t.effort};
            if (light) light_tasks_.insert(ct);
            bool & loaded = light ? light_loaded : main_loaded;
            if (!loaded && !t.transcript.empty()) {
                size_t n = 0;
                const fs::path tr = fs::path(std::u8string(t.transcript.begin(), t.transcript.end()));
                std::string conv = tui_status::load_conversation(tr, &n);
                if (n > 0) {
                    std::lock_guard<std::recursive_mutex> lk(mem_mu_);
                    (light ? light_session_ : session_) = std::move(conv);
                    (light ? light_transcript_ : transcript_) = tr;
                    loaded = true;
                    show_history(tr, t.title);
                    print(dim("  conversation of " + t.title + ": " + std::to_string(n) + " messages"));
                }
            }
            add.push_back({ct, tui_status::continue_text(t)});
        }
        for (const auto & s : add) enqueue(s.title, s.task);
        print(green("\xE2\x9C\x93 Continuing " + std::to_string(add.size()) + (add.size() == 1 ? " task" : " tasks") +
                    " from the last TUI"));
    }

    // The chat of a transcript, before its conversation goes on: the tasks, the worker's words, its tool calls and the
    // first line of each result, as a live turn shows them. Long texts show their first lines.
    void show_history(const fs::path & transcript, const std::string & what) {
        constexpr size_t USER_LINES = 6, TEXT_LINES = 12;
        size_t skipped = 0;
        const auto items = tui_status::history_items(transcript, tui_status::HISTORY_ITEMS_MAX, &skipped);
        if (items.empty()) return;
        const std::string rule = "\xE2\x94\x80\xE2\x94\x80 ";
        print(dim(rule + "history of " + what +
                  (skipped ? " (" + std::to_string(skipped) + " earlier items not shown)" : std::string()) + " " +
                  "\xE2\x94\x80\xE2\x94\x80"));
        const auto block = [this](const std::string & text, size_t max, const std::string & first_prefix,
                                  const std::string & prefix) {
            const auto ls = lines_of(text);
            for (size_t i = 0; i < ls.size() && i < max; ++i) print((i == 0 ? first_prefix : prefix) + ls[i]);
            if (ls.size() > max) print(dim(prefix + "(+" + std::to_string(ls.size() - max) + " lines)"));
        };
        for (const auto & it : items) {
            switch (it.kind) {
            case tui_status::history_item::user:
                block(it.text, USER_LINES, green("> "), "  ");
                break;
            case tui_status::history_item::assistant:
                block(it.text, TEXT_LINES, "", "");
                break;
            case tui_status::history_item::call:
                print(cyan("\xE2\x97\x8F ") + describe(it.tool, it.text));
                break;
            case tui_status::history_item::result: {
                const size_t n = lines_of(it.text).size();
                const std::string l =
                    first_line(it.text, 150) + (n > 1 ? dim(" (+" + std::to_string(n - 1) + " lines)") : "");
                print(it.ok ? dim("  \xE2\x94\x94 " + l) : yellow("  \xE2\x94\x94 \xE2\x9C\x97 " + l));
                break;
            }
            }
        }
        print(dim(rule + "end of history " + "\xE2\x94\x80\xE2\x94\x80"));
    }

    void forget_saved() {
        size_t n = 0;
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            n = saved_.size();
            saved_.clear();
        }
        save_resume();
        print(n ? "Dropped " + std::to_string(n) + " saved " + (n == 1 ? "task." : "tasks.") : "Nothing saved to drop.");
    }

    // The worker thread: runs queued tasks one at a time; in endless mode the next phase when the queue is empty.
    void worker_loop() {
        while (!quit_) {
            std::optional<stage> item;
            {
                std::unique_lock<std::mutex> lk(q_mu_);
                if (!queue_.empty()) {
                    item = queue_.front();
                    queue_.pop_front();
                    busy_ = true;  // in the same lock: the queue is never seen empty while a task is between the two
                    stage_ = item->title;
                    batch_idle_ = false;
                }
            }
            const auto & phases = pipeline::endless_phases(vulkan_);
            if (!item && endless_) {
                if (noop_streak_ >= int(phases.size())) {
                    // A full sweep changed nothing; sweeping again finds nothing new either. Sleep until a task comes
                    // or the source files change.
                    if (clean_sweep_hash_.empty()) {
                        end_batch();
                        pipeline::cleanup_scratch(repo_);
                        clean_sweep_hash_ = repo::source_hash(repo_);
                        title("idle (clean)");
                        print(dim("[endless] A full sweep changed nothing. Waiting until you add a task or the code "
                                  "changes (/endless to turn off)."));
                    }
                    bool queued = false;
                    {
                        std::unique_lock<std::mutex> lk(q_mu_);
                        wake_.wait_for(lk, std::chrono::seconds(60), [this] { return quit_ || !queue_.empty() || !endless_; });
                        queued = !queue_.empty();
                    }
                    if (quit_ || !endless_) continue;
                    if (!queued && repo::source_hash(repo_) == clean_sweep_hash_) continue;
                    clean_sweep_hash_.clear();
                    noop_streak_ = 0;
                    if (!queued) print(dim("[endless] The source changed: a new sweep starts."));
                    continue;
                }
                std::lock_guard<std::recursive_mutex> lk(mem_mu_);
                item = phases[size_t(mem_.endless_phase) % phases.size()];
                ++mem_.endless_phase;
                busy_ = true;
                std::lock_guard<std::mutex> q(q_mu_);
                stage_ = item->title;
                batch_idle_ = false;
            }
            if (!item) {
                end_batch();
                idle_.notify_all();
                std::unique_lock<std::mutex> lk(q_mu_);
                wake_.wait_for(lk, std::chrono::milliseconds(500), [this] { return quit_ || !queue_.empty() || endless_; });
                continue;
            }
            run_task(item->title, item->task);
            idle_.notify_all();
        }
        idle_.notify_all();
    }

    // The verify result of the tree as it is now, when known.
    std::optional<bool> verify_known() {
        const auto it = verify_known_.find(repo::source_hash(repo_));
        if (it != verify_known_.end()) return it->second;
        if (pipeline::stamp_fresh(repo_)) return true;
        return std::nullopt;
    }

    pipeline::verify_result verify(const std::string & label) {
        set_action("verifying...");
        pipeline::verify_result v;
        if (!pipeline::stamp_fresh(repo_)) print(dim("[harness] running verify on " + label + "..."));
        v = pipeline::verify_gate(be_.self, repo_, abort_);
        if (v.ran && !v.stopped) {
            verify_known_[repo::source_hash(repo_)] = v.ok;
            print(v.ok ? green("[harness] verify PASS") : yellow("[harness] verify FAIL"));
        } else if (v.stopped) {
            print(yellow("[harness] verify stopped"));
        }
        return v;
    }

    void contract_gate(const std::string & t) {
        const check::contract_run res = check::run_contract(repo_, &abort_, [this](const check::criterion & c) {
            set_action("checked " + c.id);
        });
        if (!res.present) return;
        std::vector<check::criterion> failed;
        size_t claimed = 0;
        for (const auto & c : res.criteria)
            if (!c.passed) {
                failed.push_back(c);
                claimed += c.claimed;
            }
        if (failed.empty()) {
            print(green("\xE2\x9C\x93 Contract gate: all " + std::to_string(res.criteria.size()) +
                        " criteria pass (run by the harness)"));
            return;
        }
        std::string ids;
        for (size_t i = 0; i < failed.size() && i < 6; ++i)
            ids += (i ? ", " : "") + failed[i].id + ": " + failed[i].description.substr(0, 45);
        print(yellow("\xE2\x9A\xA0 Contract gate: " + std::to_string(failed.size()) + " of " +
                     std::to_string(res.criteria.size()) + " criteria fail when the harness runs them" +
                     (claimed ? " (" + std::to_string(claimed) + " were marked passed by the worker)" : "") + ": " + ids));
        mem_.blocked.push_back("Contract criteria failing: " + ids);
        int & tries = retries_["contract"];
        const bool any_cmd = std::any_of(failed.begin(), failed.end(), [](const auto & c) { return !trim(c.command).empty(); });
        if (tries < pipeline::CONTRACT_FIX_TRIES && any_cmd) {
            ++tries;
            enqueue(pipeline::contract_fix_title(t), pipeline::contract_fix_task(failed), true);
        }
    }

    // A pipeline stage that used all its turns keeps its work in a WIP commit, so that the next stage starts clean and
    // gets its own checkpoint. After the last stage the contract gate still runs: the criteria judge the result, not
    // whether the worker said it was done.
    void keep_unfinished_stage(const std::string & t, bool started_clean, bool changed, std::optional<bool> baseline,
                               bool is_fix) {
        if (changed) {
            const auto v = verify("the tree this unfinished stage left");
            if (v.stopped) return;
            if (!v.ok && (baseline != false || is_fix)) {
                show_checkpoint(pipeline::checkpoint(repo_, "WIP (verify failed) " + t, started_clean));
                print(v.tail);
                if (!is_fix && retries_[t] <= 2)
                    enqueue(("Fix verify after " + t).substr(0, 120),
                            "The harness ran `llm verify` after your last step and it FAILED. Fix the cause, then run "
                            "`llm verify .` until it passes.\n\n" + v.tail, true);
                return;
            }
        }
        show_checkpoint(pipeline::checkpoint(repo_, "WIP (out of turns) " + t, started_clean));
        if (pipeline::is_final_stage(t)) {
            contract_gate(t);
            pipeline::cleanup_scratch(repo_);
        }
    }

    // Runs on the worker thread: shows the question and waits for the user's answer. Empty when the step stops.
    std::string ask_user(const std::string & q, const std::vector<std::string> & opts) {
        const std::string bar(72, '-');
        print("\n" + yellow("+- Question from the worker (type the answer, or /auto to let it decide)"));
        print(yellow("| ") + q);
        for (size_t i = 0; i < opts.size(); ++i) print(yellow("|   ") + cyan("[" + std::to_string(i + 1) + "] " + opts[i]));
        print(yellow("+" + bar));
        std::string ans;
        bool waited = false;
        {
            std::unique_lock<std::mutex> lk(q_mu_);
            if (!early_answers_.empty()) {
                ans = early_answers_.front();
                early_answers_.pop_front();
            } else {
                awaiting_ = true;
                awaiting_t0_ = now_s();
                question_opts_ = opts;
                action_ = "waiting for your answer";
                lk.unlock();
                retitle();
                notify("question", "a question waits: " + first_line(q, 100));
                draw();
                lk.lock();
                // Polled: /abort and /quit set their flags without this lock.
                while (!(answered_ || abort_ || quit_)) answer_cv_.wait_for(lk, std::chrono::milliseconds(250));
                ans = answered_ ? answer_ : std::string();
                awaiting_ = answered_ = false;
                question_opts_.clear();
                answer_.clear();
                action_ = "thinking";
                waited = true;
            }
        }
        if (waited) {
            retitle();
            send_progress();
            draw();
            if (ans.empty()) return "";
        }
        std::string low = ans;
        for (auto & c : low) c = char(std::tolower((unsigned char)c));
        if (low == "/auto" || low == "auto") {
            {
                std::lock_guard<std::mutex> lk(q_mu_);
                ask_mode_ = false;
            }
            print(green("Questions off: the worker decides by itself."));
            return "Proceed on your own, with your best engineering judgment.";
        }
        if (!ans.empty() && std::all_of(ans.begin(), ans.end(), [](char c) { return std::isdigit((unsigned char)c); })) {
            const size_t n = size_t(std::stoul(ans.substr(0, 6)));
            if (n >= 1 && n <= opts.size()) ans = opts[n - 1];
        }
        print(dim("  answer: " + ans));
        return ans;
    }

    // A typed line while the worker waits for an answer: true when the line was the answer.
    bool take_answer(const std::string & raw) {
        if (starts(raw, "!") || (starts(raw, "/") && raw != "/auto")) return false;  // commands still work
        std::lock_guard<std::mutex> lk(q_mu_);
        if (!awaiting_ || answered_) return false;
        answer_ = raw;
        answered_ = true;
        answer_cv_.notify_all();
        return true;
    }

    void set_action(const std::string & a) {
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            action_ = a;
        }
        draw();
    }

    // A task that the user typed is the goal from now on. The memory checkpoint names the goal, and a fresh session
    // that reads an old goal there works on the old goal. A new goal starts with empty lists: a "blocked" line of the
    // old goal would tell the model to skip a step of the new one. Not while a pipeline has stages in the queue, and
    // not for a question or an operate task. mem_mu_ held.
    void adopt_goal(const std::string & t, const std::string & raw) {
        // A typed task names its goal in its text; a task with its own title (--task-file, --cards) by its title, and
        // all cards of a pack share 1 goal, so that the steps done stay listed from card to card.
        const bool typed = starts(t, "User Task #");
        const bool named = !typed && !starts(t, "Stage ") && !starts(t, "Endless [") && !starts(t, "Fix ") &&
                           !starts(t, pipeline::CONTINUE_PREFIX) && !starts(t, "Resumed Session Task") &&
                           !starts(t, "Worker Task: ");
        if (!(typed || named) || pipeline::is_operate_task(raw) || pipeline::is_question(raw)) return;
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            for (const auto & s : queue_)
                if (pipeline::is_pipeline_stage(s.title)) return;
        }
        const std::string pack = pipeline::pack_goal(t);
        const std::string goal = typed ? first_line(head_bytes(raw, 300), 300) : !pack.empty() ? pack : t;
        if (goal.empty() || goal == mem_.goal) return;
        new_goal(goal);
    }

    void new_goal(const std::string & goal) {
        mem_.goal = goal;
        mem_.goal_base = pipeline::head(repo_);
        mem_.completed.clear();
        mem_.blocked.clear();
        mem_.last_handoff.clear();
    }

    // The last handoff note: into the memory checkpoint for a fresh session, and for the supervisor's next try of the
    // same item (LLM_HANDOFF_FILE) when the item's work is rolled back.
    void keep_handoff(const std::string & note) {
        {
            std::lock_guard<std::recursive_mutex> lk(mem_mu_);
            mem_.last_handoff = note;
        }
        if (const char * f = std::getenv("LLM_HANDOFF_FILE"); f && *f) {
            const std::string name(f);
            std::ofstream o(fs::path(std::u8string(name.begin(), name.end())), std::ios::binary | std::ios::trunc);
            o << note;
        }
    }

    // "TASK: <title> | check: <command>" lines of a worker's report: new tasks in the queue, at most 3 per report and
    // 20 per TUI. Under the supervisor they go to the backlog instead (the supervisor reads them).
    void queue_worker_tasks(const std::string & from, const std::string & report) {
        if (const char * run = std::getenv("LLM_RUN_ID"); run && *run) return;
        int added = 0;
        for (const auto & l : lines_of(report)) {
            const std::string line = trim(l);
            if (!starts(line, "TASK:") || added >= WORKER_TASKS_PER_REPORT || worker_tasks_ >= WORKER_TASKS_MAX) continue;
            std::string what = trim(line.substr(5));
            std::string check;
            if (const size_t at = what.find("| check:"); at != std::string::npos) {
                check = trim(what.substr(at + 8));
                what = trim(what.substr(0, at));
            }
            if (what.empty()) continue;
            std::string task = what + "\n\n(The worker added this task while it did " + from + ".)";
            if (!check.empty()) task += "\nThe task is done when this command passes: " + check;
            enqueue(("Worker Task: " + what).substr(0, 120), task);
            print(cyan("+ the worker added a task: " + what));
            ++added;
            ++worker_tasks_;
        }
    }

    // A fresh session for the next task: when the context grew past its budget, or always (an independent QA stage).
    void rotate_session(const std::string & next, bool force) {
        if (session_.empty() || (!force && session_.size() <= SESSION_CHARS_MAX)) return;
        print(yellow(std::string("[") + (force ? "independent session" : "context budget") +
                     ": writing the .llm-memory.md checkpoint and starting a fresh session]"));
        pipeline::write_checkpoint(repo_, mem_, next);
        session_.clear();
        transcript_.clear();
    }

    // The first message's context: a repository map focused on the goal and task, and the memory checkpoint.
    std::string context_for(const std::string & t, const std::string & task) {
        set_action("indexing the workspace...");
        const bool templated = starts(t, "Stage ") || starts(t, "Endless [");
        const std::string focus = templated ? mem_.goal : mem_.goal + "\n" + task;
        // A documentation task gets the Markdown files first and a shorter code map: the same number of characters.
        const std::string docs = pipeline::is_docs_task(focus) ? repo::docs_map(repo_, 2400) : std::string();
        std::string ctx = repo::map(repo_, docs.empty() ? 3600 : 1200, focus);
        if (!docs.empty()) ctx = docs + "\n" + ctx;
        const std::string memory = pipeline::read_memory(repo_);
        if (!memory.empty()) ctx += "\n\n" + memory;
        return ctx;
    }

    std::string describe(const std::string & tool, const std::string & args) const {
        const json j = json::parse_no_throw(args);
        std::string what;
        if (j.is_object())
            for (const char * k : {"command", "file_path", "path", "pattern", "url", "query"})
                if (j.contains(k) && j.at(k).is_string()) {
                    what = j.at(k).get<std::string>();
                    break;
                }
        if (what.empty()) what = args;
        return tool + "  " + first_line(what, size_t(std::max(30, term::size().first - 20)));
    }

    void run_task(const std::string & t, const std::string & raw) {
        const bool is_endless = starts(t, "Endless [");
        std::string mode;
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            mode = effort_mode_;
        }
        pipeline::route rt = pipeline::route_task(t, opt_.max_turns, mode, raw, bool(be_.light), retries_[t]);
        if (starts(t, pipeline::CONTINUE_PREFIX)) {
            rt.light = light_tasks_.erase(t) > 0;  // a continued task stays on its model and in its session
            rt.why = "continues the task";
        }
        int budget = rt.turns;
        std::string eff = rt.effort;
        const bool light = rt.light;
        if (const auto it = extension_.find(t); it != extension_.end()) {
            budget = it->second.first;
            eff = it->second.second;
            extension_.erase(it);
        } else if (mode == "auto" && retries_[t] > 0) {
            eff = pipeline::escalate_effort(eff);
        }
        abort_ = false;
        auto hist = tui_status::load_history(tui_status::history_file(repo_));
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            busy_ = true;
            busy_t0_ = now_s();
            turn_t0_ = 0;
            error_ = false;
            hist_ = std::move(hist);
            stage_ = t;
            budget_ = budget;
            active_effort_ = eff;
            active_model_ = pipeline::short_model(light ? be_.light_model : be_.model);
            gen_.clear();
            turns_ = 0;
            action_ = "scanning the workspace...";
        }
        draw();
        std::string ctx;
        bool fresh_session = false;
        std::string & session = light ? light_session_ : session_;
        fs::path & transcript = light ? light_transcript_ : transcript_;
        {
            std::lock_guard<std::recursive_mutex> lk(mem_mu_);
            if (light) {
                if (light_session_.size() > LIGHT_SESSION_CHARS_MAX) {
                    light_session_.clear();
                    light_transcript_.clear();
                }
            } else {
                adopt_goal(t, raw);
                rotate_session(t, starts(t, "Stage 4/") || starts(t, "Endless [2/5]") || starts(t, "Endless [3/5]"));
            }
            if (session.empty()) {
                fresh_session = true;
                ctx = context_for(t, raw);
                if (light && !mem_.last_summary.empty())
                    ctx += "\n\nThe last task's report:\n" + mem_.last_summary.substr(0, 1500);
            }
        }
        const std::string before_head = is_endless ? pipeline::head(repo_) : "";
        const std::string run_head_before = pipeline::is_git(repo_) ? pipeline::head(repo_) : "";
        std::string head_at_start;  // also with notes off: /vault on during the task still lists its commits
        if (!vault_.empty() && pipeline::is_git(repo_)) {
            head_at_start = pipeline::head(repo_);
            if (head_at_start.empty()) head_at_start = vault::NO_COMMIT;
        }
        const bool started_clean = pipeline::tree_clean(repo_);
        const std::string before_hash = repo::source_hash(repo_);
        const bool is_fix = starts(t, "Fix verify after");
        // A step is judged by PASS -> FAIL, not by FAIL alone: a repository that already fails verify must not get
        // every step rolled back or blamed.
        std::optional<bool> baseline = verify_known();
        // A task that only runs or captures the project changes no code: no baseline build before it.
        // A small change on the helper is a code change: it gets the baseline and the verify like any other.
        const bool is_operate = starts(t, pipeline::CONTINUE_PREFIX) ||
                                (!starts(t, "Stage ") && !is_endless &&
                                 (pipeline::is_operate_task(raw) || (light && pipeline::is_question(raw))));
        if (!baseline && !is_fix && !is_operate && !quit_) {
            const auto b = verify("the tree before this step (baseline, once)");
            if (!b.stopped) baseline = b.ok;
        }

        title(t);
        print("\n" + magenta("\xE2\x94\x81\xE2\x94\x81\xE2\x94\x81 " + t + " ") +
              dim("[" + (light ? be_.light_model : be_.model) + ", budget " + std::to_string(budget) + " turns, effort " +
                  eff + ": " + rt.why + "] \xE2\x94\x81\xE2\x94\x81\xE2\x94\x81"));

        agent::options ao;
        ao.repo = repo_;
        ao.task = raw;
        ao.effort = eff;
        ao.max_turns = budget;
        ao.context = ctx;
        ao.session = &session;
        ao.compact_tokens = light && opt_.compact_tokens > 0 ? std::min(opt_.compact_tokens, LIGHT_COMPACT_TOKENS)
                                                             : opt_.compact_tokens;
        ao.handoff_at_end = opt_.compact_tokens > 0;
        ao.cool_down = opt_.cool_down;
        // Named before the run, so that the saved work can point to the conversation if the TUI ends during it.
        if (transcript.empty()) transcript = agent::new_transcript();
        ao.transcript = transcript;
        {
            tui_status::saved_task st;
            st.title = t;
            st.task = raw;
            st.interrupted = true;
            const std::u8string tr = transcript.u8string();
            st.transcript.assign(tr.begin(), tr.end());
            st.budget = budget;
            st.effort = eff;
            st.light = light;
            st.clean_start = started_clean;
            std::lock_guard<std::mutex> lk(q_mu_);
            running_saved_ = std::move(st);
        }
        save_resume();
        agent::events ev;
        ev.on_turn = [this](int turn) {
            {
                std::lock_guard<std::mutex> lk(q_mu_);
                turns_ = turn;
                action_ = "thinking";
                const double t = now_s();
                if (turn_t0_ > 0) {
                    turn_minutes_.push_back((t - turn_t0_) / 60);
                    if (turn_minutes_.size() > TURN_SAMPLES_KEEP) turn_minutes_.erase(turn_minutes_.begin());
                }
                turn_t0_ = t;
                if (running_saved_) running_saved_->turns = turn - 1;
            }
            save_resume();
            draw();
        };
        ev.on_call = [this](const std::string & tool, const std::string & args) {
            const json j = json::parse_no_throw(args);
            if (j.is_object() && j.contains("command") && j.at("command").is_string()) {
                std::lock_guard<std::mutex> lk(q_mu_);
                gen_ = pipeline::generator_of(j.at("command").get<std::string>(), last_gen_);
                if (!gen_.empty()) last_gen_ = gen_;
            }
            const std::string d = describe(tool, args);
            set_action(first_line(d, 60));
            print(cyan("\xE2\x97\x8F ") + d);
        };
        ev.on_result = [this](const std::string &, bool ok, const std::string & text) {
            {
                std::lock_guard<std::mutex> lk(q_mu_);
                gen_.clear();
            }
            const size_t n = lines_of(text).size();
            const std::string l = first_line(text, 150) + (n > 1 ? dim(" (+" + std::to_string(n - 1) + " lines)") : "");
            print(ok ? dim("  \xE2\x94\x94 " + l) : yellow("  \xE2\x94\x94 \xE2\x9C\x97 " + l));
        };
        ev.on_text = [this](const std::string & text) { print(trim(text)); };
        ev.on_compact = [this](long tokens, const std::string & note) {
            print(yellow("[context compact at about " + std::to_string(tokens / 1000) +
                         "K tokens: the task goes on in a fresh context with this handoff note]"));
            for (const auto & l : lines_of(note)) print(dim("  " + l));
            keep_handoff(note);
        };
        ev.on_cool = [this](int seconds, const std::string & why) {
            const std::string wait = seconds < 120 ? std::to_string(seconds) + " seconds"
                                                   : std::to_string(seconds / 60) + " minutes";
            print(yellow("[cool-down: " + why + "; the task waits " + wait + " so that the iGPU cools. /abort stops it]"));
            set_action("cooling down (" + wait + ")");
        };
        ev.take_steer = [this]() {
            std::lock_guard<std::mutex> lk(q_mu_);
            std::string s;
            s.swap(steer_);
            return s;
        };
        bool asks = false;
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            asks = ask_mode_;
        }
        if (asks)
            ev.ask_user = [this](const std::string & q, const std::vector<std::string> & opts) {
                return ask_user(q, opts);
            };
        tui_status::read_stats & reads = read_[light ? 1 : 0];
        if (fresh_session) reads.body_chars = 0;
        const agent::complete_fn complete = [this, light, &reads](const std::string & body, std::string & o) {
            const double tokens = tui_status::read_tokens(reads, body.size());
            if (tokens >= tui_status::READ_NOTE_TOKENS) set_action(tui_status::reading_text(tokens, reads.tokens_per_s));
            const bool ok = (light ? be_.light : be_.complete)(body, abort_, o);
            if (ok) tui_status::learn_read(reads, body.size(), o);
            return ok;
        };
        const proc::keep_awake awake;  // to the end of the step, so its verify and checkpoint also run awake
        const agent::report rep = agent::run(ao, policy_, complete, ev, abort_);
        transcript = rep.transcript;
        // A step that the TUI's end stopped (/quit, Ctrl+Q, Ctrl+C) stays saved for the next TUI. Any other end, also
        // /abort, is the step's own result.
        if (!quit_) {
            {
                std::lock_guard<std::mutex> lk(q_mu_);
                running_saved_.reset();
            }
            save_resume();
        }

        std::string summary = trim(rep.summary);
        const int turns_used = rep.turns + (rep.reason == agent::stop_reason::done ? 1 : 0);
        bool finished = rep.reason == agent::stop_reason::done;
        bool aborted = rep.reason == agent::stop_reason::stopped || quit_;
        const bool stuck = rep.reason == agent::stop_reason::stuck;
        bool failed_verify = false;
        bool changed = before_hash != repo::source_hash(repo_);
        if (stuck) print(yellow("\xE2\x9A\xA0 " + t + ": the worker was stuck (" + summary + ")"));
        if (!rep.error.empty() && !aborted) print(red("model error: " + rep.error));
        std::string verify_tail;
        std::string verify_state = "not_run";
        if (finished && !aborted && (changed || is_fix)) {
            const auto v = verify("the changed tree");
            verify_tail = v.tail;
            if (!v.stopped) verify_state = v.ok ? "pass" : "fail";
            if (v.stopped) {
                aborted = true;
            } else if (!v.ok && (baseline != false || is_fix)) {
                failed_verify = true;  // this step broke verify (or a fix task did not fix it)
                finished = false;
                summary += (summary.empty() ? "" : "\n\n") + std::string("[harness] verify FAILED after this stage:\n") + v.tail;
            } else if (!v.ok) {
                print(dim("[harness] verify still fails, as it did before this step: not counted against it"));
            }
        }
        if (changed && !vulkan_) vulkan_ = pipeline::repo_has_vulkan(repo_);

        std::unique_lock<std::recursive_mutex> mem_lock(mem_mu_);
        mem_.last_summary = summary;
        if (!rep.handoff.empty()) keep_handoff(rep.handoff);
        bool extended = false;
        std::string fail_reason;  // set when the step failed or stopped
        if (finished) {
            retries_.erase(t);
            const std::string done_base =
                starts(t, pipeline::CONTINUE_PREFIX) ? t.substr(std::string(pipeline::CONTINUE_PREFIX).size()) : t;
            continued_.erase(done_base);
            blocker_.erase(done_base);
            print(green("\xE2\x9C\x93 Finished " + t + " (turns " + std::to_string(turns_used) + "/" +
                        std::to_string(budget) + ", effort " + eff + ")"));
        } else if (!aborted) {
            const bool again = starts(t, pipeline::CONTINUE_PREFIX);
            const std::string base = again ? t.substr(std::string(pipeline::CONTINUE_PREFIX).size()) : t;
            const int done_before = again ? continued_[base] : 0;
            // The run before this one (of the same task) ended on the same failing command: another one would too.
            const auto prev = blocker_.find(base);
            const bool blocked = again && !rep.blocker.empty() && prev != blocker_.end() && prev->second == rep.blocker;
            std::optional<std::pair<int, std::string>> ext;
            if (!blocked)
                ext = pipeline::extension_for(t, budget, eff, turns_used, finished, failed_verify, stuck, mode,
                                              done_before, changed);
            if (ext) {
                const std::string ct = again ? t : (pipeline::CONTINUE_PREFIX + t).substr(0, 120);
                continued_[base] = done_before + 1;
                blocker_[base] = rep.blocker;
                extension_[ct] = *ext;
                if (light) light_tasks_.insert(ct);
                // A continuation's own text holds the task after its marker: the next one repeats only the task.
                const std::string marker = "The task, word for word:\n";
                const size_t at = raw.rfind(marker);
                const std::string task_text = at == std::string::npos ? raw : raw.substr(at + marker.size());
                enqueue(ct,
                        "You used all " + std::to_string(budget) + " turns of this task before it was done. Continue it "
                        "from where you stopped: do not read again what you already read, and change the code now. You "
                        "have " + std::to_string(ext->first) +
                        " more turns. If something blocks you, stop and say exactly what.\n\n"
                        // The session can be fresh by then (context budget): without the note the progress would be
                        // lost, and without its text the task would be lost.
                        + (rep.handoff.empty() ? std::string() : rep.handoff + "\n") + marker +
                            head_bytes(task_text, 4000),
                        true);
                print(yellow("\xE2\x9A\xA0 " + t + " used its " + std::to_string(budget) +
                             " turns: it goes on in the same session with " + std::to_string(ext->first) + " more (effort " +
                             ext->second + ", continuation " + std::to_string(done_before + 1) + " of " +
                             std::to_string(pipeline::CONTINUE_MAX) + ")"));
                extended = true;
            } else {
                continued_.erase(base);
                blocker_.erase(base);
                if (blocked) {
                    print(yellow("  The same command failed at the end of 2 runs in a row: it stops here."));
                    summary += (summary.empty() ? "" : "\n\n") + agent::blocker_question(rep.blocker);
                } else if (again && turns_used >= budget && !failed_verify && !stuck)
                    print(yellow(done_before >= pipeline::CONTINUE_MAX
                                     ? "  It had " + std::to_string(pipeline::CONTINUE_MAX) + " continuations: it stops here."
                                     : "  The continuation changed nothing: it stops here."));
                ++retries_[t];
                const std::string reason = failed_verify ? "verify failed"
                                           : blocked     ? "blocked"
                                           : stuck       ? "stuck"
                                           : turns_used >= budget ? "used " + std::to_string(budget) + " turns"
                                                                  : agent::name_of(rep.reason);
                print(yellow("\xE2\x9A\xA0 Incomplete " + t + " (" + reason + ", turns " + std::to_string(turns_used) +
                             ", effort " + eff + ")"));
                fail_reason = reason;
            }
        } else {
            print(yellow("Stopped: " + t));
            fail_reason = "stopped";
        }
        if (failed_verify) print(verify_tail);

        if (!aborted) {
            if (finished) {
                mem_.completed.push_back(t + ": " + (summary.empty() ? std::string("done") : first_line(summary, 90)));
                show_checkpoint(pipeline::checkpoint(repo_, t, started_clean));
                if (pipeline::is_final_stage(t)) {
                    contract_gate(t);
                    pipeline::cleanup_scratch(repo_);
                }
            } else if (!extended) {
                // A step without a turn never reached the model (no owner, no memory): that says nothing about the
                // step, and a "blocked" line would tell later sessions to skip it.
                if (turns_used > 0)
                    mem_.blocked.push_back(t + " (incomplete, turns " + std::to_string(turns_used) + "/" +
                                           std::to_string(budget) + ")");
                if (is_endless && !before_head.empty()) {
                    if (const std::string m = pipeline::rollback(repo_, before_head, started_clean); !m.empty())
                        print(yellow("  " + m));
                    changed = false;  // the step's changes are gone: count it as a pass without changes
                } else if (failed_verify && !is_fix && retries_[t] <= 2) {
                    // Keep the stage's work in a WIP commit so the tree is clean again, then fix the build at once in
                    // the same session.
                    show_checkpoint(pipeline::checkpoint(repo_, "WIP (verify failed) " + t, started_clean));
                    enqueue(("Fix verify after " + t).substr(0, 120),
                            "The harness ran `llm verify` after your last step and it FAILED. Fix the cause, then run "
                            "`llm verify .` until it passes.\n\n" + verify_tail, true);
                } else if (rep.reason == agent::stop_reason::turn_limit && pipeline::is_pipeline_stage(t)) {
                    keep_unfinished_stage(t, started_clean, changed, baseline, is_fix);
                }
            }
            if (summary.find("NO_CHANGES_NEEDED") != std::string::npos || !changed) ++noop_streak_;
            else noop_streak_ = 0;
            const std::string h = pipeline::state_hash(repo_, summary.substr(0, 200));
            const size_t from = recent_hashes_.size() > 4 ? recent_hashes_.size() - 4 : 0;
            if (std::find(recent_hashes_.begin() + long(from), recent_hashes_.end(), h) != recent_hashes_.end()) {
                print(yellow("[circuit breaker] The same state " + h + " came back: marked blocked, moving on."));
                mem_.blocked.push_back(t + " (cycle " + h + ")");
                ++noop_streak_;
            }
            recent_hashes_.push_back(h);
            if (recent_hashes_.size() > 12) recent_hashes_.erase(recent_hashes_.begin());
            pipeline::write_checkpoint(repo_, mem_, "Next queued stage or endless refinement pass");
            save_state();
        }
        mem_lock.unlock();
        const std::string outcome = finished ? "finished" : aborted ? "stopped" : extended ? "continues" : "incomplete";
        record_run(t, light ? be_.light_model : be_.model, eff, outcome, turns_used, budget, run_head_before, verify_state,
                   summary);
        if (!aborted) queue_worker_tasks(t, summary);
        if (finished) {
            record_event('d', t);
            if (const std::string kind = tui_status::kind_of(t); !kind.empty()) {
                const tui_status::sample s{(now_s() - busy_t0_) / 60, turns_used};
                tui_status::append_history(tui_status::history_file(repo_), kind, s);
                std::lock_guard<std::mutex> lk(q_mu_);
                hist_[kind].push_back(s);
            }
        } else if (!fail_reason.empty()) {
            record_event('f', t + " (" + fail_reason + ")");
        }
        if (vault_on_) {
            set_action("writing the vault notes...");
            vault::task_record rec;
            rec.title = t;
            rec.task = raw;
            rec.outcome = outcome;
            rec.model = light ? be_.light_model : be_.model;
            rec.effort = eff;
            rec.report = summary;
            rec.turns = turns_used;
            rec.budget = budget;
            rec.head_before = head_at_start;
            vault_record(repo_, &rec);
        }
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            busy_ = false;  // only now: /repo is refused while a step is still being verified or committed
            action_.clear();
            if (!extended) {  // a continued step shows once, as its continuation
                plan_done_.push_back({t, finished ? tui_status::mark::done : tui_status::mark::failed});
                if (plan_done_.size() > PLAN_DONE_KEEP) plan_done_.erase(plan_done_.begin());
            }
            error_ = !fail_reason.empty();
        }
        title("idle");
        draw();
        if (!fail_reason.empty() && !quit_)
            notify(fail_reason == "stopped" ? "stopped" : "failed",
                   t + (fail_reason == "stopped" ? " stopped" : " failed: " + fail_reason));
        else
            send_progress();
    }

    // One line in the run records for a task that ended: the daily note counts the day's work from them. It does not
    // depend on the vault. An unattended run (LLM_RUN_ID set by the supervisor) says so.
    void record_run(const std::string & title, const std::string & model, const std::string & effort,
                    const std::string & outcome, int turns, int budget, const std::string & head_before,
                    const std::string & verify_state, const std::string & report) {
        daily::run_record r;
        const char * run = std::getenv("LLM_RUN_ID");
        const char * item = std::getenv("LLM_RUN_ITEM");
        r.run = run ? run : "";
        r.item = item ? item : "";
        r.source = r.run.empty() ? "tui" : "auto";
        r.project = vault_.empty() ? folder_name(repo_) : vault::project_folder(vault_, repo_).substr(4);
        r.repo = to_s(repo_);
        r.title = title;
        r.outcome = outcome;
        r.model = model;
        r.effort = effort;
        r.turns = turns;
        r.budget = budget;
        r.seconds = static_cast<long long>(now_s() - busy_t0_);
        r.head_before = head_before;
        r.head_after = pipeline::is_git(repo_) ? pipeline::head(repo_) : "";
        r.verify = verify_state;
        r.report = report;
        if (pipeline::is_git(repo_)) {
            const std::string b = trim(pipeline::git(repo_, {"rev-parse", "--abbrev-ref", "HEAD"}));
            const auto ls = lines_of(b);
            if (!ls.empty() && ls.back().find(' ') == std::string::npos) r.branch = ls.back();
        }
        daily::append_run(r);
    }

    // Writes the task's note (when given) and updates the review area of `repo` in the vault. One at a time: the worker
    // thread runs it after a task while /vault may run it from an aux thread, and two syncs on one review list would
    // read each other's half-written file.
    void vault_record(const fs::path & repo, const vault::task_record * rec) {
        std::lock_guard<std::mutex> lk(vault_mu_);
        if (!pipeline::is_git(repo)) {
            // After each task once; for a typed /vault sync every time.
            if (!rec || !vault_warned_.exchange(true)) print(dim("[vault] not a git repository: no vault notes for it"));
            return;
        }
        std::string note, error;
        if (rec) note = vault::task_note(vault_, repo, *rec);
        const std::string line = vault::sync(vault_, repo, VAULT_COMMITS, &error);
        std::string msg = "[vault] " + (line.empty() ? error : line);
        if (!note.empty()) msg += "; task note " + note;
        print(dim(msg));
    }

    // Runs fn on an aux thread: a sync or a search of a large vault takes seconds, and the keys must stay live. Its own
    // counter: aux_running_ means a shell command, which /abort stops.
    void vault_aux(std::function<void()> fn) {
        ++vault_running_;
        aux_.emplace_back([this, fn] {
            fn();
            {
                std::lock_guard<std::mutex> lk(q_mu_);
                --vault_running_;
            }
            idle_.notify_all();
        });
    }

    void vault_command(const std::string & arg) {
        const auto sp = arg.find(' ');
        const std::string sub = arg.substr(0, sp), rest = sp == std::string::npos ? "" : trim(arg.substr(sp + 1));
        const fs::path repo = repo_;
        if (vault_.empty()) {
            print(yellow("No vault: " + vault_error_ + ". Start with --vault PATH or set LLM_VAULT."));
        } else if (sub.empty() || sub == "sync") {
            vault_aux([this, repo] {
                vault_record(repo, nullptr);
                const std::string folder = vault::project_folder(vault_, repo);
                if (pipeline::is_git(repo))
                    print("  " + to_s(vault_ / utf8_path(folder) / utf8_path(folder.substr(4) + ".md")));
            });
        } else if (sub == "daily") {
            vault_aux([this] {
                for (const auto & c : daily::take_answers(vault_)) print(dim("[vault] " + c));
                std::string error;
                const std::string note = daily::write(vault_, daily::today(), &error);
                print(note.empty() ? yellow(error) : "  " + to_s(vault_ / utf8_path(note + ".md")));
            });
        } else if (sub == "on" || sub == "off") {
            vault_on_ = sub == "on";
            print(green(std::string("Vault notes after each task: ") + (vault_on_ ? "on" : "off")));
        } else if (sub == "search" && !rest.empty()) {
            vault_aux([this, rest] { print(vault::search(vault_, rest, 10)); });
        } else if (sub == "read" && !rest.empty()) {
            vault_aux([this, rest] {
                std::string error;
                const std::string text = vault::read(vault_, rest, 6000, &error);
                print(text.empty() ? yellow(error) : text);
            });
        } else {
            print(dim("/vault [sync] | /vault daily | /vault search <words> | /vault read <note> | /vault on|off"));
        }
    }

    void save_state() {
        std::lock_guard<std::recursive_mutex> lk(mem_mu_);
        {
            std::lock_guard<std::mutex> q(q_mu_);
            mem_.effort_mode = effort_mode_;
        }
        pipeline::save_state(repo_, mem_);
    }

    // The spinner and the elapsed time while a task runs, a redraw after a width change, and the taskbar progress.
    void ticker_loop() {
        int n = 0;
        while (!quit_) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            if (!tty_) continue;
            ++n;
            send_progress();
            if (n % 25 == 0) reap_notify();
            if (!busy_) {
                if (term::size().first != drawn_cols_) draw();
                continue;
            }
            ++spin_;
            draw();
            if (n % 8 == 0) {
                std::string s;
                {
                    std::lock_guard<std::mutex> lk(q_mu_);
                    s = tui_status::plan_label(stage_) + " \xC2\xB7 t" + std::to_string(turns_) + "/" +
                        std::to_string(budget_);
                }
                title(s);
            }
        }
    }

    // ------------------------------------------------------------------ files, completion, vocabulary

    void load_files() {
        const fs::path target = repo_;
        files_loaded_ = false;
        aux_.emplace_back([this, target] {
            auto f = repo::files(target);
            std::lock_guard<std::mutex> lk(files_mu_);
            if (target != repo_) return;
            files_ = std::move(f);
            files_loaded_ = true;
        });
    }

    // The repository's files. Completion takes what is loaded so far; wait reads them now when the background
    // load has not finished.
    std::vector<std::string> files(bool wait = false) {
        if (wait && !files_loaded_) {
            auto f = repo::files(repo_);
            std::lock_guard<std::mutex> lk(files_mu_);
            files_ = std::move(f);
            files_loaded_ = true;
        }
        std::lock_guard<std::mutex> lk(files_mu_);
        return files_;
    }

    void build_vocabulary() {
        const fs::path target = repo_;
        std::vector<std::string> hist = history_;
        aux_.emplace_back([this, target, hist] {
            auto v = std::make_unique<lineedit::vocabulary>();
            for (const auto & h : hist)
                if (!starts(h, "/") && !starts(h, "!")) v->add_text(h, 3);
            std::vector<fs::path> docs;
            for (const char * n : {"README.md", "GUIDE.md", "ROADMAP.md", "CLAUDE.md"}) docs.push_back(target / n);
            std::error_code ec;
            if (fs::is_directory(target / "docs", ec))
                for (const auto & e : fs::directory_iterator(target / "docs", ec))
                    if (e.path().extension() == ".md") docs.push_back(e.path());
            size_t budget = 2000000;  // characters of documentation read
            for (const auto & d : docs) {
                if (!budget || quit_) break;
                std::ifstream f(d, std::ios::binary);
                std::string text(std::min<size_t>(budget, 400 * 1024), '\0');
                f.read(text.data(), std::streamsize(text.size()));
                text.resize(size_t(f.gcount()));
                budget -= text.size();
                v->add_text(text, 1);
            }
            for (std::string rel : repo::files(target)) {
                for (auto & c : rel)
                    if (c == '/' || c == '\\' || c == '.') c = ' ';
                v->add_text(rel, 2);
            }
            std::lock_guard<std::recursive_mutex> lk(ui_mu_);
            if (target != repo_) return;  // switched away meanwhile
            vocab_ = std::move(v);
            if (ed_) ed_->set_vocabulary(vocab_.get());
        });
    }

    // Tab completion: /commands, @repository files (fuzzy), file-system paths after path commands, in !shell
    // arguments, and for words that look like paths.
    std::pair<size_t, std::vector<std::string>> complete(const std::string & before) {
        const std::u32string b = to_u32(before);
        if (!b.empty() && b[0] == '/' && b.find(' ') == std::u32string::npos) {
            std::string low = before;
            for (auto & c : low) c = char(std::tolower((unsigned char)c));
            std::vector<std::string> o;
            for (const auto & c : SLASH_COMMANDS)
                if (starts(c, low)) o.push_back(c);
            return {0, o};
        }
        const size_t sp = b.find_last_of(U" \n");
        const size_t start = sp == std::u32string::npos ? 0 : sp + 1;
        const std::string tok = to_utf8(b.substr(start));
        if (starts(tok, "@")) {
            std::vector<std::string> o;
            for (const auto & f : lineedit::fuzzy_files(tok.substr(1), files())) o.push_back("@" + f);
            return {start, o};
        }
        const std::string head = head_rest(trim(before)).first;
        if ((head == "/slice" || head == "/find") && start > 0) return {start, lineedit::fuzzy_files(tok, files())};
        const std::string base = to_s(shell_cwd_);
        if (starts(before, "!")) {
            if (start == 0) return {0, {}};  // the program name itself
            return {start, lineedit::complete_path(tok, base)};
        }
        static const std::regex drive("^[A-Za-z]:");
        const bool looks_like_path = starts(tok, "./") || starts(tok, "../") || starts(tok, "~") || starts(tok, "/") ||
                                     starts(tok, ".\\") || starts(tok, "..\\") || std::regex_search(tok, drive) ||
                                     tok.find_first_of("/\\") != std::string::npos;
        const bool path_cmd = std::find(PATH_COMMANDS.begin(), PATH_COMMANDS.end(), head) != PATH_COMMANDS.end();
        if ((path_cmd && start > 0) || looks_like_path) return {start, lineedit::complete_path(tok, base)};
        return {start, {}};
    }

    // @path tokens that name a file or folder of the repository become plain repository-relative paths, with a note
    // that tells the worker to read them first.
    std::string expand_mentions(const std::string & text, bool add_note) {
        std::string out;
        std::vector<std::string> refs;
        size_t i = 0;
        while (i < text.size()) {
            const bool at_word = text[i] == '@' && (i == 0 || std::isspace((unsigned char)text[i - 1]));
            if (!at_word) {
                out += text[i++];
                continue;
            }
            size_t e = i + 1;
            while (e < text.size() && !std::isspace((unsigned char)text[e])) ++e;
            const std::string raw = text.substr(i + 1, e - i - 1);
            std::string p = raw;
            while (!p.empty() && std::string(".,;:)!?").find(p.back()) != std::string::npos) p.pop_back();
            std::error_code ec;
            if (!p.empty() && fs::exists(repo_ / utf8_path(p), ec)) {
                if (std::find(refs.begin(), refs.end(), p) == refs.end()) refs.push_back(p);
                out += raw;
            } else {
                out += "@" + raw;
            }
            i = e;
        }
        if (!refs.empty() && add_note) {
            out += "\n\nReferenced paths (repo-relative; read them before acting): ";
            for (size_t k = 0; k < refs.size(); ++k) out += (k ? ", " : "") + refs[k];
        }
        return out;
    }

    // ------------------------------------------------------------------ history

    fs::path history_file() const { return dirs::state() / "tui-history.jsonl"; }

    void load_history() {
        std::ifstream f(history_file(), std::ios::binary);
        for (std::string line; std::getline(f, line);) {
            const json j = json::parse_no_throw(line);
            if (!j.is_discarded() && j.is_string()) history_.push_back(j.get<std::string>());
        }
        if (history_.size() > HISTORY_KEEP) history_.erase(history_.begin(), history_.end() - long(HISTORY_KEEP));
    }

    void save_history(const std::string & line) {
        std::error_code ec;
        fs::create_directories(history_file().parent_path(), ec);
        std::ofstream f(history_file(), std::ios::binary | std::ios::app);
        f << json(line).dump() << "\n";
    }

    // ------------------------------------------------------------------ shell and tool commands

    bool in_repo(const fs::path & p) const {
        const std::string a = to_s(p.lexically_normal()), r = to_s(repo_.lexically_normal());
        auto low = [](std::string s) {
#if defined(_WIN32)
            for (auto & c : s) c = char(std::tolower((unsigned char)c));
#endif
            while (s.size() > 1 && (s.back() == '/' || s.back() == '\\')) s.pop_back();
            return s;
        };
        const std::string la = low(a), lr = low(r);
        return la == lr || (starts(la, lr) && (la[lr.size()] == '/' || la[lr.size()] == '\\'));
    }

    std::string cwd_label() const {
        if (!in_repo(shell_cwd_)) return to_s(shell_cwd_);
        std::string rel = to_s(shell_cwd_.lexically_relative(repo_));
        for (auto & c : rel)
            if (c == '\\') c = '/';
        return rel == "." || rel.empty() ? "" : rel;
    }

    fs::path resolve_dir(const std::string & arg, const fs::path & base) const {
        std::string a = arg;
        if (starts(a, "~")) {
            const char * home = std::getenv("USERPROFILE");
            if (!home) home = std::getenv("HOME");
            if (home) a = std::string(home) + a.substr(1);
        }
        fs::path p = utf8_path(a);
        if (p.is_relative()) p = base / p;
        std::error_code ec;
        const fs::path c = fs::weakly_canonical(p, ec);
        return ec ? p.lexically_normal() : c;
    }

    void cd(const std::string & arg) {
        if (arg.empty()) {
            print("cwd: " + to_s(shell_cwd_) + "   (repo: " + to_s(repo_) + ")");
            return;
        }
        const fs::path target = resolve_dir(arg, shell_cwd_);
        std::error_code ec;
        if (!fs::is_directory(target, ec)) {
            print(red("Not a folder: " + arg + " -> " + to_s(target)));
        } else if (in_repo(target)) {
            {
                std::lock_guard<std::recursive_mutex> lk(ui_mu_);  // print() reads it to resolve relative paths
                shell_cwd_ = target;
            }
            print(dim("cwd -> " + to_s(target)));
        } else {
            switch_repo(to_s(target));  // leaving the repository means switching project
        }
    }

    void ls(const std::string & arg) {
        const fs::path target = arg.empty() ? shell_cwd_ : resolve_dir(arg, shell_cwd_);
        std::vector<std::string> dirs, plain;
        std::error_code ec;
        for (const auto & e : fs::directory_iterator(target, ec)) {
            const std::string n = to_s(e.path().filename());
            (e.is_directory(ec) ? dirs : plain).push_back(n + (e.is_directory(ec) ? "/" : ""));
        }
        if (ec) {
            print(red("ls: " + ec.message() + ": " + to_s(target)));
            return;
        }
        auto by_name = [](const std::string & a, const std::string & b) {
            std::string x = a, y = b;
            for (auto & c : x) c = char(std::tolower((unsigned char)c));
            for (auto & c : y) c = char(std::tolower((unsigned char)c));
            return x < y;
        };
        std::sort(dirs.begin(), dirs.end(), by_name);
        std::sort(plain.begin(), plain.end(), by_name);
        print(dim(to_s(target) + "  (" + std::to_string(dirs.size()) + " folders, " + std::to_string(plain.size()) +
                  " files)"));
        std::vector<std::string> items = dirs;
        items.insert(items.end(), plain.begin(), plain.end());
        const int cols = std::max(40, term::size().first);
        size_t w = 1;
        for (const auto & it : items) w = std::max(w, size_t(term::width(to_u32(it))));
        w = std::min<size_t>(w + 2, size_t(cols - 2));
        const size_t per_row = std::max<size_t>(1, size_t(cols - 2) / w);
        for (size_t i = 0; i < std::min<size_t>(items.size(), 240); i += per_row) {
            std::string row = "  ";
            for (size_t k = i; k < std::min(items.size(), i + per_row); ++k) {
                std::string cell = items[k];
                cell += std::string(w > size_t(term::width(to_u32(cell))) ? w - size_t(term::width(to_u32(cell))) : 1, ' ');
                row += k < dirs.size() ? cyan(cell) : cell;
            }
            print(row);
        }
        if (items.size() > 240) print(dim("  ... " + std::to_string(items.size() - 240) + " more"));
    }

    // Runs a program in the background and prints its output above the prompt: line by line (stream) or the last
    // lines when it ends. /abort and /quit stop it with everything it started.
    void run_aux(const std::string & label, std::vector<std::string> argv, const fs::path & cwd, bool stream,
                 size_t keep_lines = 80) {
        if (aux_running_ == 0) shell_stop_ = false;
        ++aux_running_;
        aux_.emplace_back([this, label, argv, cwd, stream, keep_lines] {
            const double t0 = now_s();
            std::string partial;
            size_t shown = 0;
            proc::output_fn on_out;
            if (stream)
                on_out = [&](const char * d, size_t n) {
                    partial.append(d, n);
                    size_t nl;
                    while ((nl = partial.find('\n')) != std::string::npos) {
                        std::string ln = partial.substr(0, nl);
                        partial.erase(0, nl + 1);
                        if (!ln.empty() && ln.back() == '\r') ln.pop_back();
                        if (++shown <= SHELL_LINES_MAX) print(ln);
                        else if (shown == SHELL_LINES_MAX + 1)
                            print(dim("... output cut at " + std::to_string(SHELL_LINES_MAX) +
                                      " lines (the command keeps running)"));
                    }
                };
            const auto r = proc::run(argv, cwd, 3600 * 1000, &shell_stop_, 1024 * 1024, nullptr, on_out);
            if (stream && !partial.empty() && shown < SHELL_LINES_MAX) print(partial);
            if (!stream) {
                const auto ls = lines_of(r.output);
                for (size_t i = ls.size() > keep_lines ? ls.size() - keep_lines : 0; i < ls.size(); ++i) print(ls[i]);
            }
            char secs[32];
            std::snprintf(secs, sizeof secs, "%.1f", now_s() - t0);
            const std::string end = r.stopped ? "stopped" : r.timed_out ? "timed out" : "exit " + std::to_string(r.exit_code);
            const std::string done = "[" + label + ": " + end + " \xC2\xB7 " + secs + " s]";
            print(r.exit_code == 0 && !r.stopped ? dim(done) : yellow(done));
            {
                std::lock_guard<std::mutex> lk(q_mu_);
                --aux_running_;
            }
            idle_.notify_all();
        });
    }

    void shell(const std::string & line_in) {
        const std::string line = trim(line_in);
        if (line.empty()) {
            print("Usage: !<command>   e.g. !git status   !ls src   !cd engine/src");
            return;
        }
        if (line == "cd" || starts(line, "cd ")) {
            cd(trim(line.substr(2)));
            return;
        }
#if defined(_WIN32)
        std::vector<std::string> argv = {"cmd.exe", "/d", "/s", "/c", "chcp 65001>nul & " + line};
#else
        std::vector<std::string> argv = {"/bin/bash", "-lc", line};
#endif
        run_aux("!" + first_line(line, 40), argv, shell_cwd_, true);
    }

    void self_cmd(const std::string & label, std::vector<std::string> args, size_t keep_lines = 80) {
        args.insert(args.begin(), to_s(be_.self));
        print(dim("[" + label + " ...]"));
        run_aux(label, args, repo_, false, keep_lines);
    }

    std::vector<fs::path> recent_repos() const {
        auto all = repos::known();
        if (all.size() > 12) all.resize(12);
        return all;
    }

    void switch_repo(const std::string & arg) {
        if (arg.empty()) {
            print("Current repo: " + to_s(repo_) + "   Usage: /repo <N|name|path>  (see /repos)");
            return;
        }
        if (busy_) {
            print(yellow("A task is running: /abort it first, then switch repositories."));
            return;
        }
        fs::path target;
        const auto recents = recent_repos();
        std::error_code ec;
        if (is_number(arg) && std::stoul(arg) >= 1 && std::stoul(arg) <= recents.size()) {
            target = recents[std::stoul(arg) - 1];
        } else if (fs::is_directory(resolve_dir(arg, repo_), ec)) {
            target = resolve_dir(arg, repo_);
        } else {
            std::string err;
            target = repos::resolve(arg, &err);
            if (target.empty()) {
                print(red(err));
                return;
            }
        }
        if (!fs::is_directory(target, ec)) {
            print(red("Not found: " + arg + " -> " + to_s(target)));
            return;
        }
        target = repo_root(target);
        if (const std::string why = unsafe_repo(target); !why.empty()) {
            print(red("Refusing: " + why));
            return;
        }
        size_t dropped = 0;
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            dropped = queue_.size();
            queue_.clear();
        }
        save_resume();  // the old repository's file keeps only its saved work, not the cleared queue
        {
            std::lock_guard<std::recursive_mutex> lk(ui_mu_);
            repo_ = target;
            shell_cwd_ = target;
        }
        {
            std::lock_guard<std::mutex> lk(files_mu_);
            files_.clear();
        }
        {
            std::lock_guard<std::recursive_mutex> lk(mem_mu_);
            mem_ = pipeline::load_state(repo_);
        }
        vulkan_ = pipeline::repo_has_vulkan(repo_);
        verify_known_.clear();
        retries_.clear();
        session_.clear();
        transcript_.clear();
        light_session_.clear();
        light_transcript_.clear();
        noop_streak_ = 0;
        clean_sweep_hash_.clear();
        pipeline::exclude_own_files(repo_);
        repos::remember(repo_);
        load_files();
        build_vocabulary();
        print(green("\xE2\x9C\x93 Workspace -> " + folder_name(repo_) + " = " + to_s(repo_) +
                    (dropped ? "  (cleared " + std::to_string(dropped) + " queued tasks)" : "")));
        resume_foreign_warned_ = false;
        load_saved_work();
        title("idle");
    }

    std::vector<fs::path> sessions() const {
        std::vector<std::pair<fs::file_time_type, fs::path>> all;
        std::error_code ec;
        for (const auto & e : fs::directory_iterator(dirs::state() / "sessions", ec))
            if (e.path().extension() == ".jsonl") all.push_back({e.last_write_time(ec), e.path()});
        std::sort(all.begin(), all.end(), [](const auto & a, const auto & b) { return a.first > b.first; });
        std::vector<fs::path> out;
        for (size_t i = 0; i < all.size() && i < 15; ++i) out.push_back(all[i].second);
        return out;
    }

    // The task of a transcript (its first user message after "TASK:") and the number of messages.
    std::pair<std::string, size_t> session_info(const fs::path & p) const {
        std::ifstream f(p, std::ios::binary);
        std::string task;
        size_t n = 0;
        for (std::string line; std::getline(f, line);) {
            if (line.compare(0, 8, "{\"meta\":") == 0) continue;  // a timing line, not a message
            ++n;
            if (!task.empty()) continue;
            const json j = json::parse_no_throw(line);
            if (j.is_object() && j.value("role", "") == "user" && j.contains("content") && j.at("content").is_string()) {
                const std::string c = j.at("content").get<std::string>();
                const size_t at = c.rfind("TASK:\n");
                task = first_line(at == std::string::npos ? c : c.substr(at + 6), 70);
            }
        }
        return {task, n};
    }

    void resume(const std::string & arg) {
        if (busy_) {
            print(yellow("A task is running: /abort it first."));
            return;
        }
        const auto [which, follow] = head_rest(arg);
        const auto list = sessions();
        fs::path p;
        if (is_number(which) && std::stoul(which) >= 1 && std::stoul(which) <= list.size()) p = list[std::stoul(which) - 1];
        else
            for (const auto & s : list)
                if (starts(to_s(s.stem()), which)) p = s;
        if (p.empty()) {
            print("Usage: /resume <N from /sessions> [next prompt]");
            return;
        }
        size_t n = 0;
        session_ = tui_status::load_conversation(p, &n);
        transcript_ = p;
        show_history(p, "session " + to_s(p.stem()));
        print(green("\xE2\x9C\x93 Attached session " + to_s(p.stem()) + " (" + std::to_string(n) + " messages)"));
        if (!follow.empty()) enqueue("Resumed Session Task", follow, true);
    }

    void status() {
        std::string line1, goal;
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            line1 = std::string("Worker: ") + (busy_ ? "busy (" + stage_ + ", " + action_ + ")" : "idle") +
                    "  |  Turns: " + std::to_string(turns_) + "/" + std::to_string(budget_) + "  |  Effort: " +
                    (busy_ ? active_effort_ : std::string("-")) + " (mode " + effort_mode_ + ")  |  Queue: " +
                    std::to_string(queue_.size()) + "  |  Endless: " + (endless_ ? "on" : "off");
        }
        {
            std::unique_lock<std::recursive_mutex> lk(mem_mu_, std::try_to_lock);  // never wait for a running gate
            goal = lk.owns_lock() ? mem_.goal : std::string("(busy)");
        }
        print(line1);
        print("Session: " + (session_.empty() ? std::string("(none)") : std::to_string(session_.size() / 4000) +
                                                                            "K tokens (estimate), " + to_s(transcript_)) +
              "  |  Goal: " + (goal.empty() ? std::string("(none)") : goal));
    }

    // ------------------------------------------------------------------ commands

    void handle(const std::string & line) {
        std::string raw = trim(line);
        if (raw.empty()) return;
        save_history(line);
        {
            std::lock_guard<std::recursive_mutex> lk(ui_mu_);
            if (vocab_ && !starts(raw, "/") && !starts(raw, "!")) vocab_->add_text(raw, 3);
        }
        if (take_answer(raw)) return;
        if (raw == "?") {  // without a terminal the key comes as a line
            show_help();
            return;
        }
        if (starts(raw, "!")) {
            shell(raw.substr(1));
            return;
        }
        if (raw.find('@') != std::string::npos) {
            const std::string h = head_rest(raw).first;
            raw = expand_mentions(raw, !starts(raw, "/") ||
                                           std::find(MENTION_COMMANDS.begin(), MENTION_COMMANDS.end(), h) != MENTION_COMMANDS.end());
        }
        const auto [cmd, arg] = head_rest(raw);
        if (!starts(raw, "/")) {
            size_t idx = 0;
            {
                std::lock_guard<std::mutex> lk(q_mu_);
                idx = queue_.size() + 1;
            }
            enqueue("User Task #" + std::to_string(idx), raw);
            print(green("+ Added to the task queue (#" + std::to_string(idx) + ", " +
                        (busy_ ? "runs after the current task" : "starting now") + ")"));
            return;
        }
        if (cmd == "/quit" || cmd == "/exit") {
            endless_ = false;
            quit_ = true;
            abort_ = true;
            wake_.notify_all();
        } else if (cmd == "/help") {
            banner();
        } else if (cmd == "/auto") {
            bool on = false;
            {
                std::lock_guard<std::mutex> lk(q_mu_);
                on = ask_mode_ = !ask_mode_;
            }
            print(on ? cyan("Questions on: from its next step the worker may ask you (type the answer, or /answer).")
                     : green("Questions off: the worker decides by itself."));
        } else if (cmd == "/answer") {
            if (arg.empty()) {
                print("Usage: /answer <text or option number>");
            } else if (!take_answer(arg)) {
                {
                    std::lock_guard<std::mutex> lk(q_mu_);
                    early_answers_.push_back(arg);
                }
                print(dim("Kept as the answer to the worker's next question."));
            }
        } else if (cmd == "/effort") {
            std::string a = arg;
            for (auto & c : a) c = char(std::tolower((unsigned char)c));
            if (a == "med") a = "medium";
            if (a == "hi") a = "high";
            if (a == "lo") a = "low";
            if (a == "auto" || a == "low" || a == "medium" || a == "high") {
                {
                    std::lock_guard<std::mutex> lk(q_mu_);
                    effort_mode_ = a;
                }
                save_state();
                print(cyan("Effort -> " + a));
            } else {
                print("Effort: " + effort_mode_ + "  |  Usage: /effort <auto|low|medium|high>");
            }
        } else if (cmd == "/endless") {
            endless_ = !endless_;
            noop_streak_ = 0;
            clean_sweep_hash_.clear();
            wake_.notify_all();
            print(std::string("Endless mode -> ") + (endless_ ? magenta("on (5 phases, repeated)") : dim("off")));
        } else if (cmd == "/stop") {
            endless_ = false;
            wake_.notify_all();
            print("Endless mode off (the current step finishes; /abort stops it now).");
        } else if (cmd == "/abort") {
            endless_ = false;
            if (aux_running_ > 0) {
                shell_stop_ = true;
                print(red("Stopping the running command..."));
            } else if (busy_) {
                abort_ = true;
                print(red("Stopping the current step..."));
            } else {
                print("Nothing runs.");
            }
        } else if (cmd == "/new") {
            session_.clear();
            transcript_.clear();
            light_session_.clear();
            light_transcript_.clear();
            print("The next task starts a fresh session (with .llm-memory.md and the repository map).");
        } else if (cmd == "/compact") {
            std::lock_guard<std::recursive_mutex> lk(mem_mu_);
            pipeline::write_checkpoint(repo_, mem_, "Continue queued work");
            session_.clear();
            transcript_.clear();
            light_session_.clear();
            light_transcript_.clear();
            print(green("Wrote the .llm-memory.md checkpoint; the next task starts a fresh session."));
        } else if (cmd == "/sessions" || cmd == "/history") {
            const auto list = sessions();
            const auto [sub, which] = head_rest(arg);
            if (sub == "delete") {
                if (is_number(which) && std::stoul(which) >= 1 && std::stoul(which) <= list.size())
                    delete_session(list[std::stoul(which) - 1]);
                else print("Usage: /sessions delete <N from /sessions>");
                return;
            }
            if (list.empty()) print("No earlier sessions.");
            else print("Earlier sessions (/resume N [next prompt] joins one, /sessions delete N deletes one):");
            for (size_t i = 0; i < list.size(); ++i) {
                const auto [task, n] = session_info(list[i]);
                const bool active = list[i] == transcript_ || list[i] == light_transcript_;
                print("  [" + std::to_string(i + 1) + "] " + to_s(list[i].stem()) + " | " + std::to_string(n) +
                      " messages | " + task + (active ? cyan(" *active*") : ""));
            }
            open_picker(list);
        } else if (cmd == "/resume") {
            resume(arg);
        } else if (cmd == "/continue") {
            continue_saved();
        } else if (cmd == "/forget") {
            forget_saved();
        } else if (cmd == "/contract") {
            self_cmd("contract", {"contract", "--dir", to_s(repo_)});
        } else if (cmd == "/repo") {
            switch_repo(arg);
        } else if (cmd == "/cd") {
            cd(arg);
        } else if (cmd == "/ls") {
            ls(arg);
        } else if (cmd == "/find") {
            if (arg.empty()) {
                print("Usage: /find <part of a file name>   (or type @part and press Tab in a prompt)");
                return;
            }
            const auto hits = lineedit::fuzzy_files(arg, files(true), 40);
            if (hits.empty()) print(dim("no match"));
            for (const auto & h : hits) print("  " + h);
        } else if (cmd == "/vault") {
            vault_command(arg);
        } else if (cmd == "/repos") {
            const auto list = recent_repos();
            for (size_t i = 0; i < list.size(); ++i)
                print("  [" + std::to_string(i + 1) + "] " + to_s(list[i]) + (list[i] == repo_ ? cyan(" *current*") : ""));
            print(dim("Switch with /repo <N|name|path>"));
        } else if (cmd == "/probe") {
            const auto parts = split_args(arg);
            if (parts.empty()) {
                print("Usage: /probe <exe> [stdin script, e.g. \"1\\nq\\n\"]");
                return;
            }
            self_cmd("probe", {"probe", parts[0], "--stdin", parts.size() > 1 ? parts[1] : "q\\n", "--dir", to_s(repo_)});
        } else if (cmd == "/status") {
            status();
        } else if (cmd == "/tasks") {
            std::deque<stage> q;
            {
                std::lock_guard<std::mutex> lk(q_mu_);
                q = queue_;
            }
            print("Queued tasks (" + std::to_string(q.size()) + "):");
            for (size_t i = 0; i < q.size(); ++i)
                print("  [" + std::to_string(i + 1) + "] " + q[i].title + ": " + first_line(q[i].task, 70));
        } else if (cmd == "/drop") {
            std::optional<stage> removed;
            {
                std::lock_guard<std::mutex> lk(q_mu_);
                if (is_number(arg) && std::stoul(arg) >= 1 && std::stoul(arg) <= queue_.size()) {
                    removed = queue_[std::stoul(arg) - 1];
                    queue_.erase(queue_.begin() + long(std::stoul(arg) - 1));
                }
            }
            if (removed) save_resume();
            print(removed ? "Removed task [" + arg + "]: " + removed->title : std::string("Usage: /drop <task number>"));
        } else if (cmd == "/clear") {
            {
                std::lock_guard<std::mutex> lk(q_mu_);
                queue_.clear();
            }
            save_resume();
            print("Cleared the task queue.");
        } else if (cmd == "/steer" || cmd == "/ask") {
            if (arg.empty()) {
                print("Usage: " + cmd + " <message for the worker>");
                return;
            }
            if (busy_) {
                {
                    std::lock_guard<std::mutex> lk(q_mu_);
                    steer_ += (steer_.empty() ? "" : "\n") + arg;
                }
                print(cyan("\xE2\x87\x84 The worker gets this message after its current step."));
            } else {
                enqueue("Interactive Question / Step", arg, true);
                print(cyan("+ Queued as the next step (the worker was idle)."));
            }
        } else if (cmd == "/interrupt") {
            if (arg.empty()) {
                print("Usage: /interrupt <instruction>");
                return;
            }
            enqueue("Interrupted Priority Task", arg, true);
            if (busy_) {
                print(yellow("\xE2\x9A\xA1 Stopping the current step; the worker turns to this task."));
                abort_ = true;
            }
        } else if (cmd == "/pipeline") {
            if (arg.empty()) {
                print("Usage: /pipeline <feature or milestone goal>");
                return;
            }
            std::lock_guard<std::recursive_mutex> lk(mem_mu_);
            if (arg != mem_.goal) new_goal(arg);
            else mem_.goal_base = pipeline::head(repo_);
            if (!busy_ && !session_.empty()) {  // stage 1 starts in a fresh session
                pipeline::write_checkpoint(repo_, mem_, "Stage 1/4: Explore & Architecture Plan");
                session_.clear();
                transcript_.clear();
            }
            const auto stages = pipeline::pipeline_stages(arg);
            for (const auto & s : stages) enqueue(s.title, s.task);
            save_state();
            print(cyan("+ Queued " + std::to_string(stages.size()) + " pipeline stages for: " + arg));
        } else if (cmd == "/map") {
            self_cmd("map", {"map", to_s(repo_)}, 400);
        } else if (cmd == "/slice") {
            const auto parts = split_args(arg);
            if (parts.size() < 2) {
                print("Usage: /slice <file> <symbol or start:end>");
                return;
            }
            print(repo::slice(repo_, parts[0], parts[1]));
        } else if (cmd == "/shader") {
            self_cmd("shader", {"shader", arg.empty() ? to_s(repo_) : to_s(resolve_dir(arg, repo_))});
        } else if (cmd == "/verify") {
            std::vector<std::string> a = {"verify", to_s(repo_)};
            for (const auto & x : split_args(arg)) a.push_back(x);
            self_cmd("verify", a);
        } else if (cmd == "/render") {
            const auto [exe, question] = head_rest(arg);
            std::vector<std::string> a = {"render", to_s(repo_)};
            if (!exe.empty()) a.insert(a.end(), {"--exe", exe});
            if (!question.empty()) a.insert(a.end(), {"--inspect", question});
            self_cmd("render", a);
        } else if (cmd == "/shot") {
            const auto parts = split_args(arg);
            if (parts.empty()) {
                print("Usage: /shot <window title> [question]   (llm win list shows the titles)");
                return;
            }
            std::vector<std::string> a = {"shot", parts[0]};
            if (parts.size() > 1) {
                std::string q;
                for (size_t i = 1; i < parts.size(); ++i) q += (i > 1 ? " " : "") + parts[i];
                a.insert(a.end(), {"--inspect", q});
            }
            self_cmd("shot", a);
        } else if (cmd == "/web" || cmd == "/search") {
            if (arg.empty()) {
                print("Usage: " + cmd + " <search query>");
                return;
            }
            self_cmd("web search", {"web", "search", arg}, 200);
        } else if (cmd == "/lib") {
            if (arg.empty()) {
                print("Usage: /lib <package or owner/repo>");
                return;
            }
            self_cmd("web lib", {"web", "lib", arg});
        } else if (cmd == "/fetch") {
            const auto parts = split_args(arg);
            if (parts.empty()) {
                print("Usage: /fetch <url> [focus keywords]");
                return;
            }
            std::vector<std::string> a = {"web", "fetch", parts[0]};
            if (parts.size() > 1) {
                std::string q;
                for (size_t i = 1; i < parts.size(); ++i) q += (i > 1 ? " " : "") + parts[i];
                a.insert(a.end(), {"--query", q});
            }
            self_cmd("web fetch", a, 200);
        } else if (cmd == "/profile") {
            print("The native llm picks the engine settings from the hardware; choose a model with `llm tui --model NAME` "
                  "(`llm models` lists them).");
        } else {
            print(yellow("Unknown command: " + cmd + " (/help lists the commands)"));
        }
    }

    options opt_;
    backend be_;
    perm::policy policy_;

    std::recursive_mutex ui_mu_;  // terminal output and the editor
    std::unique_ptr<lineedit::editor> ed_;
    std::unique_ptr<lineedit::vocabulary> vocab_;
    std::vector<std::string> history_;
    bool tty_ = false, color_ = false, links_ = false;
    int area_drawn_ = 0;               // lines drawn above the prompt line
    // The options of a waiting question in those lines: the index of the first one and how many (0: none shown).
    int area_opts_at_ = 0, area_opts_n_ = 0;
    // The session list in those lines (after /sessions): its rows, where they start and how many show, and the first
    // column of the two buttons in a row (1-based).
    struct pick_row {
        fs::path path;
        std::string text;
        bool current = false;  // the active session: no buttons
    };
    std::vector<pick_row> picker_;
    int picker_at_ = 0, picker_n_ = 0, join_col_ = 0, delete_col_ = 0;
    bool mouse_ok_ = false;            // a click on an option answers; LLM_MOUSE=0 turns it off
    bool hints_ = false;               // the key hint line above the prompt; LLM_HINTS=0 turns it off
    double last_esc_ = 0;              // UI thread: a second Esc within 1 s also stops endless mode
    std::atomic<int> drawn_cols_{0};   // the width of the last draw
    std::string last_title_;
    bool notify_ = false, osc777_ = false;  // notifications, progress and focus reports; which notification sequence
    std::string notify_cmd_;                // LLM_NOTIFY_CMD
    int progress_state_ = -1, progress_pct_ = 0;  // the last progress sent (ui_mu_)
    double progress_t_ = 0;
    std::atomic<bool> focused_{true};  // a terminal without focus reports counts as always in focus
    double away_since_ = 0;            // UI thread
    std::filesystem::path vault_;  // the Obsidian vault; empty: none
    std::string vault_error_;      // why there is none
    std::atomic<bool> vault_on_{false};  // a task note and a review-area sync after each task
    std::atomic<bool> vault_warned_{false};  // the "not a git repository" line was shown
    std::atomic<int> vault_running_{0};      // /vault commands on aux threads
    std::mutex vault_mu_;

    std::mutex files_mu_;
    std::vector<std::string> files_;
    std::atomic<bool> files_loaded_{false};

    std::mutex q_mu_;  // the queue and the status the prompt shows
    std::condition_variable wake_, idle_;
    std::deque<stage> queue_;
    std::string steer_;
    // A worker question: the next typed line (or /answer) is the answer. An /answer typed before the question waits
    // in early_answers_.
    std::condition_variable answer_cv_;
    bool ask_mode_ = false, awaiting_ = false, answered_ = false;
    std::string answer_;
    std::deque<std::string> early_answers_;
    std::string stage_, action_, active_effort_ = "medium";
    std::string active_model_;  // short name of the model that runs the task
    std::string gen_, last_gen_;  // the generator a running command uses ("image FLUX 3 Klein"), and the last one
    int turns_ = 0, budget_ = 0;
    double busy_t0_ = 0;
    std::atomic<int> spin_{0};
    double awaiting_t0_ = 0;
    std::vector<std::string> question_opts_;  // the options of the question that waits
    // Unfinished work across TUI runs (q_mu_): what the last TUI left and /continue has not taken yet, and the step
    // that runs now. resume_mu_ orders the writes of the file.
    std::vector<tui_status::saved_task> saved_;
    std::optional<tui_status::saved_task> running_saved_;
    std::mutex resume_mu_;
    std::atomic<bool> resume_foreign_warned_{false};  // said once per repository that another TUI owns the file
    // The plan band: the steps finished in this batch (a batch ends when the queue is empty).
    std::vector<tui_status::plan_item> plan_done_;
    bool batch_idle_ = true;
    bool error_ = false;  // the last step failed or stopped: the taskbar shows an error until the next step
    // Time estimates: this repository's history by kind, and the minutes of each turn of this session.
    std::map<std::string, std::vector<tui_status::sample>> hist_;
    std::vector<double> turn_minutes_;
    double turn_t0_ = 0;
    tui_status::read_stats read_[2];  // the main model and the helper; worker thread only
    struct event {
        double t;
        char kind;  // 'd' done, 'c' commit, 'f' failed or stopped
        std::string text;
    };
    std::vector<event> events_;
    std::vector<long> notify_pids_;

    std::atomic<bool> quit_{false}, abort_{false}, shell_stop_{false}, busy_{false}, endless_{false};
    std::atomic<int> aux_running_{0};

    fs::path repo_, shell_cwd_;
    std::string effort_mode_ = "auto";
    std::recursive_mutex mem_mu_;  // mem_: the worker's bookkeeping and the commands that set a goal
    pipeline::memory_state mem_;
    bool vulkan_ = false;
    std::string session_;
    fs::path transcript_;
    // The helper model's own conversation: its context is short, and the main session keeps its prompt cache.
    std::string light_session_;
    fs::path light_transcript_;
    std::set<std::string> light_tasks_;  // "Continue ..." titles of tasks that run on the helper
    std::map<std::string, bool> verify_known_;  // source hash -> verify result
    std::map<std::string, int> retries_;
    std::map<std::string, std::pair<int, std::string>> extension_;
    std::map<std::string, int> continued_;  // task title (without "Continue ") -> continuations after running out of turns
    std::map<std::string, std::string> blocker_;  // task title -> the failing command its last run ended on
    int worker_tasks_ = 0;  // tasks that the worker added with TASK: lines in this TUI
    int noop_streak_ = 0;
    std::string clean_sweep_hash_;
    std::vector<std::string> recent_hashes_;

    std::thread worker_, ticker_;
    std::vector<std::thread> aux_;
};

}  // namespace

int run(const options & opt, const backend & be) { return app(opt, be).run(); }

}  // namespace llm::tui
