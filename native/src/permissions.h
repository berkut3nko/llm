#pragma once
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace llm::perm {

// Actions the agent may only do when the user allowed them. Everything else (reading, editing files in the repo,
// building, testing, read-only git) needs no permission.
enum class action {
    shell,        // run shell commands at all
    git_commit,   // git commit, git tag
    git_push,     // git push
    git_history,  // git merge, rebase, reset --hard, cherry-pick, revert, stash, clean, branch -D, checkout -- / restore
    delete_tree,  // recursive or forced deletes: rm -r, rm -f, rmdir, del /s, rd /s, find -delete
    network,      // curl, wget, ssh, scp, rsync, nc
    install,      // package managers: pacman, apt, dnf, pip install, npm install, cargo install, winget, choco
    admin,        // sudo, doas, runas, su
};

struct info {
    action a;
    const char * key;    // name in the config file
    const char * label;  // what the user is asked
    bool default_allowed;
};

const std::vector<info> & all();

// The user's answers. Missing keys take the default: shell allowed, every other class denied.
class policy {
public:
    static std::filesystem::path config_path();  // $XDG_CONFIG_HOME/llm or %APPDATA%\llm, file permissions.json
    bool load();                                  // false when the file does not exist yet (first run)
    bool save() const;
    bool allowed(action a) const;
    void set(action a, bool allow);

private:
    std::map<std::string, bool> values_;
};

// The permission classes one shell command needs, checking every part of a compound command. Empty: no permission
// beyond `shell`.
std::vector<action> classify(const std::string & command);

const char * key_of(action a);

}  // namespace llm::perm
