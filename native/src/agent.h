#pragma once
#include "permissions.h"

#include <atomic>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace llm::agent {

// How a run ended. Only `done` means the model finished by itself; everything else is reported as not finished.
enum class stop_reason { done, turn_limit, output_limit, stuck, stopped, failure };
const char * name_of(stop_reason r);

struct options {
    std::filesystem::path repo;
    std::string task;
    std::string effort = "medium";  // low: no thinking; medium/high: think on new instructions and after failures
    int max_turns = 28;
    int max_output_tokens = 8192;
    // Text that takes the place of the file list in the first message (the TUI sends its repository map and memory).
    std::string context;
    // The messages of an earlier run as a JSON array. When not empty, the run continues that conversation and the task
    // is the next user message. Holds the conversation when the run ends.
    std::string * session = nullptr;
    // A transcript to append to (a continued session); empty: a new file in the state folder.
    std::filesystem::path transcript;
    // When the context reaches this many tokens, the model writes a handoff note and the run goes on in a fresh
    // context: the system prompt, the first message and the note. 0: never.
    long compact_tokens = 0;
    // When the run uses all its turns, ask the model for a handoff note into report::handoff (for a continuation).
    bool handoff_at_end = false;
    // Pause 15 minutes when the decode speed falls well below what this machine did before at the same context size
    // (heat or power limits), so that the iGPU cools.
    bool cool_down = false;
};

// What the caller shows: a tool call starting, its result, the model's text between calls.
struct events {
    std::function<void(const std::string & tool, const std::string & args_json)> on_call;
    std::function<void(const std::string & tool, bool ok, const std::string & text)> on_result;
    std::function<void(const std::string & text)> on_text;
    std::function<void(int turn)> on_turn;  // a request to the model starts
    // A message from the user that arrived while the model worked; empty when none. Asked after each step.
    std::function<std::string()> take_steer;
    // When set, the model gets an AskUser tool, and this returns the user's answer (empty when the run stops).
    std::function<std::string(const std::string & question, const std::vector<std::string> & options)> ask_user;
    // The context was cleared at about `tokens` tokens; `note` is the handoff note that the fresh context starts with.
    std::function<void(long tokens, const std::string & note)> on_compact;
    // A cool-down pause of `seconds` starts; `why` names the speeds.
    std::function<void(int seconds, const std::string & why)> on_cool;
};

struct report {
    stop_reason reason = stop_reason::failure;
    int turns = 0;
    int tool_calls = 0;
    int failed_calls = 0;
    std::string summary;      // the model's last text
    std::string error;        // set for failure
    std::filesystem::path transcript;
    int compacts = 0;         // times the context was cleared with a handoff note
    std::string handoff;      // the handoff note when options::handoff_at_end asked for one; else empty
    // A Bash command that failed and did not pass later in the run: "<command>|<its last output line>", digits
    // replaced. Empty when none. Two contexts that end on the same blocker mean the task does not move.
    std::string blocker;
};

// The QUESTION line for a blocker (see report::blocker).
std::string blocker_question(const std::string & blocker);

// One request to the model: OpenAI chat body in, response JSON out. False and the error text on failure.
using complete_fn = std::function<bool(const std::string & body, std::string & out)>;

report run(const options & opt, const perm::policy & policy, const complete_fn & complete, const events & ev,
           const std::atomic<bool> & stop);

// The user prompt that starts a run: notes from <repo>/.llm-worker.md, the context (the file list when it is
// empty), and the task.
std::string first_message(const std::filesystem::path & repo, const std::string & task,
                          const std::string & context = "");

// A new transcript file name in the sessions folder: the one run() takes when options::transcript is empty.
std::filesystem::path new_transcript();

// Deletes session transcripts (also those in sessions/deleted) last written more than `days` days ago. Returns how many.
size_t remove_old_transcripts(int days);

}  // namespace llm::agent
