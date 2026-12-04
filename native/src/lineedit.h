#pragma once
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

// The TUI's line editor, a port of the Python harness's lineedit.py. Three parts, each testable without a terminal:
// key decoding (parse_vt and the readers in term.h), the editing state (editor), and completion helpers.
// Text is UTF-8 at the edges; the editor keeps code points, so the cursor counts characters as the Python one does.
namespace llm::lineedit {

// A key: one printable character (UTF-8) or a name such as "up", "ctrl-left", "enter", "newline", "tab", "esc", "eof",
// "focus-in" or "focus-out", or "click" (a left-button press at col and row, 1-based in the visible window). The editor
// ignores the focus names and clicks.
// A bracketed paste is is_paste with its text. An empty name and no paste is "no key".
struct key {
    std::string name;
    bool is_paste = false;
    std::string paste;
    int col = 0, row = 0;  // "click" only

    bool none() const { return name.empty() && !is_paste; }
    static key named(std::string n) { return key{std::move(n), false, {}}; }
    static key pasted(std::string text) { return key{{}, true, std::move(text)}; }
    static key clicked(int col, int row) { return key{"click", false, {}, col, row}; }
};

// Decodes one key from the front of s. Returns the key and the number of code points used; 0 means "need more".
std::pair<key, size_t> parse_vt(const std::u32string & s);

// The key name of one control or printable character, or no key.
key key_of(char32_t c);

// Words the user is likely to type, with counts: completes a word being typed and proposes a fix for a word that looks
// mistyped. Built from the user's own prompts and the project's text, so project terms are known.
class vocabulary {
public:
    void add_text(const std::string & text, int weight = 1);
    bool known(const std::string & word) const;
    // The rest of the most frequent known word that starts with prefix (3 or more letters), or "".
    std::string complete(const std::string & prefix) const;
    // A known word that word is probably a typo of, or "". Only for unknown words of 4 or more letters, and only when
    // one candidate is clearly the most frequent.
    std::string correct(const std::string & word) const;

private:
    std::vector<std::pair<std::u32string, int>> counts_;  // lower-case word and count, in the order first seen
    std::map<std::u32string, size_t> index_;
    std::map<std::u32string, std::u32string> spelling_;   // lower-case word -> its most common written form
};

// What feed() asks the caller to do: nothing (empty kind), "submit" with line, "interrupt", "clear_screen", or "show"
// with the completion candidates.
struct action {
    std::string kind;
    std::string line;
    std::vector<std::string> candidates;
};

// Completion: the text before the cursor in, the start index (in code points) of the part to replace and the
// candidates out.
using completer_fn = std::function<std::pair<size_t, std::vector<std::string>>(const std::string & before)>;

class editor {
public:
    explicit editor(std::vector<std::string> history = {}, completer_fn completer = {});

    std::string text() const;
    size_t cursor() const { return cursor_; }
    const std::vector<std::string> & history() const { return history_; }
    void set_text(const std::string & text);
    void insert(const std::string & text);

    // Word hints; nullptr turns them off. The vocabulary must outlive the editor.
    void set_vocabulary(const vocabulary * v) { vocab_ = v; }
    // The dimmed text after the cursor for the current hint: the rest of a word, or "→ fix".
    std::string ghost() const;
    bool accept_suggestion();

    action feed(const key & k);

private:
    struct suggestion {
        bool fix = false;
        std::u32string text;  // complete: the rest; fix: the word
        size_t start = 0, end = 0;
    };
    bool suggest(suggestion & out) const;
    size_t word_left() const;
    size_t word_right() const;
    void hist_go(long idx);
    void replace(size_t start, const std::u32string & text);
    action tab(int step);

    std::u32string buf_;
    size_t cursor_ = 0;
    std::vector<std::string> history_;
    size_t hist_idx_ = 0;
    std::u32string draft_;
    completer_fn completer_;
    struct cycle {
        size_t start;
        std::vector<std::u32string> cands;
        size_t idx;
    };
    std::unique_ptr<cycle> cycle_;
    const vocabulary * vocab_ = nullptr;
};

// Ranks repository-relative paths for a typed fragment: path prefix, name prefix, name part, path part, then the
// letters in order.
std::vector<std::string> fuzzy_files(const std::string & query, const std::vector<std::string> & files, size_t limit = 30);

// File-system completion of a typed path fragment. Keeps the user's own prefix and slash style; folders get a
// trailing separator; names that start with a dot only when the fragment does.
std::vector<std::string> complete_path(const std::string & fragment, const std::string & base_dir, size_t limit = 60);

// UTF-8 <-> code points.
std::u32string to_u32(const std::string & s);
std::string to_utf8(const std::u32string & s);

}  // namespace llm::lineedit
