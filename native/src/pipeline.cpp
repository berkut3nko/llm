#include "pipeline.h"

#include "proc.h"
#include "repomap.h"
#include "server-common.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <tuple>

namespace fs = std::filesystem;

namespace llm::pipeline {

namespace {

fs::path utf8_path(const std::string & s) { return fs::path(std::u8string(s.begin(), s.end())); }

bool word_char(char c) { return std::isalnum((unsigned char)c) || c == '_'; }

std::string lower(std::string s) {
    for (auto & c : s) c = char(std::tolower((unsigned char)c));
    return s;
}

bool starts(const std::string & s, const std::string & p) { return s.compare(0, p.size(), p) == 0; }

// `cue` as a word in `txt`, optionally with one of the endings. A cue ending in "e" also matches its -ing form
// (compile -> compiling).
bool has_word(const std::string & txt, const std::string & cue) {
    static const char * const endings[] = {"", "s", "es", "ed", "d", "ing", "ning", "ging", "ned", "ged", "ment", "ments"};
    auto try_stem = [&](const std::string & stem, bool ing_only) {
        for (size_t at = txt.find(stem); at != std::string::npos; at = txt.find(stem, at + 1)) {
            if (at > 0 && word_char(txt[at - 1])) continue;
            const size_t end = at + stem.size();
            for (const char * e : endings) {
                const std::string ending = e;
                if (ing_only && !starts(ending, "ing")) continue;
                if (txt.compare(end, ending.size(), ending) != 0) continue;
                const size_t after = end + ending.size();
                if (after >= txt.size() || !word_char(txt[after])) return true;
            }
        }
        return false;
    };
    if (try_stem(cue, false)) return true;
    return cue.size() > 1 && cue.back() == 'e' && try_stem(cue.substr(0, cue.size() - 1), true);
}

std::string read_file(const fs::path & p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

void write_file(const fs::path & p, const std::string & text) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << text;
}

std::vector<std::string> split_lines(const std::string & s) {
    std::vector<std::string> out;
    std::stringstream ss(s);
    for (std::string ln; std::getline(ss, ln);) {
        if (!ln.empty() && ln.back() == '\r') ln.pop_back();
        out.push_back(ln);
    }
    return out;
}

std::string tail(const std::string & s, size_t n) {
    const auto ls = split_lines(s);
    std::string out;
    for (size_t i = ls.size() > n ? ls.size() - n : 0; i < ls.size(); ++i) out += ls[i] + (i + 1 < ls.size() ? "\n" : "");
    return out;
}

// Untracked build outputs are not the user's changes: they never make the tree dirty, are never committed and are
// never deleted by a rollback. Changes to tracked files always count.
const std::vector<std::string> & artifact_pathspec() {
    static const std::vector<std::string> v = [] {
        std::vector<std::string> out;
        for (const char * p : {"*.exe", "*.dll", "*.pdb", "*.ilk", "*.exp", "*.lib", "*.obj", "*.o", "*.a", "*.so",
                               "*.dylib", "*.out", "build", "out", "bin", "obj", ".vs", "x64", "cmake-build-*"})
            out.push_back(std::string(":(exclude)") + p);
        return out;
    }();
    return v;
}

std::vector<std::string> with_pathspec(std::vector<std::string> args) {
    args.push_back("--");
    args.push_back(".");
    for (const auto & p : artifact_pathspec()) args.push_back(p);
    return args;
}

std::vector<std::string> split_nul(const std::string & s) {
    std::vector<std::string> out;
    size_t a = 0;
    for (size_t i = 0; i <= s.size(); ++i)
        if (i == s.size() || s[i] == '\0') {
            if (i > a) out.push_back(s.substr(a, i - a));
            a = i + 1;
        }
    return out;
}

std::string fnv_hex(const std::string & s) {
    unsigned long long h = 1469598103934665603ull;
    for (unsigned char c : s) h = (h ^ c) * 1099511628211ull;
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", h);
    return buf;
}

std::vector<std::string> strings_of(const json & j, const char * key) {
    std::vector<std::string> out;
    if (j.contains(key) && j.at(key).is_array())
        for (const auto & v : j.at(key))
            if (v.is_string()) out.push_back(v.get<std::string>());
    return out;
}

}  // namespace

std::string infer_task_effort(const std::string & task) {
    static const char * const high[] = {"architect", "architecture", "design", "plan", "root cause", "debug",
                                        "race condition", "deadlock", "synchronization", "refactor", "pipeline",
                                        "contract"};
    const std::string txt = lower(task);
    for (const char * c : high)
        if (has_word(txt, c)) return "high";
    return "medium";
}

namespace {

const char * const CHANGE_CUES[] = {"fix", "add", "implement", "change", "edit", "write", "refactor", "rename",
                                    "remove", "delete", "update", "create", "make", "build", "compile", "port",
                                    "support", "optimize", "improve", "bug", "feature", "error", "fail", "crash",
                                    "why", "test", "plan", "design", "debug", "review", "move", "split", "merge",
                                    "extract", "replace"};

// The task in lower case, without paths and file names: build/game.exe names a file, it does not ask for a build.
std::string cue_text(const std::string & task) {
    std::string txt;
    std::stringstream ss(lower(task));
    for (std::string tok; ss >> tok;) {
        if (tok.find_first_of("/\\") != std::string::npos) continue;
        const size_t dot = tok.find('.');
        if (dot != std::string::npos && dot > 0) {
            size_t n = 0;
            while (dot + 1 + n < tok.size() && std::isalnum((unsigned char)tok[dot + 1 + n])) ++n;
            if (n >= 1 && n <= 5) tok = tok.substr(dot + 1 + n);  // the file name goes, punctuation after it stays
        }
        txt += tok + " ";
    }
    return txt;
}

// A cue at the start of a word (a prefix: "build" also finds "builds" and "building").
template <size_t N> bool has_cue(const std::string & txt, const char * const (&cues)[N]) {
    for (const char * c : cues)
        for (size_t at = txt.find(c); at != std::string::npos; at = txt.find(c, at + 1))
            if (at == 0 || !word_char(txt[at - 1])) return true;
    return false;
}

}  // namespace

bool is_operate_task(const std::string & task) {
    static const char * const operate[] = {"run", "launch", "start", "open", "screenshot", "capture", "close", "stop",
                                           "kill", "show", "list", "take", "save", "print", "link"};
    const std::string txt = cue_text(task);
    return has_cue(txt, operate) && !has_cue(txt, CHANGE_CUES);
}

bool is_docs_task(const std::string & task) {
    static const char * const docs[] = {"doc", "markdown", "readme", "mermaid", "obsidian", "vault", "diagram", "wiki"};
    return has_cue(cue_text(task), docs) || lower(task).find(".md") != std::string::npos;
}

bool is_question(const std::string & task) {
    static const char * const opening[] = {"what", "where", "which", "who", "when", "how", "is", "are", "does", "do",
                                           "can", "explain", "describe", "summarize", "summarise", "list", "show",
                                           "find", "count", "tell"};
    static constexpr size_t QUESTION_CHARS_MAX = 300;  // a longer text is a specification, not a question
    const size_t end = task.find_last_not_of(" \t\r\n");
    if (end == std::string::npos || task.size() > QUESTION_CHARS_MAX) return false;
    const std::string txt = cue_text(task);
    if (has_cue(txt, CHANGE_CUES)) return false;
    const std::string first = txt.substr(0, txt.find(' '));
    bool opens = false;
    for (const char * w : opening) opens = opens || first == w;
    return opens || task[end] == '?';
}

bool is_small_change(const std::string & task) {
    static constexpr size_t SMALL_CHARS_MAX = 600;  // a longer text is a specification with several parts
    static constexpr int SMALL_FILES_MAX = 1;
    // Work across many places, or a diagnosis whose cause is not known yet.
    static const char * const wide[] = {"all ", "every", "across", "whole", "entire", "codebase", "project-wide",
                                        "everywhere", "multiple", "several", "why", "crash", "hang", "freeze", "leak",
                                        "slow", "flaky", "intermittent", "regression", "investigate", "diagnose",
                                        "migrate", "rewrite", "port "};
    if (task.size() > SMALL_CHARS_MAX || infer_task_effort(task) == "high") return false;
    int files = 0;
    std::stringstream ss(task);
    for (std::string tok; ss >> tok;) {
        const size_t dot = tok.find('.');
        const bool named = tok.find_first_of("/\\") != std::string::npos ||
                           (dot != std::string::npos && dot > 0 && dot + 1 < tok.size() &&
                            std::isalpha((unsigned char)tok[dot + 1]));
        if (named) ++files;
    }
    return files <= SMALL_FILES_MAX && !has_cue(lower(task) + " ", wide);
}

route route_task(const std::string & title, int base, const std::string & effort_mode, const std::string & task,
                 bool have_light, int retries) {
    const std::string & text = task.empty() ? title : task;
    route r;
    std::tie(r.turns, r.effort) = stage_policy(title, base, effort_mode, task);
    const bool templated = starts(title, "Stage ") || starts(title, "Endless [") || starts(title, "Fix verify after") ||
                           starts(title, "Fix contract after");
    if (templated) {
        r.why = "pipeline stage";
    } else if (is_operate_task(text)) {
        r.light = true;
        r.why = "operate task";
    } else if (is_question(text)) {
        r.light = true;
        r.turns = std::min(base, QUESTION_TURNS);
        if (effort_mode == "auto") r.effort = "low";
        r.why = "short question";
    } else if (r.effort != "high" && is_docs_task(text) && is_small_change(text)) {
        r.light = true;
        r.why = "docs task";
    } else if (r.effort != "high" && is_small_change(text)) {
        r.light = true;
        r.why = "small change";
    } else {
        r.why = r.effort == "high" ? "design or debugging" : "code change";
    }
    if (r.light && !have_light) {
        r.light = false;
        r.why += ", no helper model installed";
    } else if (r.light && r.effort == "high") {
        r.light = false;
        r.why += ", effort " + r.effort;
    } else if (r.light && retries > 0) {
        r.light = false;  // the caller raises the effort of a retried task
        r.turns = std::max(r.turns, std::min(base, QUESTION_TURNS * 2));
        r.why += ", failed on the helper";
    }
    return r;
}

std::string generator_of(const std::string & command, const std::string & last) {
    const std::string c = lower(command);
    if (c.find("tts.py") != std::string::npos) return "voice Qwen3-TTS";
    if (c.find("gen_run.py") != std::string::npos) return "ComfyUI job";
    const size_t g = c.find("dx gen ");
    if (g == std::string::npos) return "";
    std::stringstream ss(c.substr(g + 7));
    std::string verb, recipe;
    ss >> verb >> recipe;
    if (verb == "wait" || verb == "redo" || verb == "post") return last.empty() ? "dx gen job" : last;
    if (verb != "make") return "";
    static const std::pair<const char *, const char *> labels[] = {
        {"concept", "image FLUX 3 Klein"}, {"edit", "image FLUX 3 Klein"}, {"icons", "image FLUX 3 Klein"},
        {"avatar", "image FLUX 3 Klein"},  {"sfx", "sfx Stable Audio 3"},  {"music", "music Stable Audio 3"},
        {"prop3d", "3d TRELLIS.2"}};
    for (const auto & [name, label] : labels)
        if (recipe == name) return label;
    return recipe.empty() ? "dx gen job" : "gen " + recipe;
}

std::string short_model(const std::string & name) { return name.substr(0, name.find('-')); }

route route_question(const std::string & question, bool have_light) {
    route r;
    if (infer_task_effort(question) == "high") {
        r.effort = "medium";
        r.why = "design or debugging question";
    } else if (has_cue(cue_text(question), CHANGE_CUES)) {
        r.light = have_light && is_small_change(question);
        r.effort = "low";
        r.why = r.light ? "asks for a small piece of code" : "asks for code or a fix";
    } else {
        r.light = have_light;
        r.effort = "low";
        r.why = have_light ? "light question" : "light question, no helper model installed";
    }
    return r;
}

std::pair<int, std::string> stage_policy(const std::string & title, int base, const std::string & effort_mode,
                                         const std::string & task) {
    auto share = [&](int lo, double f) { return std::min(base, std::max(lo, int(base * f))); };
    int turns = base;
    std::string eff;
    if (starts(title, "Stage 1/")) turns = std::min(base, std::max(10, base / 2)), eff = "high";
    else if (starts(title, "Stage 2/")) eff = "medium";
    else if (starts(title, "Stage 3/")) turns = share(8, 0.45), eff = "low";
    else if (starts(title, "Stage 4/")) turns = share(12, 0.65), eff = "medium";
    else if (starts(title, "Endless [1/5]")) turns = share(8, 0.40), eff = "low";
    else if (starts(title, "Endless [2/5]")) turns = share(12, 0.65), eff = "medium";
    else if (starts(title, "Endless [3/5]")) turns = share(10, 0.55), eff = "low";
    else if (starts(title, "Endless [4/5]")) eff = "medium";
    else if (starts(title, "Endless [5/5]")) turns = share(12, 0.65), eff = "medium";
    else if (is_operate_task(task.empty() ? title : task)) turns = std::min(base, OPERATE_TURNS), eff = "low";
    else eff = infer_task_effort(title + " " + task);
    std::string out = effort_mode == "auto" ? eff : effort_mode;
    if (out != "low" && out != "medium" && out != "high") out = "medium";
    return {turns, out};
}

std::string escalate_effort(const std::string & effort) {
    if (effort == "low") return "medium";
    if (effort == "medium" || effort == "high") return "high";
    return "medium";
}

std::optional<std::pair<int, std::string>> extension_for(const std::string & title, int budget, const std::string & effort,
                                                         int turns_used, bool finished, bool failed_verify, bool stuck,
                                                         const std::string & effort_mode, int continuations, bool changed) {
    // The first budget is a checkpoint, not the end. In auto mode low moves up to medium (the same prompt prefix, so
    // the cache stays); medium never moves up to high mid-task, because high changes the start of the prompt. A fixed
    // effort mode keeps its effort.
    if (finished || stuck || failed_verify || turns_used < budget) return std::nullopt;
    for (const char * p : {"Stage ", "Endless [", "Fix verify after", "Fix contract after"})
        if (starts(title, p)) return std::nullopt;
    const bool again = starts(title, CONTINUE_PREFIX);
    if (again && (!changed || continuations >= CONTINUE_MAX)) return std::nullopt;
    // A continuation keeps the size of the first extension.
    const int more = again ? std::max(OPERATE_TURNS, budget)
                     : budget <= OPERATE_TURNS ? OPERATE_TURNS
                                               : std::max(OPERATE_TURNS, budget / 2);
    return std::make_pair(more, effort_mode == "auto" && effort == "low" ? std::string("medium") : effort);
}

std::vector<stage> pipeline_stages(const std::string & goal) {
    const std::string g = "GOAL: " + goal + "\n\n";
    return {
        {"Stage 1/4: Explore & Architecture Plan",
         g + "Inspect the repository map above and slice key symbols and line ranges (`llm slice FILE SYMBOL`). If parts "
             "of the goal are already implemented in this repo, audit what already works and only plan the remaining "
             "items. Write a concise plan to `.llm-pipeline-plan.md` AND a machine-verifiable acceptance contract to "
             "`.llm-contract.json` (`{\"goal\": ..., \"criteria\": [{\"id\": \"C1\", \"description\": ..., "
             "\"verify_cmd\": ..., \"passed\": false}]}`). Each verify_cmd is one shell command, run from the repo root, "
             "that exits 0 only when the criterion is met (a test, a probe, a grep): the harness runs these commands "
             "itself after the last stage. Focus on exploration and planning."},
        {"Stage 2/4: Implementation",
         g + "Read `.llm-pipeline-plan.md` and `.llm-contract.json` and implement all planned changes cleanly across the "
             "target files. Follow existing conventions and keep edits focused."},
        {"Stage 3/4: Batched Build & Validation",
         g + "Run `llm verify .` and fix every compiler warning, linker error, and validation issue."},
        {"Stage 4/4: Independent QA & Runtime Verification",
         g + "You are running in a fresh, independent QA session. Read `.llm-contract.json` and `.llm-pipeline-plan.md`, "
             "run `llm verify .` (plus `llm probe <exe>` or `llm render --exe <exe>` if applicable), run every "
             "criterion's verify_cmd from `.llm-contract.json` and fix the code until each one passes, update "
             "`.llm-pipeline-plan.md`, and summarize results. Do not edit the criteria or `passed`: the harness runs the "
             "commands again after this stage and records the result."},
    };
}

std::vector<stage> parse_pipeline_file(const std::string & text) {
    std::vector<std::string> blocks;
    std::string cur;
    for (const auto & ln : split_lines(text)) {
        if (ln == "---") {
            blocks.push_back(cur);
            cur.clear();
        } else {
            cur += ln + "\n";
        }
    }
    blocks.push_back(cur);
    std::vector<std::string> kept;
    for (auto & b : blocks) {
        const size_t a = b.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) continue;
        b = b.substr(a);
        while (!b.empty() && std::isspace((unsigned char)b.back())) b.pop_back();
        kept.push_back(b);
    }
    std::vector<stage> out;
    for (size_t i = 0; i < kept.size(); ++i) {
        std::string first = kept[i].substr(0, kept[i].find('\n'));
        first.erase(0, first.find_first_not_of("# "));
        while (!first.empty() && std::isspace((unsigned char)first.back())) first.pop_back();
        out.push_back({"Stage " + std::to_string(i + 1) + "/" + std::to_string(kept.size()) + ": " + first.substr(0, 50),
                       kept[i]});
    }
    return out;
}

