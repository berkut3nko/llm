#pragma once
#include "check.h"

#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// What the TUI decides around each agent task, without a terminal: the turn budget and effort of a stage, the
// pipeline and endless stages, the verify gate and the contract gate (the harness checks the work itself), git
// checkpoints and rollbacks that never touch the user's own uncommitted work, and the memory checkpoint that carries
// a goal across fresh sessions.
namespace llm::pipeline {

struct stage {
    std::string title;
    std::string task;
};

inline constexpr int OPERATE_TURNS = 8;
inline constexpr int CONTRACT_FIX_TRIES = 2;
inline constexpr int CRITERION_TIMEOUT_S = 600;
inline constexpr int VERIFY_TIMEOUT_S = 1800;
inline constexpr const char * CONTINUE_PREFIX = "Continue ";
inline constexpr int CONTINUE_MAX = 3;  // continuations of one task that ran out of turns

// "high" for design and debugging words (plan, architecture, debug, refactor, ...), else "medium". Never "low".
std::string infer_task_effort(const std::string & task);

// A task that only operates the project (run, screenshot, close, show) and asks for no change, build or investigation.
bool is_operate_task(const std::string & task);

// A task about the documentation (docs, Markdown, README, diagrams, an Obsidian vault): the worker then needs a map of
// the Markdown files more than a map of the code.
bool is_docs_task(const std::string & task);

// The turn budget and effort of a stage or task. effort_mode: auto, low, medium or high.
std::pair<int, std::string> stage_policy(const std::string & title, int base_max_turns, const std::string & effort_mode,
                                         const std::string & task);

std::string escalate_effort(const std::string & effort);

inline constexpr int QUESTION_TURNS = 10;

// The router's choice for one task: which model, how many turns, which effort, and why (shown to the user).
struct route {
    bool light = false;  // the helper model; false: the main model
    int turns = 0;
    std::string effort;
    std::string why;
};

// A short question about the code or the system that asks for no change: "where is X defined?", "list the targets".
bool is_question(const std::string & task);

// A change small enough for the helper model: at most 600 characters, at most 1 named file, no design or debugging
// cue, and no cue of work across many places or of a cause still to find ("all", "across", "why", "crash").
bool is_small_change(const std::string & task);

// Routes a TUI task by difficulty. The helper takes operate tasks, short questions, and small changes and docs tasks
// (is_small_change). The main model takes pipeline and endless stages, design and debugging, and larger changes. A
// forced effort of high, or a task that failed on the helper before (retried), keeps the main model. have_light: a
// helper model is installed.
route route_task(const std::string & title, int base_max_turns, const std::string & effort_mode, const std::string & task,
                 bool have_light, int retries);

// The generator model that a shell command runs, for the status line: "image FLUX 3 Klein" for `dx gen make
// concept ...`, "voice Qwen3-TTS" for harness/tts.py, and so on. Empty for any other command. `dx gen wait` and
// `dx gen redo` return `last`, the label of the job made before.
std::string generator_of(const std::string & command, const std::string & last = "");

// The short model name for the status line: the part before the first '-' ("qwen3.8" for "qwen3.8-flash-next").
std::string short_model(const std::string & name);

// Routes `llm ask`: the helper answers light questions and small pieces of code (is_small_change) without thinking;
// a larger code request, a design or a diagnosis goes to the main model.
route route_question(const std::string & question, bool have_light);

// More turns and the effort for a task that used its whole budget without being stuck; nothing when it ends instead.
// failed_verify: the harness's verify failed after the task. A task always gets a first continuation (a large task can
// spend its first budget reading); a continuation gets another only when it changed the tree (changed) and the task
// has had fewer than CONTINUE_MAX (continuations: how many it had). Pipeline stages, endless phases and fix steps have
// their own ends.
std::optional<std::pair<int, std::string>> extension_for(const std::string & title, int budget, const std::string & effort,
                                                         int turns_used, bool finished, bool failed_verify, bool stuck,
                                                         const std::string & effort_mode, int continuations, bool changed);

// The 4 stages of /pipeline GOAL.
std::vector<stage> pipeline_stages(const std::string & goal);

// Stages from a file: blocks separated by a line "---"; the first line of a block names it.
std::vector<stage> parse_pipeline_file(const std::string & text);

// One "## Card N: title" section of a task pack.
struct card {
    int number = 0;
    std::string title;
    std::string body;  // the section with its heading, to the next "## " heading
};
// The cards of a task pack, in file order.
std::vector<card> split_cards(const std::string & text);
// The title of the task for 1 card: "<pack> card N: <title>" (pack: the file name without its extension).
std::string card_title(const std::string & pack, const card & c);
// The task text for 1 card of the pack at `pack_path`: do only this card; the card's section follows.
std::string card_task(const std::filesystem::path & pack_path, const card & c);
// For a card title: the goal that all cards of its pack share ("<pack>: all cards"); empty for any other title.
std::string pack_goal(const std::string & title);

// The 5 phases of endless mode: Vulkan and shader phases for a graphics repository, console phases otherwise.
const std::vector<stage> & endless_phases(bool vulkan);

// The repository has shader files or Vulkan calls in its C/C++ or CMake files.
bool repo_has_vulkan(const std::filesystem::path & repo);

// ---- git

std::string git(const std::filesystem::path & repo, const std::vector<std::string> & args, int * exit_code = nullptr);
bool is_git(const std::filesystem::path & repo);
std::string head(const std::filesystem::path & repo);

// Untracked, not ignored files that are not build outputs (main.exe, *.o, build/ do not count), repository-relative.
std::vector<std::string> untracked_sources(const std::filesystem::path & repo);

// No change to tracked files and no new source file. Build outputs do not count.
bool tree_clean(const std::filesystem::path & repo);

// Commits every change to tracked files and every new source file as "auto: LABEL". Only when the step started on a
// clean tree: the user's own uncommitted work is never committed. Returns the message line to show.
std::string checkpoint(const std::filesystem::path & repo, const std::string & label, bool started_clean);

// Resets to `commit` and removes the source files the step created. Only when the step started on a clean tree.
std::string rollback(const std::filesystem::path & repo, const std::string & commit, bool started_clean);

// Adds the harness's own files (.llm-memory.md, .scratch/, ...) to .git/info/exclude.
void exclude_own_files(const std::filesystem::path & repo);

// ---- verify gate

// True when `llm verify` recorded a PASS (.scratch/.last_verify_ok) after the newest change in the working tree.
bool stamp_fresh(const std::filesystem::path & repo);

struct verify_result {
    bool ok = false;
    bool ran = false;      // false: a fresh PASS was already recorded, or the run was stopped before it started
    bool stopped = false;
    std::string tail;      // the last lines of the output
};

// Runs `<self> verify REPO` unless a PASS was recorded after the last change. stop kills it (with its children).
verify_result verify_gate(const std::filesystem::path & self, const std::filesystem::path & repo,
                          const std::atomic<bool> & stop);

// ---- contract gate (the criteria are run by check::run_contract)

// The "Fix contract after ..." task for the failed criteria.
std::string contract_fix_task(const std::vector<check::criterion> & failed);

// The title of that task: one "Fix contract after" prefix, never two.
std::string contract_fix_title(const std::string & title);

// A pipeline stage, also as "Continue ...", "Fix verify after ..." or "Fix contract after ...".
bool is_pipeline_stage(const std::string & title);

// Stage 4 in any of those forms, or a contract fix: the steps after which the contract gate runs.
bool is_final_stage(const std::string & title);

// ---- memory checkpoint (.llm-memory.md)

struct memory_state {
    std::string goal;
    std::string goal_base;  // the commit when the goal started
    std::vector<std::string> completed;
    std::vector<std::string> blocked;
    std::string last_summary;
    std::string last_handoff;  // the last handoff note of a task (a compact or the end of its turns)
    int endless_phase = 0;
    std::string effort_mode = "auto";
};

// Writes .llm-memory.md: goal, completed steps (a repeated stage or phase only its latest entry), blocked items, the
// git changes since the goal started, the last summary, the next action and a repository map.
void write_checkpoint(const std::filesystem::path & repo, const memory_state & st, const std::string & next_step);
std::string read_memory(const std::filesystem::path & repo);

// .llm-tui-state.json: the goal and progress, so a restarted TUI goes on where it stopped.
void save_state(const std::filesystem::path & repo, const memory_state & st);
memory_state load_state(const std::filesystem::path & repo);

// A short hash of the working tree's git status and diff plus `extra`, for cycle detection.
std::string state_hash(const std::filesystem::path & repo, const std::string & extra);

// Removes .scratch/ after a finished pipeline or a clean sweep.
void cleanup_scratch(const std::filesystem::path & repo);

}  // namespace llm::pipeline
