#pragma once
#include <filesystem>
#include <string>
#include <vector>

// What a model needs to find its way in a repository without reading it: the file list, the symbols of each code
// file with their line ranges, a ranked map, and one symbol cut out of a file.
namespace llm::repo {

// Repository-relative paths with forward slashes, sorted: git's tracked and untracked-but-not-ignored files, or a
// folder walk; build output, vendor trees, generated docs, hidden folders and the harness's own state files left out.
std::vector<std::string> files(const std::filesystem::path & repo);

struct symbol {
    std::string kind;  // class, struct, enum, enum class, namespace, module, fn, or a CMake command
    std::string name;
    int start = 0;     // 1-based, inclusive
    int end = 0;
};

// Classes, structs, namespaces, C++20 modules and functions of C/C++, shaders and other brace languages; classes,
// functions and methods (Class.method) of Python; add_executable / add_library targets of CMake.
std::vector<symbol> symbols(const std::string & source, const std::string & rel_path);

// A map ranked by how central each file is (included or imported by many, an entry point, defines Vulkan setup),
// with the symbols and their line ranges, cut at max_chars. `focus` (usually the task) moves the files it names, the
// files defining identifiers it names, and their direct neighbours to the top. Cached until a source file changes.
std::string map(const std::filesystem::path & repo, size_t max_chars = 4500, const std::string & focus = "");

// The Markdown files with their line count, title and section headings, cut at max_chars; files near the root come
// first. Empty when the repository has no Markdown file. The code map leaves documentation out, and a worker that
// starts a documentation task without this list spends its first turns on finding the files.
std::string docs_map(const std::filesystem::path & repo, size_t max_chars = 2400);

// One symbol (by name, Class::name or Class.name, else the first partial match) or a "start:end" line range of a
// file, with line numbers.
std::string slice(const std::filesystem::path & repo, const std::string & file, const std::string & target,
                  int context_lines = 3);

// A short hash of the source files' names, sizes and modification times; it changes when a source file changes.
std::string source_hash(const std::filesystem::path & repo);

}  // namespace llm::repo
