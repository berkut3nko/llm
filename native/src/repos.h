#pragma once
#include <filesystem>
#include <string>
#include <vector>

// Repositories by short name: `llm agent --dir shredborne` instead of a full path. A name is looked up among the
// repositories llm used before and the git repositories under the projects folders (~/Projects, ~/source/repos,
// ~/src, ~/dev; two levels, so `.worktrees/<name>` counts). Matching ignores letter case and allows small typos:
// the exact name, then a unique prefix, then a unique part, then the closest name within 1 edit (names of 4 letters
// or less) or 2 edits.
namespace llm::repos {

// Every repository llm knows: recently used first, then the scanned ones. The scan is cached for 10 minutes.
std::vector<std::filesystem::path> known(bool refresh = false);

// Repositories whose folder name fits `name`, best first; more than one means the name is ambiguous.
std::vector<std::filesystem::path> matches(const std::string & name, const std::vector<std::filesystem::path> & repos);

// A repository argument as a folder: a path spelling or a folder that exists here stays a path; a short name is
// looked up. On no match or several matches, returns empty and sets *error to a message that lists the names.
std::filesystem::path resolve(const std::string & arg, std::string * error);

// Puts `repo` first in the list of recently used repositories.
void remember(const std::filesystem::path & repo);

// Damerau-Levenshtein distance (optimal string alignment); exposed for tests.
int distance(const std::string & a, const std::string & b);

}  // namespace llm::repos