std::vector<card> split_cards(const std::string & text) {
    std::vector<card> out;
    bool in_card = false;
    bool fence = false;
    for (const auto & raw : split_lines(text)) {
        std::string ln = raw;
        if (!ln.empty() && ln.back() == '\r') ln.pop_back();
        if (starts(ln, "```")) fence = !fence;
        if (!fence && starts(ln, "## ")) {
            in_card = false;
            std::string h = ln.substr(3);
            if (starts(h, "Card ")) {
                size_t i = 5;
                int n = 0;
                while (i < h.size() && std::isdigit((unsigned char)h[i])) n = n * 10 + (h[i++] - '0');
                if (i > 5) {
                    while (i < h.size() && (h[i] == ':' || h[i] == '.' || h[i] == ' ' || h[i] == '-')) ++i;
                    out.push_back({n, h.substr(i), ""});
                    in_card = true;
                }
            }
        }
        if (in_card) out.back().body += ln + "\n";
    }
    for (auto & c : out)
        while (!c.body.empty() && std::isspace((unsigned char)c.body.back())) c.body.pop_back();
    return out;
}

std::string card_title(const std::string & pack, const card & c) {
    return (pack + " card " + std::to_string(c.number) + ": " + c.title).substr(0, 120);
}

std::string card_task(const fs::path & pack_path, const card & c) {
    std::string body = c.body;
    if (body.size() > 8000) body = body.substr(0, body.rfind('\n', 8000)) + "\n[... cut: read the rest in the pack]";
    // "implement" keeps the task a change task: a card with only run or show words is still work on the code.
    return "Implement card " + std::to_string(c.number) + " of the task pack " + pack_path.generic_string() +
           ": only this card, then end with a summary. Its earlier cards are done or are tasks of their own. The pack's "
           "sections before its first card hold rules and decisions that every card follows: read those that this card "
           "names. The card, word for word:\n\n" + body;
}

