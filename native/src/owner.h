#pragma once
#include "host.h"
#include "settings.h"

#include <atomic>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace llm {

// How a client reaches the owner of one model: its socket, and the command line that starts it when it is not there.
struct owner_ref {
    std::filesystem::path sock;
    std::vector<std::string> start_cmd;
};

// The socket of the owner of model m.
std::filesystem::path socket_for(const model_files & m);

// The model owner: loads the model once and serves requests from other llm processes over its socket until it is told
// to stop. Returns the process exit code.
int run_owner(const model_files & m, const engine_settings & s, bool verbose, const std::atomic<bool> & interrupted);

// Sends one chat request to the owner and streams the reply. Starts the owner in the background when none answers,
// waiting until its model is loaded. Empty string means OK.
std::string ask_owner(const std::string & body, const owner_ref & owner,
                      const std::function<bool(const chunk &)> & on_chunk, const std::atomic<bool> & interrupted,
                      timings * out_timings);

// One non-streamed request through the owner (started when needed), as host::complete.
bool complete_owner(const std::string & body, const owner_ref & owner, const std::atomic<bool> & interrupted,
                    std::string & out);

// Simple requests to a running owner: "status" or "stop". Returns the reply line, or empty when no owner answers.
std::string owner_request(const std::string & op, const std::filesystem::path & sock);

// Starts a program that keeps running after this process and its terminal or session are gone. Output goes to log.
bool spawn_detached(const std::vector<std::string> & cmd, const std::filesystem::path & log);

}  // namespace llm
