#pragma once
#include "pipeline.h"

#include <atomic>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

// llm tui: a prompt at the bottom of the terminal, output printed above it into the terminal's own scrollback. Typed
// lines are tasks for the agent, which runs them one at a time on a worker thread while the prompt stays usable.
// /pipeline runs a goal in 4 stages, endless mode sweeps the repository in 5 phases, and after each step the harness
// checks the work itself (verify gate, contract gate) and commits or rolls back with git.
namespace llm::tui {

struct backend {
    std::filesystem::path self;  // this llm executable: verify and the tool commands run as its subcommands
    std::string model;           // the model's name, for the banner
    // One request to the model: OpenAI chat body in, response JSON out. stop ends it early. False and the error text
    // on failure.
    std::function<bool(const std::string & body, const std::atomic<bool> & stop, std::string & out)> complete;
    // The helper model for operate tasks (run, launch, screenshot), in a session of its own. Empty: the main model.
    std::string light_model;
    std::function<bool(const std::string & body, const std::atomic<bool> & stop, std::string & out)> light;
};

struct options {
    std::filesystem::path repo;
    std::string effort;      // auto, low, medium or high; empty: what this repository used last (auto at first)
    bool endless = false;
    bool ask = false;        // the worker may ask the user questions (/auto switches it off and on)
    int max_turns = 28;      // the base turn budget; stages take a share of it
    // A task's context is cleared with a handoff note at this many tokens (0: never). Decode at 48K is about half the
    // speed at 1K on Qwen3.8 (a smaller value on the helper, whose context is 64K).
    long compact_tokens = 48000;
    bool cool_down = true;   // pause 15 minutes when the decode speed falls (heat): --no-cool-down turns it off
    std::vector<pipeline::stage> initial;  // queued at the start (--task-file, --pipeline)
    std::string vault;       // --vault: an Obsidian vault path or name, "off" for none; empty: vault::find's default
    bool resume = false;     // --continue: go on with the work that the last TUI in this repository left
};

int run(const options & opt, const backend & be);

}  // namespace llm::tui