std::string pack_goal(const std::string & title) {
    const size_t at = title.find(" card ");
    if (at == std::string::npos || at == 0) return "";
    size_t i = at + 6;
    if (i >= title.size() || !std::isdigit((unsigned char)title[i])) return "";
    while (i < title.size() && std::isdigit((unsigned char)title[i])) ++i;
    if (i >= title.size() || title[i] != ':') return "";
    return title.substr(0, at) + ": all cards";
}

const std::vector<stage> & endless_phases(bool vulkan) {
    static const std::vector<stage> vk = {
        {"Endless [1/5]: Build & Shader Hygiene",
         "Run `llm verify .` to compile the project and validate all shaders. Fix every compiler warning, linker error, "
         "and SPIR-V/GLSL/HLSL validation issue. If everything already builds and validates with zero warnings, report "
         "`NO_CHANGES_NEEDED`."},
        {"Endless [2/5]: Vulkan Validation & Runtime Safety",
         "Run the engine with Vulkan validation layers enabled (`llm render --exe <exe>`) and the tests (`llm verify .`). "
         "Eliminate any VUID validation errors, synchronization hazards, uninitialized memory, or resource leaks. If none "
         "exist, report `NO_CHANGES_NEEDED`."},
        {"Endless [3/5]: Visual & Headless Render Verification",
         "Verify rendering and frame output (`llm render --exe <exe> --inspect \"Check for black screen, geometry "
         "artifacts, or broken lighting/UI.\"`). Fix any visual or frame-output defects. If rendering is clean or not "
         "applicable, report `NO_CHANGES_NEEDED`."},
        {"Endless [4/5]: Test Coverage & Edge-Case Hardening",
         "Inspect existing tests and critical engine/game modules via `llm map .` and `llm slice`. Add targeted unit or "
         "smoke tests for untested edge cases, run verification, and ensure 100% pass rate. If coverage is already "
         "solid, report `NO_CHANGES_NEEDED`."},
        {"Endless [5/5]: Simplification, Performance & Architecture Docs",
         "Audit hot loops and complex functions for unnecessary allocations, redundant state binds, or dead code. Keep "
         "edits small, safe, and verified with `llm verify .`. Update `docs/ARCHITECTURE.md` if architecture changed. If "
         "no safe simplification is warranted, report `NO_CHANGES_NEEDED`."},
    };
    static const std::vector<stage> console = {
        {"Endless [1/5]: Build & Compiler Hygiene",
         "Run `llm verify .` to build the project with strict warnings and run the smoke test. Fix every compiler "
         "warning, linker error, or test failure. If everything already builds and passes with zero warnings, report "
         "`NO_CHANGES_NEEDED`."},
        {"Endless [2/5]: Runtime Safety & Input Stress Testing",
         "Exercise the binary and test suite with edge inputs (EOF, invalid choices, boundary stats/states, flags) using "
         "`llm probe <exe> --stdin \"...\"` or `llm verify .`. Eliminate any crashes, hangs, out-of-bounds accesses, or "
         "unreachable states. If runtime safety is solid, report `NO_CHANGES_NEEDED`."},
        {"Endless [3/5]: TUI Layout & Output Geometry Verification",
         "Run `llm probe <exe> --stdin \"1\\n1\\nq\\n\"` (and `--no-color` / mode flags if supported) to verify uniform "
         "box widths, proper word/line wrapping, and reachable UI states. Fix any panel overflow or alignment defects. If "
         "output geometry is clean, report `NO_CHANGES_NEEDED`."},
        {"Endless [4/5]: Test Coverage & Edge-Case Hardening",
         "Inspect existing tests and critical modules via `llm map .` and `llm slice`. Add targeted unit or smoke tests "
         "for untested edge cases, run `llm verify .`, and ensure 100% pass rate. If coverage is already solid, report "
         "`NO_CHANGES_NEEDED`."},
        {"Endless [5/5]: Simplification, Performance & Architecture Docs",
         "Audit hot loops and complex functions for unnecessary allocations, duplicate work, or dead code. Keep edits "
         "small, safe, and verified with `llm verify .`. Update `docs/ARCHITECTURE.md` if architecture changed. If no "
         "safe simplification is warranted, report `NO_CHANGES_NEEDED`."},
    };
    return vulkan ? vk : console;
}

