#pragma once
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

// What llm did and what it asks: the run records of every task (the user's TUI tasks and the unattended ones) and
// the daily note in the vault that is built from them.
//   <state>/auto/runs.jsonl     one JSON line per finished run; only appended
//   <vault>/llm/daily/<date>.md the day's note: questions, proposed items, work to merge, numbers
// The note is built from facts: run records, backlogs and git. No model writes it.
namespace llm::daily {

struct run_record {
    std::string time;     // local time, "YYYY-MM-DDTHH:MM:SS"
    std::string run;      // LLM_RUN_ID of an unattended run; empty for a task of the user
    std::string source;   // tui, auto or supervisor
    std::string project;  // the folder name below <vault>/llm
    std::string repo, worktree, branch;
    std::string item, title;
    // From the TUI: finished, incomplete, continues, stopped. From the supervisor: accepted, check_failed, rejected,
    // question, timeout, crashed, started, stopped.
    std::string outcome;
    std::string model, effort;
    int turns = 0, budget = 0;
    long long seconds = 0;
    std::string head_before, head_after;
    std::string verify;  // pass, fail or not_run
    std::string report, check_tail;
    std::string step;  // the idle-work step of a supervisor line
};

// Where the records are kept: <state folder>/auto/runs.jsonl.
std::filesystem::path runs_file();

// Local time as the records write it, and the local date.
std::string now_iso();
std::string today();

// Adds one record. The line is built first and written with one call; a long report is cut so that the line stays
// below 8 KB.
void append_run(const run_record & r);

// The records of one local date ("YYYY-MM-DD"), in file order. A line that is not valid JSON is skipped.
std::vector<run_record> runs_on(const std::string & date);

// Every record in the file, in file order.
std::vector<run_record> runs_all();

// The same records without a copy. The process keeps them parsed and reads only what was appended since the last call.
// Do not keep the pointer longer than one pass: a later call that sees new lines copies the vector while it is held.
std::shared_ptr<const std::vector<run_record>> runs_shared();

// What the supervisor did in the last `days` days, as plain text: items tried and accepted, pass rate, first-try rate,
// questions, turns for each accepted item, model time and idle share, per project, in total and per model. `project`
// limits the numbers to one project (folder name); empty: all.
std::string stats(int days, const std::string & project);

// Writes <vault>/llm/daily/<date>.md and keeps what the user typed in the note that is there: ticked options, the text
// after "answer:", ticked proposals. An item without a check command gets a question here. Returns the path of the
// note relative to the vault; empty and *error on failure.
std::string write(const std::filesystem::path & vault, const std::string & date, std::string * error);

// Applies the answers and the ticked proposals of the daily notes of today and the 6 days before to the backlogs.
// Returns one line for each change.
std::vector<std::string> take_answers(const std::filesystem::path & vault);

}  // namespace llm::daily
