#pragma once
#include <cstddef>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

// The parts of the TUI status that need no terminal: step kinds, the time history and its estimates, the plan band
// text, the notification and progress sequences, and the recap. tui.cpp decides when to show or send them.
namespace llm::tui_status {

// ---- time estimates: measured ranges per step kind and repository, never the model's guess

// The kind of a task title for its time history: "stage1".."stage4", "endless1".."endless5", "fix" or "task".
// Empty for a continuation: its time is not a step of its own.
std::string kind_of(const std::string & title);
// "stage 2", "endless phase 3", "fix task", "task".
std::string kind_label(const std::string & kind);

struct sample {
    double minutes = 0;
    int turns = 0;
};

constexpr size_t HISTORY_LINES = 200;  // per repository file
constexpr size_t MIN_TURN_SAMPLES = 3; // session turns before the turn-budget bound is shown
constexpr size_t MIN_LONGER_RUNS = 3;  // history runs before "longer than usual" is shown

// The history file of one repository: <state>/estimates/<folder>-<hash>.jsonl, one finished step per line.
std::filesystem::path history_file(const std::filesystem::path & repo);
// All kinds of one file, oldest first.
std::map<std::string, std::vector<sample>> load_history(const std::filesystem::path & file);
// Adds one finished step and keeps the last HISTORY_LINES lines.
void append_history(const std::filesystem::path & file, const std::string & kind, const sample & s);

// The p-th percentile (0-100), linear between the two nearest values; 0 for no values.
double percentile(std::vector<double> v, double p);

struct estimate {
    int runs = 0;                               // history runs of this kind; 0: no range
    double p25 = 0, p50 = 0, p75 = 0, p90 = 0;  // minutes
    double upper = -1;                          // minutes from the start that the turn budget allows; -1: unknown
    bool longer = false;                        // past the 90th percentile of its history
};

// elapsed_min: the step so far. turns_left: the budget minus the turns used. turn_minutes: the minutes of each turn
// of this session.
estimate estimate_for(const std::vector<sample> & history, double elapsed_min, int turns_left,
                      const std::vector<double> & turn_minutes);

// "stage 2: 06:12 so far · usually 6-11 min (8 runs) · at most 21 min (turn budget) · pipeline ~25-40 min".
// pipe_lo < 0: no pipeline part.
std::string time_line(const std::string & kind, double elapsed_s, const estimate & e, double pipe_lo, double pipe_hi);

// ---- the prompt that a request reads: at 30 to 80 tokens per second a long tool result or a fresh session takes
// minutes before the model writes anything, and the user must see why nothing happens

// What the engine reported for the last requests of one model. tokens_per_s is 0 until one request read enough.
struct read_stats {
    size_t body_chars = 0;         // the last request body; the next request reads what it has more
    double chars_per_token = 3.6;  // request body characters per prompt token
    double tokens_per_s = 0;
};

constexpr double READ_NOTE_TOKENS = 1500;  // a shorter read is over in seconds: no note

// The tokens that a request with this body will read: what the body has more than the last one, or all of it when
// it is shorter (a fresh session).
double read_tokens(const read_stats & rs, size_t body_chars);
// Takes the engine's timings (prompt_n, cache_n, prompt_per_second) from a response.
void learn_read(read_stats & rs, size_t body_chars, const std::string & response_json);
// "reading ~12.4K new tokens (about 3:10), then writing"; without the time when the speed is not known yet.
std::string reading_text(double tokens, double tokens_per_s);

// ---- plan band

enum class mark { waiting, running, done, failed };

struct plan_item {
    std::string title;
    mark state = mark::waiting;
};

// A short name for a title: "Stage 2/4: Implementation" -> "2 Implementation".
std::string plan_label(const std::string & title);
// Every item with its mark in at most cols columns, else the short form "step 2/4: X -> next: Y (2 done)".
std::string plan_band(const std::vector<plan_item> & items, int cols);
// The percent of pipeline stages done, -1 when no item is a pipeline stage.
int pipeline_percent(const std::vector<plan_item> & items);

// ---- terminal sequences, as strings: the caller writes them only to a terminal

// Taskbar and tab progress (OSC 9;4). state: 0 none, 1 percent, 2 error, 3 indeterminate, 4 paused.
std::string progress_seq(int state, int percent);
// A desktop notification: OSC 777 notify (VTE, foot, rxvt) or OSC 9 (Windows Terminal, iTerm2, kitty, WezTerm).
std::string notify_seq(const std::string & title, const std::string & body, bool osc777);
bool prefers_osc777();
std::string title_seq(const std::string & text);
// The event as one JSON line for the notify command: {"event", "repo", "text", "time"}.
std::string event_json(const std::string & event, const std::string & repo, const std::string & text);

// ---- recap after the user was away

struct recap_input {
    double away_s = 0;
    std::vector<std::string> done;      // titles finished while away
    int commits = 0;
    std::vector<std::string> failures;  // titles that failed or stopped while away
    int questions = 0;                  // questions that wait now
    std::string now;                    // the running step with its time line, or ""
};

std::vector<std::string> recap_lines(const recap_input & r);

// ---- key hints: what works now, so that nobody must remember the keys

enum class ui_state { idle, busy, question, sessions };

// The hint line above the prompt for this state.
std::string hint_text(ui_state s, bool endless);

struct help_line {
    std::string text;
    bool now = true;  // false: it does not work in this state; the text then says when it does
};

// The help of this state (the `?` key): what works now, then what does not and why.
std::vector<help_line> help_lines(ui_state s, bool endless, bool saved_work);

// ---- unfinished work: what the next llm tui can continue after the console closed or the TUI ended mid-task

struct saved_task {
    std::string title, task;
    bool interrupted = false;  // it was running; else it waited in the queue
    std::string transcript;    // an interrupted task: the file of its conversation
    int turns = 0, budget = 0; // an interrupted task: the turns it used of its budget
    std::string effort;
    bool light = false;        // it ran on the helper model
    bool clean_start = false;  // the tree was clean when it started: its changes can go into a WIP commit
};

constexpr int CONTINUE_TURNS_MIN = 8;  // a task that stopped near the end of its budget still gets room to finish

// <state>/resume/<folder>-<hash>.json, one file per repository.
std::filesystem::path resume_file(const std::filesystem::path & repo);
// The saved tasks in their order (interrupted ones first), and when they were saved (unix seconds). Empty when the
// file is missing or unreadable.
std::vector<saved_task> load_saved(const std::filesystem::path & file, double * saved_at);
// Writes the tasks (through a temporary file) with the id of the TUI process that owns them, or removes the file when
// there are none.
void write_saved(const std::filesystem::path & file, const std::vector<saved_task> & tasks, long owner_pid);
// The process id that wrote the file; 0 when the file is missing or has none.
long saved_owner(const std::filesystem::path & file);
// The turns a continued task gets: what was left of its budget, at least CONTINUE_TURNS_MIN.
int continue_turns(const saved_task & t);
// The message that continues an interrupted task: what happened, what to check first, and the task word for word.
std::string continue_text(const saved_task & t);
// A transcript (one JSON message per line) as a JSON message array for a session. A conversation that ends in a tool
// call without all its results (the process ended during the call) loses that open end: the chat template refuses
// it. *messages: the count; 0 when the file is missing or empty.
std::string load_conversation(const std::filesystem::path & transcript, size_t * messages);

// ---- the chat history that /continue and /resume show before the conversation goes on

struct history_item {
    enum kind_t { user, assistant, call, result } kind = user;
    std::string text;  // user: the task part of the message; assistant: its words; call: the arguments; result: output
    std::string tool;  // call: the tool name
    bool ok = true;    // result: false when the tool reported an error
};

constexpr size_t HISTORY_ITEMS_MAX = 80;  // older items are counted, not shown

// The items of a transcript (one JSON message per line), oldest first: no system prompt and no reasoning. A user
// message shows the part after its last "TASK:" line, when it has one (the part before is repository context). A
// result takes its ok from the {"meta":{"tool",...,"ok"}} line before it. *skipped: the count of older items left out
// to keep to max_items.
std::vector<history_item> history_items(const std::filesystem::path & transcript, size_t max_items, size_t * skipped);

}  // namespace llm::tui_status