bool repo_has_vulkan(const fs::path & repo) {
    static const char * const shader_ext[] = {".vert", ".frag", ".comp", ".geom", ".tesc", ".tese", ".rgen", ".rmiss",
                                              ".rchit", ".rahit", ".rint", ".rcall", ".mesh", ".task", ".glsl", ".hlsl",
                                              ".slang", ".spv"};
    static const char * const cpp_ext[] = {".h", ".hh", ".hpp", ".hxx", ".inl", ".ipp", ".c",
                                           ".cc", ".cpp", ".cxx", ".cppm", ".ixx", ".cmake"};
    static const char * const tokens[] = {"vkCreateInstance", "vkCreateDevice", "VK_KHR_", "find_package(Vulkan",
                                          "Vulkan::Vulkan"};
    for (const auto & rel : repo::files(repo)) {
        const fs::path p(rel);
        const std::string ext = lower(p.extension().string());
        for (const char * e : shader_ext)
            if (ext == e) return true;
        bool code = p.filename() == "CMakeLists.txt";
        for (const char * e : cpp_ext) code = code || ext == e;
        if (!code) continue;
        std::error_code ec;
        if (fs::file_size(repo / p, ec) > 500000 || ec) continue;
        std::ifstream f(repo / p, std::ios::binary);
        std::string text(65536, '\0');
        f.read(text.data(), std::streamsize(text.size()));
        text.resize(size_t(f.gcount()));
        for (const char * t : tokens)
            if (text.find(t) != std::string::npos) return true;
    }
    return false;
}

