#pragma once
#include <atomic>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

// The supervisor of unattended work. It picks a backlog item, lets a child `llm tui`
// do it in a linked git worktree on the branch llm/auto, runs the item's check command itself, and keeps the work
// only when the check passes. The user's checkout, the default branch and every remote are never touched.
namespace llm::supervisor {

struct options {
    std::filesystem::path self;   // this llm executable: the children and the checks use it
    std::filesystem::path vault;  // the Obsidian vault with the goals and backlog notes
    bool once = false;            // one item, then exit
    bool dry_run = false;         // print what would run, start nothing
    std::string project;          // only this project (folder name, any letter case)
    std::string until;            // HH:MM: stop at this time (the next one when it has passed)
    std::string report_at;        // HH:MM: write the daily note once a day at this time
    int item_timeout_s = 7200;    // wall-clock limit of one item
    std::string script_model;     // tests: the answers of a scripted model, given to every child
    std::string script_requests;  // tests: the answers to the supervisor's own model requests
    std::string steps;            // the idle-work steps to run, comma separated; empty: all (repair, review, docs, tests, propose)
    // One request to a model without tools: the OpenAI chat body in, the response JSON out. light: the helper model.
    std::function<bool(bool light, const std::string & body, std::string & out)> model;
    bool have_light = false;      // a helper model is installed (the review step needs it)
};

// Runs until it is stopped, `until` passes, or (with `once`) one item is done. Returns the process exit code: 0 after a
// normal end, 1 when another supervisor runs, 2 when it must not start (no vault, a permission class that is not
// allowed for unattended work).
int run(const options & opt, const std::atomic<bool> & interrupted);

// The folder of a project's worktree: <state>/auto/worktrees/<project name>.
std::filesystem::path worktree_dir(const std::string & project);

// The "why" text of a backlog item for card `number` of a task pack: "card N of <path>". When the item runs, the
// worker's task holds that card, read from the pack at that time.
std::string card_why(const std::filesystem::path & pack, int number);

// The path of the control socket.
std::filesystem::path control_socket();

// One request to a running supervisor (status, pause, resume, stop, stop_now). The reply line, or empty when none runs.
std::string request(const std::string & op);

}  // namespace llm::supervisor
