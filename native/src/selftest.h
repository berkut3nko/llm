#pragma once
#include <string>
#include <vector>

// Test entry points that drive internal parts of llm from a test program, without a terminal or a model.
namespace llm::selftest {

// llm lineedit-test: the line editor over JSON lines on stdin, or (--read) the terminal key reader.
int lineedit(const std::vector<std::string> & args);

// llm pipeline-test: the TUI's stage policy, gates, git safety and memory checkpoint over JSON lines on stdin.
// self is this llm executable (the verify gate runs it).
int pipeline(const std::string & self);

// llm owner-test: the owner's request queue (owner_queue.h) over JSON lines on stdin.
int owner_queue();

}  // namespace llm::selftest