// ---- git

std::string git(const fs::path & repo, const std::vector<std::string> & args, int * exit_code) {
    const std::u8string u = repo.u8string();  // proc::run reads its arguments as UTF-8
    std::vector<std::string> argv = {"git", "-C", std::string(u.begin(), u.end())};
    argv.insert(argv.end(), args.begin(), args.end());
    const auto r = proc::run(argv, repo, 120000, nullptr, 4 * 1024 * 1024);
    if (exit_code) *exit_code = r.exit_code;
    return r.output;
}

bool is_git(const fs::path & repo) {
    std::error_code ec;
    return fs::exists(repo / ".git", ec);
}

std::string head(const fs::path & repo) {
    if (!is_git(repo)) return "";
    int rc = 0;
    std::string h = git(repo, {"rev-parse", "HEAD"}, &rc);
    while (!h.empty() && std::isspace((unsigned char)h.back())) h.pop_back();
    return rc == 0 ? h : "";
}

std::vector<std::string> untracked_sources(const fs::path & repo) {
    int rc = 0;
    const std::string out = git(repo, with_pathspec({"ls-files", "--others", "--exclude-standard", "-z"}), &rc);
    return rc == 0 ? split_nul(out) : std::vector<std::string>{};
}

bool tree_clean(const fs::path & repo) {
    if (!is_git(repo)) return false;
    int rc = 0;
    const std::string st = git(repo, {"status", "--porcelain", "--untracked-files=no"}, &rc);
    if (rc != 0 || st.find_first_not_of(" \t\r\n") != std::string::npos) return false;
    const std::string u = git(repo, with_pathspec({"ls-files", "--others", "--exclude-standard", "-z"}), &rc);
    return rc == 0 && split_nul(u).empty();
}

