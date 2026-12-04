#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// llm fetch: model files from Hugging Face, checked against the SHA-256 that the Hub keeps for each large file.
// A download goes to <file>.part and resumes from there; the file gets its name only when its hash is right.
namespace llm::fetch {

// One group of files of a known model: the files of `repo` that match `pattern`, saved under the model folder
// (or under `folder` when set, such as "drafters"), as `rename` when it is set.
struct part {
    std::string repo, pattern, folder, rename;
};

struct known_model {
    std::string name;   // the model's folder name, which llm uses as its name
    std::string about;
    std::vector<part> parts;
};

const std::vector<known_model> & catalog();

// '*' matches any characters except '/', '?' one character; the rest must match as written.
bool glob_match(const std::string & pattern, const std::string & path);

// llm fetch [NAME | REPO PATTERN... [--as NAME]] [--dir ROOT] [--verify] [--list]
int run(const std::vector<std::string> & args, const std::filesystem::path & exe_dir, const std::atomic<bool> & stop);

}  // namespace llm::fetch
