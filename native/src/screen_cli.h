#pragma once
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

// The commands that run programs and work with their windows: llm shot, win, launch, render, perf and x.
namespace llm::screen_cli {

// What the commands need from the rest of llm.
struct env {
    std::filesystem::path self;  // this llm executable: --inspect runs `llm ask --image`
    // A REPO argument (a path or a short repository name) as a folder; exits with a message when there is none.
    std::function<std::filesystem::path(const std::string &)> repo;
    // The toolchain folders that go in front of PATH for programs of this repository.
    std::function<std::vector<std::filesystem::path>(const std::filesystem::path &)> toolchain;
    // Build or program output shortened to max_lines for a model.
    std::function<std::string(const std::string &, size_t)> compress;
};

// True for the command names this module handles.
bool handles(const std::string & cmd);

// Runs one command; returns the exit code.
int run(const std::string & cmd, const std::vector<std::string> & args, const env & e);

}  // namespace llm::screen_cli