std::string checkpoint(const fs::path & repo, const std::string & label, bool started_clean) {
    if (!is_git(repo) || tree_clean(repo)) return "";
    if (!started_clean) return "[no auto-commit: the tree already had your uncommitted changes]";
    git(repo, {"add", "-u"});  // changes to tracked files, whatever their type
    const auto fresh = untracked_sources(repo);
    for (size_t i = 0; i < fresh.size(); i += 100) {
        std::vector<std::string> a = {"add", "--"};
        a.insert(a.end(), fresh.begin() + long(i), fresh.begin() + long(std::min(fresh.size(), i + 100)));
        git(repo, a);
    }
    const std::string msg = "auto: " + label.substr(0, 60);
    int rc = 0;
    git(repo, {"commit", "-m", msg}, &rc);
    return rc == 0 ? "[git checkpoint committed: " + msg + "]" : "";
}

std::string rollback(const fs::path & repo, const std::string & commit, bool started_clean) {
    if (commit.empty() || !is_git(repo)) return "";
    if (!started_clean)  // reset --hard would also destroy the user's own uncommitted work
        return "[git rollback skipped: the tree had uncommitted changes before this pass; review `git diff`]";
    git(repo, {"reset", "--hard", commit});
    // The pass started clean, so every untracked source file now was created by it. Build outputs and ignored files stay.
    git(repo, with_pathspec({"clean", "-fd"}));
    return "[git rollback: reverted failed pass to " + commit.substr(0, 8) + "]";
}

