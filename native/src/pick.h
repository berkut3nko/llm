#pragma once
#include <string>
#include <vector>

// Commands in an answer, offered for the shell's input line: the user clicks one (or presses its digit) and it
// appears on the command line of the same console, not run. Used by `llm ask`; the TUI uses the same mouse handling
// for answers to the model's questions.
namespace llm::pick {

// Single-line commands from the answer's code blocks, in order, without duplicates, at most 9. Comment lines and
// lines that only continue a previous one are left out.
std::vector<std::string> commands_in(const std::string & answer);

// True when stdin and stdout are a terminal, so a choice can be made at all.
bool interactive();

// Shows the commands numbered and waits for a click on one, its digit, or any other key (no choice). The chosen
// command is put on the shell's input line: written into the console input on Windows, injected into the terminal
// on Linux where the kernel allows it, else copied to the clipboard. Returns the chosen command, or "".
// With `to_file`, the chosen command is written there instead (for shell functions that put it on the
// command line themselves, as fish's `commandline -r` does: Arch kernels block terminal injection).
std::string offer(const std::vector<std::string> & cmds, const std::string & to_file = "");

}  // namespace llm::pick
