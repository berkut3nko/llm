#pragma once
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

// The goals and the backlog of a project, as notes in the Obsidian vault.
//   <vault>/llm/<project>/<project> goals.md     the user's goals and the unattended-work settings
//   <vault>/llm/<project>/<project> backlog.md   the work items; the user and llm both write it
// A backlog is edited in Obsidian while llm writes it. Every write reads the file again, changes only the lines of the
// items it is about, and keeps every other line byte for byte.
namespace llm::backlog {

struct goals {
    std::filesystem::path repo;
    bool on = true;           // auto: on|off
    int priority = 5;         // 1 (first) to 9
    bool approve_all = false; // approve: all (an item the model proposed runs without the user's tick)
    int daily_turns = 400;    // model turns the project may use in one calendar day
    std::string body;         // the note below its front matter
};

struct item {
    std::string id, title;
    std::string state;   // proposed, ready, running, done, blocked, dropped
    std::string check;   // shell command; exit code 0 means done. Empty: no check
    std::string source;  // user, or ladder/<step>
    std::string why;
    std::string question;  // "Q-<item number>-<n> <text>", in state blocked
    std::vector<std::string> options;
    std::vector<std::string> answers;     // "<date>: <text>"
    std::vector<std::string> user_lines;  // the user's own indented lines below the item
    std::string done;                     // "<date> commit <hash>"
    int tries = 0;
    bool ticked = false;  // the checkbox as the file has it
};

struct project {
    std::string name;    // the folder name below <vault>/llm
    std::string folder;  // "llm/<name>", relative to the vault
    goals g;
};

std::filesystem::path goals_path(const std::filesystem::path & vault, const project & p);
std::filesystem::path backlog_path(const std::filesystem::path & vault, const project & p);

// Every project that has a goals note, by priority and then by name. A goals note without a repository folder that
// exists is skipped and named in *warnings (one line each).
std::vector<project> projects(const std::filesystem::path & vault, std::string * warnings);

// Makes the goals note and the backlog note of `repo` when they do not exist; notes that exist stay as they are.
// Returns the project; its name is empty and *error is set on failure.
project add(const std::filesystem::path & vault, const std::filesystem::path & repo, int priority, std::string * error);

// The items of the project. An item that the user wrote without an ID gets one, and the file is written then.
std::vector<item> load(const std::filesystem::path & vault, const project & p, std::string * error);

// Applies `change` to the item with this ID, read fresh from the file, and writes the file. False when the item is
// gone or the file kept changing.
bool update(const std::filesystem::path & vault, const project & p, const std::string & id,
            const std::function<void(item &)> & change, std::string * error);

// Adds an item at the end of the item list. Its ID is chosen here. Returns the ID, empty on failure.
std::string append(const std::filesystem::path & vault, const project & p, item it, std::string * error);

// The first item in state ready that has a check, in file order.
std::optional<item> next_ready(const std::vector<item> & items);

// The text of an item for the worker: the title and the user's own lines.
std::string item_text(const item & it);

// The branch that new work goes back to: the one origin/HEAD names when it exists here, else main, else master, else
// the branch that is checked out. Empty when the repository has no commit. `tip` (optional) gets the output of
// `git rev-parse --verify --quiet refs/heads/<branch>`, trimmed: the commit of the branch, without one more git start.
std::string default_branch(const std::filesystem::path & repo, std::string * tip = nullptr);

}  // namespace llm::backlog