void exclude_own_files(const fs::path & repo) {
    // In a linked worktree ".git" is a file: git names the exclude file that the worktree uses.
    fs::path exc = repo / ".git" / "info" / "exclude";
    std::error_code ec;
    if (fs::is_regular_file(repo / ".git", ec)) {
        int rc = 1;
        const std::string out = git(repo, {"rev-parse", "--path-format=absolute", "--git-path", "info/exclude"}, &rc);
        std::string line, last;  // git may print warnings first: the path is the last line (getline clears `line` at the end)
        for (std::stringstream ss(out); std::getline(ss, line);) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty()) last = line;
        }
        line = last;
        if (rc != 0 || line.empty()) return;
        exc = fs::path(std::u8string(line.begin(), line.end()));
    }
    if (!fs::is_regular_file(exc, ec)) return;
    const std::string content = read_file(exc);
    std::string add;
    for (const char * p : {".llm-memory.md", ".llm-pipeline-plan.md", ".llm-contract.json", ".llm-tui-state.json",
                           ".llm-repomap-cache.json", ".scratch/"})
        if (content.find(p) == std::string::npos) add += std::string(p) + "\n";
    if (add.empty()) return;
    std::ofstream f(exc, std::ios::binary | std::ios::app);
    f << "\n" << add;
}

// ---- verify gate

bool stamp_fresh(const fs::path & repo) {
    std::error_code ec;
    const auto stamp = fs::last_write_time(repo / ".scratch" / ".last_verify_ok", ec);
    if (ec) return false;
    int rc = 0;
    const std::string out = git(repo, with_pathspec({"status", "--porcelain", "-z", "--untracked-files=all"}), &rc);
    if (rc != 0) return false;
    const auto toks = split_nul(out);
    fs::file_time_type newest = fs::file_time_type::min();
    for (size_t i = 0; i < toks.size(); ++i) {
        const std::string & t = toks[i];
        if (t.size() < 4) continue;
        const std::string st = t.substr(0, 2), rel = t.substr(3);
        if (st[0] == 'R' || st[0] == 'C') ++i;  // -z puts the rename source in its own entry
        if (st.find('D') != std::string::npos || starts(rel, ".scratch/") || starts(rel, ".llm-")) continue;
        const auto m = fs::last_write_time(repo / utf8_path(rel), ec);
        if (ec) return false;
        newest = std::max(newest, m);
    }
    return stamp > newest;
}

verify_result verify_gate(const fs::path & self, const fs::path & repo, const std::atomic<bool> & stop) {
    verify_result v;
    if (stamp_fresh(repo)) {
        v.ok = true;
        return v;
    }
    if (stop) {
        v.stopped = true;
        return v;
    }
    v.ran = true;
    const auto r = proc::run({self.string(), "verify", repo.string()}, repo, VERIFY_TIMEOUT_S * 1000, &stop, 1024 * 1024);
    if (r.stopped) {
        v.stopped = true;
        return v;
    }
    if (r.timed_out) {
        v.tail = "verify timed out after 30 min";
        return v;
    }
    v.ok = r.exit_code == 0;
    v.tail = tail(r.output, 40);
    return v;
}

// ---- contract gate

std::string contract_fix_task(const std::vector<check::criterion> & failed) {
    std::string lines;
    for (const auto & c : failed) {
        lines += "- " + c.id + " " + c.description + "\n  command: " + (c.command.empty() ? "(none)" : c.command) +
                 "\n  result:\n";
        for (const auto & ln : split_lines(c.tail.empty() ? "(no output)" : c.tail)) lines += "    " + ln + "\n";
    }
    return "The harness ran the acceptance criteria in `.llm-contract.json`; these fail:\n" + lines +
           "\nFix the code so that each command passes. Do not edit the criteria or their commands, and do not edit "
           "`passed`: the harness runs the commands again and sets it.";
}

std::string contract_fix_title(const std::string & title) {
    if (starts(title, "Fix contract after")) return title;
    return "Fix contract after " + (title.empty() ? std::string("Stage 4/4") : title);
}

static std::string base_stage(std::string t) {
    for (bool again = true; again;) {
        again = false;
        for (const char * p : {CONTINUE_PREFIX, "Fix verify after ", "Fix contract after "})
            if (starts(t, p)) {
                t.erase(0, std::strlen(p));
                again = true;
            }
    }
    return t;
}

bool is_pipeline_stage(const std::string & title) { return starts(base_stage(title), "Stage "); }

bool is_final_stage(const std::string & title) {
    return starts(title, "Fix contract after") || starts(base_stage(title), "Stage 4/");
}

// ---- memory

