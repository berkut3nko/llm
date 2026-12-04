#include "permissions.h"

#include "dirs.h"

#include "server-common.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>

namespace fs = std::filesystem;

namespace llm::perm {

const std::vector<info> & all() {
    static const std::vector<info> v = {
        {action::shell,       "shell",       "run shell commands (builds, tests, scripts)",                     true},
        {action::git_commit,  "git_commit",  "make git commits and tags",                                       false},
        {action::git_push,    "git_push",    "push to a git remote (git push)",                                 false},
        {action::git_history, "git_history", "rewrite or discard git history and changes (merge, rebase, reset)", false},
        {action::delete_tree, "delete_tree", "delete files recursively or by force (rm -r, rm -f)",             false},
        {action::network,     "network",     "use the network from the shell (curl, wget, ssh)",                false},
        {action::install,     "install",     "install packages (pacman, pip, npm, winget)",                     false},
        {action::admin,       "admin",       "run commands as administrator (sudo)",                            false},
    };
    return v;
}

const char * key_of(action a) {
    for (const auto & i : all()) if (i.a == a) return i.key;
    return "?";
}

fs::path policy::config_path() { return dirs::config() / "permissions.json"; }

bool policy::load() {
    std::ifstream f(config_path());
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    const json j = json::parse_no_throw(ss.str());
    if (j.is_discarded() || !j.is_object()) return false;
    for (const auto & i : all()) {
        if (j.contains(i.key)) values_[i.key] = j.at(i.key).get<bool>();
    }
    return true;
}

bool policy::save() const {
    const fs::path p = config_path();
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    json j = json::object();
    for (const auto & i : all()) j[i.key] = allowed(i.a);
    std::ofstream f(p);
    f << j.dump(2) << "\n";
    return bool(f);
}

bool policy::allowed(action a) const {
    for (const auto & i : all()) {
        if (i.a != a) continue;
        const auto it = values_.find(i.key);
        return it == values_.end() ? i.default_allowed : it->second;
    }
    return false;
}

void policy::set(action a, bool allow) { values_[key_of(a)] = allow; }

namespace {

// Splits a shell command into simple commands at ; & | && || newlines, and takes the text inside $( ) and backticks
// as commands of their own. Quotes are respected; this is a classifier, not a shell, so it errs towards splitting.
std::vector<std::string> split_commands(const std::string & cmd) {
    std::vector<std::string> out;
    std::string cur;
    char quote = 0;
    auto flush = [&] {
        if (cur.find_first_not_of(" \t\r\n") != std::string::npos) out.push_back(cur);
        cur.clear();
    };
    for (size_t i = 0; i < cmd.size(); ++i) {
        const char c = cmd[i];
        if (quote) {
            if (c == quote) quote = 0;
            else if (quote == '"' && c == '$' && i + 1 < cmd.size() && cmd[i + 1] == '(') {
                flush();  // command substitution inside double quotes still runs
                ++i;
                continue;
            }
            cur += c;
            continue;
        }
        if (c == '\'' || c == '"') { quote = c; cur += c; continue; }
        if (c == ';' || c == '\n' || c == '|' || c == '&' || c == '`' || c == ')' || c == '(') { flush(); continue; }
        if (c == '$' && i + 1 < cmd.size() && cmd[i + 1] == '(') { flush(); ++i; continue; }
        cur += c;
    }
    flush();
    return out;
}

std::vector<std::string> words(const std::string & s) {
    std::vector<std::string> w;
    std::string cur;
    char quote = 0;
    for (char c : s) {
        if (quote) { if (c == quote) quote = 0; else cur += c; continue; }
        if (c == '\'' || c == '"') { quote = c; continue; }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { if (!cur.empty()) w.push_back(cur), cur.clear(); continue; }
        cur += c;
    }
    if (!cur.empty()) w.push_back(cur);
    return w;
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return s;
}

std::string base_name(std::string w) {
    const size_t slash = w.find_last_of("/\\");
    if (slash != std::string::npos) w = w.substr(slash + 1);
    w = lower(w);
    for (const char * ext : {".exe", ".cmd", ".bat"}) {
        const std::string e = ext;
        if (w.size() > e.size() && w.compare(w.size() - e.size(), e.size(), e) == 0) w.erase(w.size() - e.size());
    }
    return w;
}

bool has_flag(const std::vector<std::string> & w, size_t from, char letter, const char * long_flag) {
    for (size_t i = from; i < w.size(); ++i) {
        const std::string & a = w[i];
        if (long_flag && a == long_flag) return true;
        if (a.size() > 1 && a[0] == '-' && a[1] != '-' && a.find(letter) != std::string::npos) return true;
        if (a.size() > 1 && a[0] == '/' && std::tolower((unsigned char)a[1]) == letter && a.size() == 2) return true;
    }
    return false;
}

void classify_one(const std::vector<std::string> & w0, std::set<action> & out) {
    // Leading environment assignments and wrappers do not change what runs.
    size_t i = 0;
    static const std::set<std::string> wrappers = {"nice", "time", "env", "nohup", "command", "builtin", "exec",
                                                   "xargs", "timeout", "stdbuf", "ionice"};
    while (i < w0.size()) {
        const std::string b = base_name(w0[i]);
        if (w0[i].find('=') != std::string::npos && w0[i][0] != '-' && w0[i][0] != '=') { ++i; continue; }
        if (b == "sudo" || b == "doas" || b == "runas" || b == "su" || b == "pkexec") { out.insert(action::admin); ++i; continue; }
        if (wrappers.count(b)) {
            ++i;
            while (i < w0.size() && (w0[i][0] == '-' || (b == "timeout" && std::isdigit((unsigned char)w0[i][0])))) ++i;
            continue;
        }
        break;
    }
    if (i >= w0.size()) return;
    const std::vector<std::string> w(w0.begin() + long(i), w0.end());
    const std::string prog = base_name(w[0]);

    if (prog == "git") {
        size_t s = 1;  // skip global options such as -C dir, -c key=value
        while (s < w.size() && w[s][0] == '-') s += (w[s] == "-C" || w[s] == "-c") ? 2 : 1;
        if (s >= w.size()) return;
        const std::string sub = lower(w[s]);
        const auto has = [&](const char * f) { return std::find(w.begin() + long(s), w.end(), f) != w.end(); };
        // A fast-forward pull only moves the branch to the remote's commit: no merge, no rebase, nothing rewritten.
        // A plain pull follows the user's pull.rebase setting, so it stays under git_history.
        const bool ff_only_pull = sub == "pull" && has("--ff-only") && !has("--rebase") && !has("-r") && !has("--no-ff");
        if (ff_only_pull) out.insert(action::network);
        else if (sub == "push") out.insert(action::git_push);
        else if (sub == "commit" || sub == "tag") out.insert(action::git_commit);
        else if (sub == "merge" || sub == "rebase" || sub == "cherry-pick" || sub == "revert" || sub == "stash" ||
                 sub == "clean" || sub == "am" || sub == "filter-branch" || sub == "update-ref" || sub == "restore" ||
                 sub == "pull")
            out.insert(action::git_history);
        else if (sub == "reset" && std::find(w.begin(), w.end(), "--hard") != w.end()) out.insert(action::git_history);
        else if (sub == "branch" && (has_flag(w, s + 1, 'D', nullptr) || std::find(w.begin(), w.end(), "--delete") != w.end()))
            out.insert(action::git_history);
        else if ((sub == "checkout" || sub == "switch") &&
                 (std::find(w.begin(), w.end(), "--") != w.end() || std::find(w.begin(), w.end(), ".") != w.end() ||
                  has_flag(w, s + 1, 'f', "--force") || std::find(w.begin(), w.end(), "--discard-changes") != w.end()))
            out.insert(action::git_history);
        else if (sub == "clone" || sub == "fetch" || sub == "remote" || sub == "submodule") out.insert(action::network);
        return;
    }
    if (prog == "rm") {
        if (has_flag(w, 1, 'r', "--recursive") || has_flag(w, 1, 'R', nullptr) || has_flag(w, 1, 'f', "--force"))
            out.insert(action::delete_tree);
        return;
    }
    if (prog == "rmdir" || prog == "rd") { out.insert(action::delete_tree); return; }
    if (prog == "del" || prog == "erase") {
        if (has_flag(w, 1, 's', nullptr) || has_flag(w, 1, 'q', nullptr)) out.insert(action::delete_tree);
        return;
    }
    if (prog == "remove-item" || prog == "shred" || prog == "wipefs" || prog == "mkfs" || prog == "dd") {
        out.insert(action::delete_tree);
        return;
    }
    if (prog == "find" && (std::find(w.begin(), w.end(), "-delete") != w.end())) { out.insert(action::delete_tree); return; }
    static const std::set<std::string> net = {"curl", "wget", "ssh", "scp", "sftp", "rsync", "nc", "ncat", "telnet",
                                              "ftp", "invoke-webrequest", "iwr", "irm", "invoke-restmethod"};
    if (net.count(prog)) { out.insert(action::network); return; }
    static const std::set<std::string> pkg = {"pacman", "yay", "paru", "apt", "apt-get", "dnf", "yum", "zypper",
                                              "brew", "winget", "choco", "scoop", "snap", "flatpak"};
    if (pkg.count(prog)) {
        // Queries are fine; changes are not.
        static const std::set<std::string> query = {"-q", "-qi", "-ql", "-qs", "-ss", "-si", "search", "list", "show",
                                                    "info", "--version", "-v"};
        if (w.size() < 2 || !query.count(lower(w[1]))) out.insert(action::install);
        return;
    }
    if ((prog == "pip" || prog == "pip3" || prog == "npm" || prog == "pnpm" || prog == "yarn" || prog == "cargo" ||
         prog == "gem" || prog == "go") && w.size() > 1) {
        const std::string sub = lower(w[1]);
        if (sub == "install" || sub == "i" || sub == "add" || sub == "uninstall" || sub == "remove" || sub == "get")
            out.insert(action::install);
        return;
    }
    if ((prog == "python" || prog == "python3" || prog == "py") && w.size() > 3 && w[1] == "-m" &&
        (w[2] == "pip") && (lower(w[3]) == "install" || lower(w[3]) == "uninstall")) {
        out.insert(action::install);
    }
}

}  // namespace

std::vector<action> classify(const std::string & command) {
    std::set<action> found;
    for (const auto & part : split_commands(command)) classify_one(words(part), found);
    return {found.begin(), found.end()};
}

}  // namespace llm::perm
