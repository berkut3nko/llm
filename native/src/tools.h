#pragma once
#include "permissions.h"

#include <atomic>
#include <filesystem>
#include <map>
#include <string>

namespace llm::tools {

struct result {
    std::string text;
    bool is_error = false;
};

// The tool set of one agent session in one repository. Keeps what the model has read, so an edit is made only on a
// file the model has seen in its current state.
class toolbox {
public:
    toolbox(std::filesystem::path repo, const perm::policy & policy, const std::atomic<bool> & stop);

    // OpenAI "tools" array (JSON text) for the request body.
    static const std::string & schema();

    // Runs one tool call. args_json is the call's arguments object as text.
    result call(const std::string & name, const std::string & args_json);

private:
    result read(const std::string & path, long offset, long limit);
    result edit(const std::string & path, const std::string & old_s, const std::string & new_s, bool all);
    result write(const std::string & path, const std::string & content);
    result glob(const std::string & pattern, const std::string & path);
    result grep(const std::string & pattern, const std::string & path, const std::string & glob, const std::string & mode,
                bool icase);
    result shell(const std::string & command, int timeout_ms);

    std::filesystem::path resolve(const std::string & p) const;
    std::string rel(const std::filesystem::path & p) const;
    std::string syntax_check(const std::filesystem::path & p) const;

    std::filesystem::path repo_;
    const perm::policy & policy_;
    const std::atomic<bool> & stop_;
    std::map<std::string, std::filesystem::file_time_type> seen_;  // path -> modification time when read or written
};

// Policy limits, kept equal to the ones measured with the Claude Code worker.
inline constexpr int MAX_REWRITE_LINES = 150;      // Write may not replace an existing file longer than this
inline constexpr size_t MAX_REWRITE_BYTES = 24000;
inline constexpr int FULL_READ_MAX_LINES = 240;    // a whole-file Read of longer code gets an outline instead
inline constexpr int READ_DEFAULT_LINES = 2000;

}  // namespace llm::tools