void write_checkpoint(const fs::path & repo, const memory_state & st, const std::string & next_step) {
    // Repeated endless passes would list the same phase again and again: for titles that repeat by design keep only
    // the latest entry. User tasks keep every entry (their titles can repeat for different work).
    std::vector<std::optional<std::string>> keep;
    std::map<std::string, size_t> latest;
    for (const auto & s : st.completed) {
        std::string key;
        if (starts(s, "Endless [") || (starts(s, "Stage ") && s.size() > 6 && std::isdigit((unsigned char)s[6]))) {
            const size_t e = starts(s, "Endless [") ? s.find(']') : s.find(':');
            if (e != std::string::npos) key = s.substr(0, e + 1);
        } else if (starts(s, "Fix verify after ")) {
            key = s.substr(0, s.find(':'));
        }
        if (!key.empty() && latest.count(key)) keep[latest[key]].reset();
        if (!key.empty()) latest[key] = keep.size();
        keep.push_back(s);
    }
    std::vector<std::string> done;
    for (auto & k : keep)
        if (k) done.push_back(*k);

    std::string out = "# Autonomous Pipeline Memory Checkpoint\n## Active Goal\n" +
                      (st.goal.empty() ? std::string("Continuous codebase improvement & verification") : st.goal) +
                      "\n## Completed Milestones\n";
    if (done.empty()) out += "- (none yet)\n";
    for (size_t i = done.size() > 15 ? done.size() - 15 : 0; i < done.size(); ++i) out += "- " + done[i] + "\n";
    out += "\n## Blocked / Oscillating Issues (Skip for now)\n";
    if (st.blocked.empty()) out += "- (none)\n";
    for (size_t i = st.blocked.size() > 10 ? st.blocked.size() - 10 : 0; i < st.blocked.size(); ++i)
        out += "- " + st.blocked[i] + "\n";
    if (!st.goal_base.empty()) {
        int rc = 0;
        const std::string stat = git(repo, {"diff", "--stat=100", st.goal_base}, &rc);
        if (rc == 0) {
            std::vector<std::string> lines;
            for (const auto & l : split_lines(stat))
                if (l.find_first_not_of(" \t") != std::string::npos) lines.push_back(l);
            if (lines.size() > 30) {
                const std::string last = lines.back();
                const size_t more = lines.size() - 29;
                lines.resize(29);
                lines.push_back(" ... " + std::to_string(more) + " more");
                lines.push_back(last);
            }
            std::vector<std::string> fresh;
            for (const auto & f : split_lines(git(repo, {"ls-files", "--others", "--exclude-standard"})))
                if (!f.empty() && !starts(f, ".scratch/") && !starts(f, ".llm-")) fresh.push_back(f);
            if (!fresh.empty()) {
                std::string n = " new untracked: ";
                for (size_t i = 0; i < fresh.size() && i < 12; ++i) n += (i ? ", " : "") + fresh[i];
                if (fresh.size() > 12) n += " ...";
                lines.push_back(n);
            }
            if (!lines.empty()) {
                out += "\n## Changes Since The Goal Started (git, exact)\n```\n";
                for (const auto & l : lines) out += l + "\n";
                out += "```\n";
            }
        }
    }
    if (!st.last_handoff.empty()) out += "\n## Last Handoff Note\n" + st.last_handoff.substr(0, 4000) + "\n";
    out += "\n## Latest Worker Summary\n" + (st.last_summary.empty() ? std::string("(none)") : st.last_summary.substr(0, 2000));
    out += "\n\n## Next Immediate Action\n" + next_step;
    out += "\n\n## Current Repository Map\n" + repo::map(repo, 2600) + "\n";
    write_file(repo / ".llm-memory.md", out);
}

std::string read_memory(const fs::path & repo) {
    std::string s = read_file(repo / ".llm-memory.md");
    while (!s.empty() && std::isspace((unsigned char)s.back())) s.pop_back();
    return s;
}

void save_state(const fs::path & repo, const memory_state & st) {
    auto last = [](const std::vector<std::string> & v, size_t n) {
        return std::vector<std::string>(v.size() > n ? v.end() - long(n) : v.begin(), v.end());
    };
    const json j = {{"active_goal", st.goal},
                    {"goal_base", st.goal_base},
                    {"completed_steps", last(st.completed, 30)},
                    {"blocked_items", last(st.blocked, 20)},
                    {"endless_phase_idx", st.endless_phase},
                    {"effort_mode", st.effort_mode},
                    {"last_handoff", st.last_handoff}};
    write_file(repo / ".llm-tui-state.json", j.dump(2));
}

memory_state load_state(const fs::path & repo) {
    memory_state st;
    const json j = json::parse_no_throw(read_file(repo / ".llm-tui-state.json"));
    if (j.is_discarded() || !j.is_object()) return st;
    st.goal = j.value("active_goal", "");
    st.goal_base = j.value("goal_base", "");
    st.completed = strings_of(j, "completed_steps");
    st.blocked = strings_of(j, "blocked_items");
    if (j.contains("endless_phase_idx") && j.at("endless_phase_idx").is_number_integer())
        st.endless_phase = j.at("endless_phase_idx").get<int>();
    st.effort_mode = j.value("effort_mode", "auto");
    st.last_handoff = j.value("last_handoff", "");
    return st;
}

std::string state_hash(const fs::path & repo, const std::string & extra) {
    std::string sig;
    if (is_git(repo)) sig = git(repo, {"status", "--porcelain"}) + git(repo, {"diff", "--stat"});
    else sig = repo::source_hash(repo);
    return fnv_hex(sig + extra);
}

void cleanup_scratch(const fs::path & repo) {
    std::error_code ec;
    fs::remove_all(repo / ".scratch", ec);
}

}  // namespace llm::pipeline
