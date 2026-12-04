#pragma once
#include <atomic>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

// The checks the harness runs itself, so a step is judged by evidence and not by the worker's own report:
// build and tests, a scripted run of a console program, and the acceptance criteria of a pipeline contract.
namespace llm::check {

// Builds the repository and runs its tests and a shader compile check: CMake (presets first), colcon (ROS),
// Python tests, or a compile check of loose C/C++ sources when there is no build system. Prints one line per
// step and ends with "VERIFY SUMMARY: PASS" or "FAIL". Returns 0 when every step passed.
int verify(const std::filesystem::path & repo, const std::string & preset = "");

// Runs a console or TUI program with the scripted input (escapes \n \t \r \\ \xHH), then end of file, and prints
// its exit code, its output and whether its box-drawing lines have different widths. Returns 0 on exit code 0.
int probe(const std::filesystem::path & repo, const std::string & exe, const std::string & script, int timeout_s);

// Shows the acceptance contract (.llm-contract.json). With run, runs every criterion's verify_cmd at the
// repository root, sets "passed" from its exit code and "checked_by": "harness", and writes the file back.
// Returns 0 when every criterion passes (without run: when the contract exists).
int contract(const std::filesystem::path & repo, bool run);

struct criterion {
    std::string id, description, command;
    bool passed = false;
    bool claimed = false;  // the worker had marked it passed before the run
    std::string tail;      // the last lines of the command's output
};

struct contract_run {
    bool present = false;  // a readable contract was found
    std::string error;
    std::string goal;
    std::vector<criterion> criteria;
};

// Runs every criterion's verify_cmd at the repository root (cmd on Windows, bash elsewhere), sets "passed" and
// "checked_by": "harness", and writes the file back. A criterion without a command fails. stop kills a running
// command and skips the rest. on_done sees each criterion as soon as it ran.
contract_run run_contract(const std::filesystem::path & repo, const std::atomic<bool> * stop = nullptr,
                          const std::function<void(const criterion &)> & on_done = {});

// Runs one shell command at the repository root the way a contract criterion runs (cmd on Windows, bash
// elsewhere), with the repository's toolchain on PATH. tail holds the last tail_lines lines of its output.
struct command_result {
    int exit_code = -1;
    bool timed_out = false;
    bool stopped = false;
    std::string tail;
};
command_result run_command(const std::filesystem::path & repo, const std::string & command, int timeout_s,
                           const std::atomic<bool> * stop = nullptr, size_t tail_lines = 12);

// Compiles every shader stage of the repository; prints the result. Returns 0 when all compile.
int shaders(const std::filesystem::path & repo);

// Build output shortened for a model: build progress lines dropped, Vulkan validation messages counted once per
// VUID, the last max_lines lines kept.
std::string compress_output(const std::string & text, size_t max_lines);

// MSYS2 bin folders a Windows repository's CMake build uses (from its CMakeCache.txt or its presets), and the
// MSYS2 usr/bin after them: the PATH of the shell the build was made in. Empty on other systems.
std::vector<std::filesystem::path> toolchain_dirs(const std::filesystem::path & repo);

// Decodes a probe script: \n \t \r \\ \e and \xHH.
std::string unescape(const std::string & s);

}  // namespace llm::check
