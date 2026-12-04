#include "handoff.h"

#include "proc.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <regex>
#include <set>
#include <sstream>
#include <vector>

namespace fs = std::filesystem;

namespace llm::handoff {

namespace {

constexpr size_t CHANGES_LINES_MAX = 40;
constexpr size_t TAIL_CHARS_MAX = 600;
constexpr size_t RAW_REPLY_MAX = 1500;

std::string trim(const std::string & s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

// One line, at most `max` bytes, cut at a UTF-8 character start.
std::string one_line(std::string s, size_t max) {
    for (char & c : s)
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    s = trim(s);
    if (s.size() <= max) return s;
    size_t n = max;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    return s.substr(0, n) + "...";
}

std::string folded(const std::string & s) {
    std::string out;
    for (const char c : s)
        if (std::isalnum(static_cast<unsigned char>(c))) out += char(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// A fact a fresh context can use names where it is: a file, a path, or a command or error text in backquotes.
bool names_a_place(const std::string & s) {
    static const std::regex place(R"([/\\`]|[A-Za-z0-9_\-]\.[A-Za-z][A-Za-z0-9]{0,5}\b)");
    return std::regex_search(s, place);
}

struct list_result {
    std::vector<std::string> items;
    size_t dropped = 0;  // items without a file or command (facts only)
};

list_result items_of(const nlohmann::json & j, const char * key, size_t max, bool need_place) {
    list_result r;
    if (!j.contains(key)) return r;
    std::vector<std::string> raw;
    if (j.at(key).is_array()) {
        for (const auto & v : j.at(key))
            if (v.is_string()) raw.push_back(v.get<std::string>());
    } else if (j.at(key).is_string()) {
        raw.push_back(j.at(key).get<std::string>());
    }
    std::set<std::string> seen;
    for (const auto & s : raw) {
        const std::string line = one_line(s, ITEM_CHARS_MAX);
        if (line.empty() || !seen.insert(folded(line)).second) continue;
        if (need_place && !names_a_place(s)) { ++r.dropped; continue; }  // the whole text: the cut can end before the path
        if (r.items.size() < max) r.items.push_back(line);
    }
    return r;
}

void section(std::string & out, const char * title, const std::vector<std::string> & items) {
    if (items.empty()) return;
    out += std::string("## ") + title + "\n";
    for (const auto & s : items) out += "- " + s + "\n";
    out += "\n";
}

std::string git_out(const fs::path & dir, const std::vector<std::string> & args) {
    std::vector<std::string> argv = {"git", "-C", dir.string()};
    argv.insert(argv.end(), args.begin(), args.end());
    static const std::atomic<bool> never{false};
    const auto r = proc::run(argv, dir, 30000, &never, 64 * 1024);
    return r.exit_code == 0 ? r.output : std::string();
}

std::vector<std::string> lines_of(const std::string & s) {
    std::vector<std::string> out;
    std::stringstream ss(s);
    for (std::string l; std::getline(ss, l);) {
        if (!l.empty() && l.back() == '\r') l.pop_back();
        if (!trim(l).empty()) out.push_back(l);
    }
    return out;
}

}  // namespace

std::string request(bool end, long tokens) {
    std::string why = end ? "You used all turns of this task. The task continues later, perhaps in a fresh context."
                          : "Your context is full (about " + std::to_string(tokens) +
                                " tokens). The harness clears it now. You continue the same task in a fresh context.";
    return "[harness] " + why +
           " The fresh context holds the system prompt, the first message with the task, and the note that you write "
           "now. Nothing else stays. Reply with 1 JSON object and no tool call:\n"
           "{\"done\": [...], \"facts\": [...], \"decisions\": [...], \"next\": \"...\", \"read_first\": [...]}\n"
           "- done: at most 8 items. The parts of the task that are finished. Name the files, functions and tests.\n"
           "- facts: at most 10 items. What you learned that a fresh context needs and cannot see in 1 short read. "
           "Each fact names a file, a path, or a command or error text in backquotes. Facts without one are dropped.\n"
           "- decisions: at most 5 items. A choice that you made, and why.\n"
           "- next: the 1 next action.\n"
           "- read_first: at most 8 items, `path:line` or `path`.\n"
           "Each item is at most 200 characters. Do not copy file contents: give the path. The harness adds the "
           "changed files and the last command itself.";
}

std::string note(const std::string & reply, const facts & f, bool end) {
    std::string out = end ? "HANDOFF (the turns of the last run ended"
                          : "HANDOFF (context compact " + std::to_string(f.compacts + 1);
    out += " at turn " + std::to_string(f.turns) + " of " + std::to_string(f.max_turns) +
           "). The earlier context is gone; this note replaces it. Do not read again what it states. Go on with the "
           "next step.\n\n";

    const size_t a = reply.find('{');
    const size_t b = reply.rfind('}');
    const nlohmann::json j = a != std::string::npos && b != std::string::npos && b > a
                                 ? nlohmann::json::parse(reply.substr(a, b - a + 1), nullptr, false)
                                 : nlohmann::json();
    if (j.is_object()) {
        section(out, "Done", items_of(j, "done", DONE_MAX, false).items);
        const auto facts_list = items_of(j, "facts", FACTS_MAX, true);
        section(out, "Facts", facts_list.items);
        if (facts_list.dropped > 0)
            out += "(" + std::to_string(facts_list.dropped) + " facts without a file or command were left out)\n\n";
        section(out, "Decisions", items_of(j, "decisions", DECISIONS_MAX, false).items);
        const auto next = items_of(j, "next", 1, false).items;
        if (!next.empty()) out += "## Next step\n" + next.front() + "\n\n";
        section(out, "Read first", items_of(j, "read_first", READ_FIRST_MAX, false).items);
    } else if (!trim(reply).empty()) {
        std::string text = trim(reply);
        if (text.size() > RAW_REPLY_MAX) text = one_line(text.substr(0, RAW_REPLY_MAX), RAW_REPLY_MAX);
        out += "## Notes (not JSON)\n" + text + "\n\n";
    }

    out += "## Changed files (git, exact)\n";
    out += f.changes.empty() ? std::string("(no changes, or not a git repository)\n\n") : "```\n" + f.changes + "```\n\n";
    if (!f.last_command.empty()) {
        out += "## Last command (" + std::string(f.last_ok ? "ok" : "failed") + ")\n`" + one_line(f.last_command, 300) +
               "`\n";
        std::string tail = trim(f.last_tail);
        if (tail.size() > TAIL_CHARS_MAX) {
            size_t n = tail.size() - TAIL_CHARS_MAX;
            while (n < tail.size() && (static_cast<unsigned char>(tail[n]) & 0xC0) == 0x80) ++n;
            tail = "..." + tail.substr(n);
        }
        if (!tail.empty()) out += "```\n" + tail + "\n```\n";
    }
    return out;
}

std::string changes(const fs::path & repo) {
    std::error_code ec;
    if (!fs::exists(repo / ".git", ec)) return "";
    std::vector<std::string> out;
    for (const auto & l : lines_of(git_out(repo, {"status", "--short"}))) {
        out.push_back(l);
        if (l.size() < 4) continue;
        // A changed submodule shows as 1 line; its own changes are what the worker did.
        std::string path = trim(l.substr(3));
        if (path.size() > 1 && path.front() == '"' && path.back() == '"') continue;
        const fs::path sub = repo / fs::path(path);
        if (path.find(" -> ") != std::string::npos || !fs::exists(sub / ".git", ec)) continue;
        for (const auto & s : lines_of(git_out(sub, {"status", "--short"})))
            out.push_back(s.substr(0, std::min<size_t>(3, s.size())) + path + "/" + (s.size() > 3 ? s.substr(3) : ""));
        for (const auto & s : lines_of(git_out(sub, {"diff", "--shortstat", "HEAD"}))) out.push_back(path + ":" + s);
    }
    for (const auto & s : lines_of(git_out(repo, {"diff", "--shortstat", "HEAD"}))) out.push_back(s);
    std::string text;
    for (size_t i = 0; i < out.size() && i < CHANGES_LINES_MAX; ++i) text += out[i] + "\n";
    if (out.size() > CHANGES_LINES_MAX)
        text += "[... " + std::to_string(out.size() - CHANGES_LINES_MAX) + " more lines: run git status]\n";
    return text;
}

}  // namespace llm::handoff
