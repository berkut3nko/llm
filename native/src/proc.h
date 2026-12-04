#pragma once
#include <atomic>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace llm::proc {

struct result {
    int exit_code = -1;      // -1: did not start
    bool timed_out = false;  // killed at the timeout (with its child processes)
    bool stopped = false;    // killed because the caller asked to stop
    std::string output;      // stdout and stderr, interleaved as written
};

// Runs argv[0] with argv, in cwd. Its stdin gets `input` and then end of file; with no input, end of file at once
// (programs that wait for input do not hang). Output is kept up to max_output bytes: the head and the tail, with a
// marker where the middle was dropped. on_output, when set, sees every piece of output as it arrives (from another
// thread on Windows). low_priority starts the program below normal priority, so the user's own work goes first.
using output_fn = std::function<void(const char * data, size_t size)>;
result run(const std::vector<std::string> & argv, const std::filesystem::path & cwd, int timeout_ms,
           const std::atomic<bool> * stop = nullptr, size_t max_output = 64 * 1024,
           const std::string * input = nullptr, const output_fn & on_output = {}, bool low_priority = false);

// Starts a program that keeps running after this process and its terminal or session are gone. Its stdin is empty
// and its output goes to log (appended). Returns its process id, 0 when it did not start.
long spawn(const std::vector<std::string> & argv, const std::filesystem::path & cwd, const std::filesystem::path & log);

// True while the process runs.
bool alive(long pid);

// This process's id.
long self_pid();

// The file name of a running process's program, in lower case ("llm.exe"); empty when it is not known.
std::string exe_name(long pid);

// Runs a program on this process's stdout and stderr, with an empty stdin, and waits. Returns its exit code, -1 when
// it did not start.
int call(const std::vector<std::string> & argv, const std::filesystem::path & cwd);

// The shell that runs the agent's commands: bash on Linux; on Windows Git Bash when it is installed, else cmd.
// Empty first element when none was found.
std::vector<std::string> shell_argv(const std::string & command);

// Full path of a program found on PATH, or empty.
std::filesystem::path which(const std::string & name);

// Windows: takes this process out of power throttling (EcoQoS). Windows throttles a process that has no visible
// window, or whose window is in the background, and may move its threads to efficiency cores at a low clock. The
// model owner has no window at all. No effect on other systems.
void full_speed();

// Windows: while one exists on a thread, the system does not go to sleep on its idle timer (the display may still
// turn off). It does not stop a sleep that the lid or the power button starts: that is the power plan's setting.
// Create and destroy it on the same thread. No effect on other systems.
class keep_awake {
public:
    keep_awake();
    ~keep_awake();
    keep_awake(const keep_awake &) = delete;
    keep_awake & operator=(const keep_awake &) = delete;
};

}  // namespace llm::proc
