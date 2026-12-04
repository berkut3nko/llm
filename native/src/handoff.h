#pragma once
#include <filesystem>
#include <string>

// The handoff note: what a worker keeps when its context is cleared (a compact) or when its turns end. The model
// writes a short JSON reply; the harness checks it, cuts it, and adds the facts that it knows itself.
namespace llm::handoff {

constexpr size_t DONE_MAX = 8;
constexpr size_t FACTS_MAX = 10;
constexpr size_t DECISIONS_MAX = 5;
constexpr size_t READ_FIRST_MAX = 8;
constexpr size_t ITEM_CHARS_MAX = 200;

// What the harness knows when a context ends.
struct facts {
    std::string changes;       // changed files from git, see changes()
    std::string last_command;  // the last Bash command of the run, empty when none
    std::string last_tail;     // the end of its output
    bool last_ok = true;
    int turns = 0;
    int max_turns = 0;
    int compacts = 0;          // compacts before this one
};

// The message that asks the model for its part of the note. `end`: the run used its turns; else the context is full
// (about `tokens` tokens).
std::string request(bool end, long tokens);

// The note: the model's JSON reply, checked and cut, then the harness facts. A reply that is not JSON keeps its first
// 1500 characters as text.
std::string note(const std::string & reply, const facts & f, bool end);

// `git status --short` of the repository and of each changed submodule (paths prefixed), then the diff size; at most
// 40 lines. Empty outside a git repository.
std::string changes(const std::filesystem::path & repo);

}  // namespace llm::handoff
