#pragma once
#include <filesystem>
#include <string>
#include <vector>

// Obsidian vaults: the user's notes as a second brain, and a review area for the projects llm works on.
//
// A vault is a folder of Markdown notes. llm reads every note in it, and writes only below <vault>/llm/ unless a
// `note` command names another path. The review area of a project is <vault>/llm/<project>/:
//   <project>.md               overview: branch, head, review progress, recent commits and tasks
//   <project> review.md        a checklist of commits; ticks and indented notes under an item survive each sync
//   <project> working tree.md  the uncommitted changes
//   <project> memory.md, plan.md, contract.md   copies of the harness files when the repository has them
//   commits/<date> <hash> <subject>.md          one note per commit: message, files, diff
//   tasks/<date time> <title>.md                one note per TUI task: model, turns, outcome, report, commits
namespace llm::vault {

// The vaults Obsidian knows (its obsidian.json), the open one first, then the most recently opened.
std::vector<std::filesystem::path> known();

// The vault to use: `want` (the folder name of a known vault, an absolute path, or a folder with .obsidian in it),
// else $LLM_VAULT, else the first known vault. "off" (in want or in $LLM_VAULT) means none. Empty path when there is
// none; *error then says why.
std::filesystem::path find(const std::string & want, std::string * error);

// Notes that contain every word of `query` (letter case ignored, also for Cyrillic), best first: a word in the
// note's name counts more than one in its text. Each hit shows up to 3 matching lines.
std::string search(const std::filesystem::path & vault, const std::string & query, int max_results);

// A note's text. `note` is a path relative to the vault (".md" optional) or a note name as in a [[wiki link]]
// (a heading or alias part is ignored). Sets *error when no note or several notes fit.
std::string read(const std::filesystem::path & vault, const std::string & note, size_t max_chars, std::string * error);

// Writes a note at a path relative to the vault (".md" added when missing). Refuses a path that leaves the vault
// (also through a folder link), enters a dot folder, or has letters Windows does not allow. An existing note is
// changed only with append. Returns the path written, relative to the vault; empty and *error on refusal.
std::string write_note(const std::filesystem::path & vault, const std::string & note, const std::string & text,
                       bool append, std::string * error);

// The vault folder of a project's review area, relative to the vault: llm/<repository folder name>, with a short
// hash of the path added when another repository of the same folder name has it already.
std::string project_folder(const std::filesystem::path & vault, const std::filesystem::path & repo);

// Updates the review area of `repo` from its last `max_commits` commits and its working tree. Returns a one-line
// summary; *error is set when the repository is not a git repository, the vault is inside the repository, or the
// vault cannot be written.
std::string sync(const std::filesystem::path & vault, const std::filesystem::path & repo, int max_commits,
                 std::string * error);

inline constexpr const char * NO_COMMIT = "-";

struct task_record {
    std::string title, task, outcome, model, effort, report;
    int turns = 0, budget = 0;
    std::string head_before;  // HEAD when the task started (NO_COMMIT: none yet): the note links the commits since
};

// Writes the note of one finished, incomplete or stopped TUI task. Its commit links name the notes that sync writes;
// run sync after it, so the new commits and the task show in the overview.
// Returns the note's path relative to the vault, empty on failure.
std::string task_note(const std::filesystem::path & vault, const std::filesystem::path & repo, const task_record & t);

// The file name (without ".md") of the note that sync writes for a commit: its date, its short hash, its subject.
// `date` starts with YYYY-MM-DD.
std::string commit_note_stem(const std::string & date, const std::string & full_hash, const std::string & subject);

// Lowercase for matching: ASCII and the Cyrillic letters of Ukrainian and Russian. Exposed for tests.
std::string fold(const std::string & s);

}  // namespace llm::vault
