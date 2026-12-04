// llm: the local model harness in one program.
//
//   llm ask [options] "question"     answer one question (text, optionally an image)
//   llm host [--ctx N] [--no-draft] [--no-ngram] [--no-vision] [--reserve-gb N] [--verbose]   own the model and serve other llm processes
//   llm agent [options] "task"       work on a task in a repository with the built-in tools, then report
//   llm permissions [ask | KEY on|off]   show or change what the agent may do without asking
//   llm status | stop                ask the running owner; stop frees the model's memory
//   Every model command takes --model NAME (part of a model's folder name); the default is the largest model.
//   When a helper model (under 16 GB) is also installed, a router (pipeline::route_task, route_question) sends light
//   work to it: `llm ask` questions without code or design cues, and the TUI's operate tasks and short questions.
//   --model, or an effort above low, keeps the main model.
//   llm models                       show the model files that were found
//   llm --version
//
// ask options: --image FILE, --effort low|medium|high, --stats, --thinking (show the model's reasoning),
//              --ctx N, --no-draft, --no-vision, --verbose (engine log), --local (load the model in this process)
// Without --local, ask uses the running owner and starts one in the background when none runs.

#include "agent.h"
#include "backlog.h"
#include "base64.hpp"
#include "check.h"
#include "dirs.h"
#include "daily.h"
#include "fetch.h"
#include "repomap.h"
#include "repos.h"
#include "screen_cli.h"
#include "supervisor.h"
#include "selftest.h"
#include "tui.h"
#include "host.h"
#include "memory.h"
#include "owner.h"
#include "permissions.h"
#include "pick.h"
#include "pipeline.h"
#include "resources.h"
#include "server-common.h"
#include "settings.h"
#include "vault.h"
#include "web.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;

static std::atomic<bool> g_interrupted{false};

static void on_signal(int) {
    if (g_interrupted.exchange(true)) {
        std::_Exit(130);  // second Ctrl+C: leave at once
    }
}

static fs::path exe_dir(const char * argv0) {
#if defined(_WIN32)
    wchar_t buf[32768];
    const DWORD n = GetModuleFileNameW(nullptr, buf, DWORD(std::size(buf)));
    if (n > 0 && n < std::size(buf)) {
        return fs::path(std::wstring(buf, n)).parent_path();
    }
#else
    std::error_code ec;
    const fs::path self = fs::read_symlink("/proc/self/exe", ec);
    if (!ec) {
        return self.parent_path();
    }
#endif
    return fs::absolute(argv0).parent_path();
}

static int usage(int code) {
    std::fputs("usage: llm ask [--image FILE] [--effort low|medium|high] [--stats] [--thinking] [--no-web]\n"
               "               [--no-pick] [--pick-to FILE] [--local] [model options] \"question\"\n"
               "       llm agent [--task-file FILE | \"task\"] [--dir REPO] [--max-turns N] [--effort low|medium|high]\n"
               "                 [--reserve-gb N] [--local] [--compact-tokens N] [--no-cool-down]\n"
               "       llm permissions [ask | KEY on|off]\n"
               "       llm request [--model NAME] FILE|-    (raw OpenAI chat request, response JSON on stdout)\n"
               "       llm shell-init fish                  (`ask` function: picked commands land on the prompt)\n"
               "       llm verify [REPO] [--preset NAME]    (build + tests + shaders; VERIFY SUMMARY: PASS|FAIL)\n"
               "       llm probe EXE [--stdin \"1\\nq\\n\"] [--timeout S] [--dir REPO]   (scripted run of a console program)\n"
               "       llm contract [check] [--dir REPO]   (show .llm-contract.json; check runs every verify_cmd)\n"
               "       llm map [REPO] [--max-chars N] [--focus TEXT]   (ranked symbol map with line ranges)\n"
               "       llm slice FILE SYMBOL|START:END [--dir REPO]    (one function, class or line range)\n"
               "       llm shader [REPO]                    (compile-check every shader stage)\n"
               "       llm repos [--refresh]                (the repos llm knows; REPO can be a short name)\n"
               "       llm web search \"query\" [--max N] | fetch URL [--query Q] [--max-chars N] | lib NAME\n"
               "       llm vault [list | search WORDS | read NOTE | note PATH [--append] TEXT|- | sync [REPO]]\n"
               "                 [--vault PATH|NAME|off] [--max N] [--max-chars N] [--commits N]   (Obsidian notes)\n"
               "       llm auto [add [REPO] [--priority N] | list | backlog [REPO] | item [REPO] \"TITLE\" [--check CMD]\n"
               "                | split [REPO] PACK.md [--check CMD]   (1 item per \"## Card N\" section; check: llm verify)\n"
               "                | daily [--date YYYY-MM-DD] | answers] [--vault PATH|NAME]   (goals, backlog and daily note)\n"
               "       llm auto run|start [--once] [--dry-run] [--project NAME] [--until HH:MM] [--report-at HH:MM]\n"
               "                [--steps repair,review,docs,tests,propose]\n"
               "       llm auto status | pause | resume | stop [--now]   (the supervisor of unattended work)\n"
               "       llm auto stats [--days N] [--project NAME]   (pass rate, first-try rate, turns, idle share)\n"
               "       llm tui [REPO] [--effort auto|low|medium|high] [--endless] [--ask] [--max-turns N] [--task-file FILE]\n"
               "               [--pipeline FILE] [--task-title TEXT] [--local] [--vault PATH|NAME|off] [--continue]\n"
               "               [--compact-tokens N] [--no-cool-down] [--cards PACK.md] [model options]\n"
               "               (--compact-tokens: clear a task's context with a handoff note at N tokens, 0 never;\n"
               "                --cards: 1 task per \"## Card N\" section of a task pack)\n"
               "               (the agent prompt; --continue goes on with the work that the last TUI here left)\n"
               "       llm shot \"TITLE\" | --screen | --monitor N | --list  [--region X,Y,W,H] [--out FILE] [--inspect Q]\n"
               "       llm win list | llm win \"TITLE\" ACTION [ARGS]   (wait, focus, click X Y, type, key, close, ...)\n"
               "       llm launch EXE [ARGS] [-d REPO] [--monitor N] [--shot FILE] [-- PROGRAM OPTIONS]   (detached)\n"
               "       llm render [REPO] [--exe EXE] [--wait S] [--inspect Q]   (run with validation layers, capture)\n"
               "       llm perf [REPO] [--exe EXE] [ARGS]   (wall time and output of one run)\n"
               "       llm x [-d REPO] -- COMMAND ...       (a command in the repo with its toolchain on PATH)\n"
               "       llm host [--ctx N] [--no-draft] [--no-ngram] [--no-vision] [--reserve-gb N] [--verbose]\n"
               "       llm status | stop\n"
               "       llm models\n"
               "       llm fetch [NAME | REPO PATTERN... [--as NAME]] [--dir ROOT] [--verify] | --list\n"
               "                                            (model files from Hugging Face, SHA-256 checked, resumable)\n"
               "       llm --version\n"
               "model options: --model NAME --ctx N --reserve-gb N --no-draft --no-ngram --no-vision --verbose\n",
               code ? stderr : stdout);
    return code;
}

static std::string mime_of(const fs::path & p) {
    std::string e = p.extension().string();
    for (auto & c : e) c = char(std::tolower((unsigned char)c));
    if (e == ".jpg" || e == ".jpeg") return "image/jpeg";
    if (e == ".webp") return "image/webp";
    if (e == ".gif") return "image/gif";
    return "image/png";
}

static int cmd_models(const fs::path & dir) {
    const auto roots = llm::model_roots(dir);
    const auto models = llm::list_models(roots);
    if (models.empty()) {
        std::fputs("no model found; looked in:\n", stderr);
        for (const auto & r : roots) std::fprintf(stderr, "  %s\n", r.string().c_str());
        std::fputs("download one with: llm fetch   (llm fetch --list shows the known models)\n", stderr);
        return 1;
    }
    for (const auto & m : models) {
        std::printf("%s%s  (%.1f GB)\n  weights  %s\n  vision   %s\n  drafter  %s\n", m.name.c_str(),
                    m.main ? "  [main]" : m.helper ? "  [helper: llm ask, operate tasks, small changes]" : "", double(m.size) / 1e9,
                    m.weights.string().c_str(),
                    m.mmproj.empty() ? "(none)" : m.mmproj.string().c_str(),
                    m.drafter.empty() ? "(none)" : m.drafter.string().c_str());
    }
    return 0;
}

// Options that every command working with a model takes.
struct model_opts {
    std::string want;         // --model NAME: part of a model's folder name; empty: the main model
    int ctx = 0;              // --ctx N; 0: the model's default
    double reserve_gb = -1;   // --reserve-gb N; below 0: the default
    bool no_draft = false, no_ngram = false, no_vision = false, verbose = false;
};

// Takes the shared option at args[i] (and its value). True when it was one.
static bool model_option(const std::vector<std::string> & args, size_t & i, model_opts & o) {
    const std::string & a = args[i];
    auto value = [&]() -> std::string {
        if (i + 1 >= args.size()) {
            std::fprintf(stderr, "llm: %s needs a value\n", a.c_str());
            std::exit(2);
        }
        return args[++i];
    };
    if (a == "--model") o.want = value();
    else if (a == "--ctx") o.ctx = std::stoi(value());
    else if (a == "--reserve-gb") o.reserve_gb = std::stod(value());
    else if (a == "--no-draft") o.no_draft = true;
    else if (a == "--no-ngram") o.no_ngram = true;
    else if (a == "--no-vision") o.no_vision = true;
    else if (a == "--verbose") o.verbose = true;
    else return false;
    return true;
}

// The command line that starts the owner of model m with these engine settings.
static std::vector<std::string> owner_command(const fs::path & dir, const llm::model_files & m,
                                              const llm::engine_settings & s, bool verbose) {
#if defined(_WIN32)
    const fs::path exe = dir / "llm.exe";
#else
    const fs::path exe = dir / "llm";
#endif
    std::vector<std::string> c = {exe.string(), "host", "--model", m.name, "--ctx", std::to_string(s.ctx),
                                  "--reserve-gb", std::to_string(s.reserve_gb)};
    if (!s.drafting) c.push_back("--no-draft");
    if (!s.ngram) c.push_back("--no-ngram");
    if (!s.vision) c.push_back("--no-vision");
    if (verbose) c.push_back("--verbose");
    return c;
}

// The model a command works with, its settings, and how to reach its owner.
struct resolved {
    llm::model_files model;
    llm::engine_settings s;
    llm::owner_ref owner;
};

static resolved resolve_for(const fs::path & dir, const llm::model_files & m, const model_opts & o) {
    resolved r{m, llm::settings_for(m), {}};
    if (o.ctx > 0) r.s.ctx = o.ctx;
    if (o.reserve_gb >= 0) r.s.reserve_gb = o.reserve_gb;
    if (o.no_draft) r.s.drafting = false;
    if (o.no_ngram) r.s.ngram = false;
    if (o.no_vision) r.s.vision = false;
    r.owner.sock = llm::socket_for(m);
    r.owner.start_cmd = owner_command(dir, m, r.s, o.verbose);
    return r;
}

// The helper model for a light request: only when the user named no model and a helper is installed.
static std::optional<resolved> resolve_helper(const fs::path & dir, const model_opts & o) {
    if (!o.want.empty()) return std::nullopt;
    const auto m = llm::find_helper(llm::model_roots(dir));
    if (!m) return std::nullopt;
    return resolve_for(dir, *m, o);
}

static std::optional<resolved> resolve(const fs::path & dir, const model_opts & o) {
    const auto m = llm::find_model(llm::model_roots(dir), o.want);
    if (!m) {
        if (o.want.empty()) {
            cmd_models(dir);
        } else {
            std::fprintf(stderr, "llm: no installed model matches \"%s\". Installed:\n", o.want.c_str());
            for (const auto & x : llm::list_models(llm::model_roots(dir))) std::fprintf(stderr, "  %s\n", x.name.c_str());
        }
        return std::nullopt;
    }
    return resolve_for(dir, *m, o);
}

// Loads the model into this process (the --local mode). Empty string means OK.
static std::string load_local(llm::host & h, resolved & r, bool verbose) {
    std::fputs("loading the model...\n", stderr);
    if (std::string err = llm::mem::prepare(r.model, r.s); !err.empty()) return err;
    return h.load(llm::engine_args(r.model, r.s), llm::chat_template_for(r.model), verbose);
}

static int cmd_host(const fs::path & dir, const std::vector<std::string> & args) {
    model_opts o;
    for (size_t i = 0; i < args.size(); ++i) {
        if (!model_option(args, i, o)) {
            std::fprintf(stderr, "llm host: unknown option %s\n", args[i].c_str());
            return 2;
        }
    }
    auto r = resolve(dir, o);
    if (!r) return 1;
    return llm::run_owner(r->model, r->s, o.verbose, g_interrupted);
}

// Sends an OpenAI chat request body (a file, or - for stdin) through the owner and prints the response JSON, for
// scripts and tests. The body's "stream" must be false.
static int cmd_request(const fs::path & dir, const std::vector<std::string> & args) {
    model_opts o;
    std::string file;
    for (size_t i = 0; i < args.size(); ++i) {
        if (model_option(args, i, o)) continue;
        if (!file.empty() || (args[i].rfind("--", 0) == 0 && args[i] != "-")) {
            std::fputs("usage: llm request [--model NAME] FILE|-   (an OpenAI chat request body, \"stream\": false)\n",
                       stderr);
            return 2;
        }
        file = args[i];
    }
    if (file.empty()) {
        std::fputs("usage: llm request [--model NAME] FILE|-\n", stderr);
        return 2;
    }
    std::string body;
    if (file == "-") {
        body.assign(std::istreambuf_iterator<char>(std::cin), std::istreambuf_iterator<char>());
    } else {
        std::ifstream f(file, std::ios::binary);
        if (!f) { std::fprintf(stderr, "llm request: cannot read %s\n", file.c_str()); return 1; }
        body.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    auto r = resolve(dir, o);
    if (!r) return 1;
    std::string out;
    if (!llm::complete_owner(body, r->owner, g_interrupted, out)) {
        std::fprintf(stderr, "llm request: %s\n", out.c_str());
        return 1;
    }
    std::fputs(out.c_str(), stdout);
    std::fputs("\n", stdout);
    return 0;
}

static int cmd_simple(const fs::path & dir, const std::string & op, const std::vector<std::string> & args) {
    model_opts o;
    for (size_t i = 0; i < args.size(); ++i) {
        if (!model_option(args, i, o)) {
            std::fprintf(stderr, "llm %s: unknown option %s\n", op.c_str(), args[i].c_str());
            return 2;
        }
    }
    auto r = resolve(dir, o);
    if (!r) return 1;
    const std::string reply = llm::owner_request(op, r->owner.sock);
    if (reply.empty()) {
        std::printf(op == "stop" ? "%s is not loaded\n" : "no owner of %s is running\n", r->model.name.c_str());
        return op == "stop" ? 0 : 1;
    }
    if (op == "stop") std::printf("stopped %s: its memory is free\n", r->model.name.c_str());
    else std::puts(reply.c_str());
    return 0;
}

// The OS as the model should see it: "Windows", or the PRETTY_NAME of /etc/os-release ("Arch Linux").
static std::string os_name() {
#if defined(_WIN32)
    return "Windows";
#else
    std::ifstream f("/etc/os-release");
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("PRETTY_NAME=", 0) == 0) {
            std::string v = line.substr(12);
            if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
            return v;
        }
    }
    return "Linux";
#endif
}

static void print_stats(const llm::timings & t) {
    std::fprintf(stderr, "prompt %d tok (%d cached) at %.1f t/s; answer %d tok at %.1f t/s", t.prompt_tokens,
                 t.cached_tokens, t.prompt_per_s, t.predicted_tokens, t.predicted_per_s);
    if (t.draft_tokens > 0) std::fprintf(stderr, "; drafts %d/%d accepted", t.draft_accepted, t.draft_tokens);
    std::fputs("\n", stderr);
}

static std::string today() {
    const std::time_t now = std::time(nullptr);
    char buf[16];
    std::strftime(buf, sizeof buf, "%Y-%m-%d", std::localtime(&now));
    return buf;
}

// System prompt of `llm ask`. The OS is named so that install answers fit it (pacman on Arch, winget on Windows).
static std::string ask_system(bool web) {
    std::string s = "Today is " + today() + ". The user's system: " + os_name() + ". Answer concisely and accurately.";
    if (web) {
        s += " You have web tools. Use them when the answer needs current or external information (package names, "
             "install steps, latest versions, recent issues, documentation you are unsure about); skip them for things "
             "you know well. Search first, read the one or two most relevant pages, then answer. Cite the URLs you used.";
    }
    return s;
}

static constexpr int WEB_ROUNDS = 6;  // searches and page reads before the model must answer

// A chat in which the model may call the web tools. Each call is shown on stderr as a [web] line. The last allowed
// round has no tools, so the model answers with what it found. Empty string means OK.
static std::string chat_with_web(const llm::agent::complete_fn & complete, json messages, const json & kwargs,
                                 int max_tokens, std::string & answer, llm::timings * t) {
    const json tools = json::parse(llm::web::tools_schema());
    for (int round = 0; round <= WEB_ROUNDS && !g_interrupted; ++round) {
        json body = {{"messages", messages}, {"stream", false}, {"max_tokens", max_tokens}, {"chat_template_kwargs", kwargs}};
        if (round < WEB_ROUNDS) body["tools"] = tools;
        std::string out;
        if (!complete(body.dump(), out)) return out;
        const json resp = json::parse_no_throw(out);
        if (resp.is_discarded() || !resp.contains("choices") || resp.at("choices").empty())
            return "unreadable response from the model";
        if (t && resp.contains("timings")) {
            const json & tj = resp.at("timings");
            t->prompt_tokens = tj.value("prompt_n", 0);
            t->cached_tokens = tj.value("cache_n", 0);
            t->prompt_per_s = tj.value("prompt_per_second", 0.0);
            t->predicted_tokens = tj.value("predicted_n", 0);
            t->predicted_per_s = tj.value("predicted_per_second", 0.0);
            t->draft_tokens = tj.value("draft_n", 0);
            t->draft_accepted = tj.value("draft_n_accepted", 0);
        }
        const json & msg = resp.at("choices").at(size_t(0)).at("message");
        const std::string content = msg.contains("content") && msg.at("content").is_string() ? msg.at("content").get<std::string>() : "";
        const bool calls = msg.contains("tool_calls") && msg.at("tool_calls").is_array() && !msg.at("tool_calls").empty();
        if (!calls) {
            answer = content;
            return "";
        }
        json am = {{"role", "assistant"}, {"content", content}, {"tool_calls", msg.at("tool_calls")}};
        if (msg.contains("reasoning_content")) am["reasoning_content"] = msg.at("reasoning_content");
        messages.push_back(am);
        const json & tc = msg.at("tool_calls");
        for (size_t i = 0; i < tc.size(); ++i) {
            const json & fn = tc.at(i).at("function");
            const std::string name = fn.value("name", std::string());
            const std::string args = fn.contains("arguments") && fn.at("arguments").is_string()
                                         ? fn.at("arguments").get<std::string>() : std::string("{}");
            std::string log;
            const std::string result = llm::web::run_tool(name, args, log);
            std::fprintf(stderr, "[web] %s\n", log.c_str());
            messages.push_back(json{{"role", "tool"}, {"tool_call_id", tc.at(i).value("id", std::string())}, {"content", result}});
        }
    }
    return g_interrupted ? "interrupted" : "the model did not answer";
}

static int cmd_ask(const fs::path & dir, const std::vector<std::string> & args) {
    model_opts o;
    std::string question, image, effort;  // effort empty: the router chooses it and the model
    bool stats = false, show_thinking = false, local = false, web = true, pick = true;
    std::string answer_text, pick_to;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string & a = args[i];
        auto need = [&](const char * what) -> std::string {
            if (i + 1 >= args.size()) {
                std::fprintf(stderr, "llm ask: %s needs a value\n", what);
                std::exit(2);
            }
            return args[++i];
        };
        if (model_option(args, i, o)) continue;
        if (a == "--image") image = need("--image");
        else if (a == "--effort") effort = need("--effort");
        else if (a == "--stats") stats = true;
        else if (a == "--thinking") show_thinking = true;
        else if (a == "--local") local = true;
        else if (a == "--no-web") web = false;
        else if (a == "--no-pick") pick = false;
        else if (a == "--pick-to") pick_to = need("--pick-to");
        else if (a.rfind("--", 0) == 0) { std::fprintf(stderr, "llm ask: unknown option %s\n", a.c_str()); return 2; }
        else question += (question.empty() ? "" : " ") + a;
    }
    if (question.empty()) return usage(2);
    if (!effort.empty() && effort != "low" && effort != "medium" && effort != "high") {
        std::fputs("llm ask: --effort is low, medium or high\n", stderr);
        return 2;
    }
    std::string image_url;
    if (!image.empty()) {
        std::ifstream f(fs::path(std::u8string(image.begin(), image.end())), std::ios::binary);
        if (!f) {
            std::fprintf(stderr, "llm ask: cannot read %s\n", image.c_str());
            return 1;
        }
        std::stringstream ss;
        ss << f.rdbuf();
        image_url = "data:" + mime_of(image) + ";base64," + base64::encode(ss.str());
    }
    // The router sends a light question to the helper model and a code or design question to the main model. A given
    // --effort or --model overrides it; an image needs a model with vision.
    std::optional<resolved> r = resolve_helper(dir, o);
    if (r && !image.empty() && (r->model.mmproj.empty() || !r->s.vision)) r.reset();
    const llm::pipeline::route rt = llm::pipeline::route_question(question, r.has_value());
    if (effort.empty()) effort = rt.effort;
    if (!rt.light || effort != "low") r.reset();
    if (!r) r = resolve(dir, o);
    if (!r) return 1;
    if (stats) std::fprintf(stderr, "model %s, effort %s: %s\n", r->model.name.c_str(), effort.c_str(), rt.why.c_str());

    // Effort maps to chat-template switches: low answers without thinking, high thinks at xhigh.
    const std::string kwargs = effort == "low"    ? R"({"enable_thinking":false})"
                             : effort == "high"   ? R"({"reasoning_effort":"xhigh"})"
                                                  : "{}";
    std::string content = image_url.empty()
        ? llm::json_str(question)
        : "[{\"type\":\"text\",\"text\":" + llm::json_str(question) + "},{\"type\":\"image_url\",\"image_url\":{\"url\":"
              + llm::json_str(image_url) + "}}]";
    const std::string system = llm::json_str(ask_system(web && llm::web::available()));
    const std::string messages = "[{\"role\":\"system\",\"content\":" + system + "},{\"role\":\"user\",\"content\":" +
                                 content + "}]";
    const std::string body = "{\"messages\":" + messages + ",\"stream\":true,\"max_tokens\":4096,"
                             "\"chat_template_kwargs\":" + kwargs + "}";

    if (web && llm::web::available()) {
        // The model may search and read pages first; the answer comes when it stops calling tools.
        std::unique_ptr<llm::host> h;
        llm::agent::complete_fn complete;
        if (local) {
            h = std::make_unique<llm::host>();
            if (const std::string err = load_local(*h, *r, o.verbose); !err.empty()) {
                std::fprintf(stderr, "llm: %s\n", err.c_str());
                return 1;
            }
            complete = [&](const std::string & b, std::string & out) {
                return h->complete(b, [] { return g_interrupted.load(); }, out);
            };
        } else {
            const llm::owner_ref owner = r->owner;
            complete = [owner](const std::string & b, std::string & out) {
                return llm::complete_owner(b, owner, g_interrupted, out);
            };
        }
        std::string answer;
        llm::timings t;
        const std::string err = chat_with_web(complete, json::parse(messages), json::parse(kwargs), 4096, answer, &t);
        if (!err.empty()) {
            std::fprintf(stderr, "llm: %s\n", err.c_str());
            return 1;
        }
        std::printf("%s\n", answer.c_str());
        std::fflush(stdout);
        if (stats) print_stats(t);
        if (pick && !g_interrupted) llm::pick::offer(llm::pick::commands_in(answer), pick_to);
        return g_interrupted ? 130 : 0;
    }

    bool in_thinking = false;
    auto print = [&](const llm::chunk & c) {
        if (!c.reasoning.empty() && show_thinking) {
            if (!in_thinking) std::fputs("\x1b[2m", stderr);
            in_thinking = true;
            std::fputs(c.reasoning.c_str(), stderr);
        }
        if (!c.content.empty()) {
            if (in_thinking) { std::fputs("\x1b[0m\n", stderr); in_thinking = false; }
            std::fputs(c.content.c_str(), stdout);
            std::fflush(stdout);
            answer_text += c.content;
        }
        return true;
    };
    llm::timings t;
    std::string err;
    if (local) {
        // One-shot: load the model in this process, answer, exit. For tests and machines without a socket.
        llm::host h;
        err = load_local(h, *r, o.verbose);
        if (err.empty()) err = h.chat(body, print, [] { return g_interrupted.load(); }, &t);
    } else {
        err = llm::ask_owner(body, r->owner, print, g_interrupted, &t);
    }
    std::fputs("\n", stdout);
    std::fflush(stdout);  // the statistics go to stderr and must come after the answer
    if (!err.empty()) {
        std::fprintf(stderr, "llm: %s\n", err.c_str());
        return 1;
    }
    if (stats) print_stats(t);
    if (pick && !g_interrupted) llm::pick::offer(llm::pick::commands_in(answer_text), pick_to);
    return g_interrupted ? 130 : 0;
}


// Shell integration where the terminal cannot be typed into (Arch kernels block TIOCSTI): `ask` runs llm ask and
// puts the command picked from the answer on the next prompt's command line.
static int cmd_shell_init(const fs::path & dir, const std::vector<std::string> & args) {
#if defined(_WIN32)
    const std::string exe = (dir / "llm.exe").string();
#else
    const std::string exe = (dir / "llm").string();
#endif
    if (!args.empty() && args[0] == "fish") {
        std::printf(
            "function ask --description 'Ask the local model; a command picked from the answer lands on the prompt'\n"
            "    set -l f (mktemp)\n"
            "    '%s' ask --pick-to $f $argv\n"
            "    if test -s $f\n"
            "        commandline -r -- (cat $f)\n"
            "    end\n"
            "    rm -f $f\n"
            "end\n",
            exe.c_str());
        return 0;
    }
    std::fputs("usage: llm shell-init fish     (add `llm shell-init fish | source` to ~/.config/fish/config.fish)\n"
               "On Windows (cmd, PowerShell) `llm ask` puts the picked command on the command line by itself.\n",
               stderr);
    return 2;
}

static bool stdin_is_terminal() {
#if defined(_WIN32)
    DWORD mode;
    return GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode) != 0;
#else
    return isatty(0) != 0;
#endif
}

// Asks once for each permission class. Enter keeps the shown default.
static void ask_permissions(llm::perm::policy & p) {
    std::puts("What may the agent do without asking you? (y/n, Enter keeps the default)");
    for (const auto & i : llm::perm::all()) {
        const bool cur = p.allowed(i.a);
        std::printf("  %s [%s]: ", i.label, cur ? "Y/n" : "y/N");
        std::fflush(stdout);
        std::string line;
        if (!std::getline(std::cin, line)) break;
        if (!line.empty()) p.set(i.a, line[0] == 'y' || line[0] == 'Y');
    }
    if (p.save()) std::printf("saved in %s (change with: llm permissions KEY on|off)\n",
                              llm::perm::policy::config_path().string().c_str());
}

static int cmd_permissions(const std::vector<std::string> & args) {
    llm::perm::policy p;
    p.load();
    if (!args.empty() && args[0] == "ask") {
        ask_permissions(p);
        return 0;
    }
    if (args.size() == 2) {
        for (const auto & i : llm::perm::all()) {
            if (args[0] != i.key) continue;
            if (args[1] != "on" && args[1] != "off") break;
            p.set(i.a, args[1] == "on");
            return p.save() ? 0 : 1;
        }
        std::fputs("llm permissions: KEY on|off, with KEY one of the names below\n", stderr);
    }
    for (const auto & i : llm::perm::all())
        std::printf("  %-12s %-3s  %s\n", i.key, p.allowed(i.a) ? "on" : "off", i.label);
    std::printf("file: %s\n", llm::perm::policy::config_path().string().c_str());
    return args.empty() ? 0 : 2;
}

static std::string first_line(const std::string & s, size_t max = 140) {
    std::string l = s.substr(0, s.find('\n'));
    return l.size() > max ? l.substr(0, max) + "..." : l;
}

static fs::path repo_arg(const std::string & arg, const char * cmd);

// The model's commands find this llm first (`llm verify`, `llm shot`), not another program of the same name.
static void self_first_on_path(const fs::path & dir) {
    if (const char * cur = std::getenv("PATH")) {
#if defined(_WIN32)
        _putenv_s("PATH", (dir.string() + ";" + cur).c_str());
#else
        setenv("PATH", (dir.string() + ":" + cur).c_str(), 1);
#endif
    }
}

static fs::path self_exe(const fs::path & dir) {
#if defined(_WIN32)
    return dir / "llm.exe";
#else
    return dir / "llm";
#endif
}

static std::vector<std::string> utf8_args(std::vector<std::string> args);

static int cmd_tui(const fs::path & dir, const std::vector<std::string> & args) {
    llm::tui::options opt;
    model_opts o;
    bool local = false;
    std::string script, task_title;
    fs::path repo;
    auto read_file = [](const std::string & p, std::string & out) {
        std::ifstream f(p, std::ios::binary);
        if (!f) return false;
        out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        if (out.compare(0, 3, "\xEF\xBB\xBF") == 0) out.erase(0, 3);
        return true;
    };
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string & a = args[i];
        auto need = [&](const char * what) -> std::string {
            if (i + 1 >= args.size()) { std::fprintf(stderr, "llm tui: %s needs a value\n", what); std::exit(2); }
            return args[++i];
        };
        if (model_option(args, i, o)) continue;
        if (a == "--effort") opt.effort = need("--effort");
        else if (a == "--endless") opt.endless = true;
        else if (a == "--ask") opt.ask = true;
        else if (a == "--continue") opt.resume = true;
        else if (a == "--max-turns") opt.max_turns = std::stoi(need("--max-turns"));
        else if (a == "--compact-tokens") opt.compact_tokens = std::stol(need("--compact-tokens"));
        else if (a == "--no-cool-down") opt.cool_down = false;
        else if (a == "--local") local = true;
        else if (a == "--script-model") script = need("--script-model");
        else if (a == "--cards") {
            // A task pack: 1 task per "## Card N" section, in order.
            std::string text;
            const std::string p = need("--cards");
            if (!read_file(p, text)) { std::fprintf(stderr, "llm tui: cannot read %s\n", p.c_str()); return 2; }
            std::error_code pec;
            const fs::path pack = fs::absolute(fs::path(p), pec);
            const auto cards = llm::pipeline::split_cards(text);
            if (cards.empty()) { std::fprintf(stderr, "llm tui: no \"## Card N\" section in %s\n", p.c_str()); return 2; }
            for (const auto & c : cards)
                opt.initial.push_back({llm::pipeline::card_title(pack.stem().string(), c), llm::pipeline::card_task(pack, c)});
        }
        else if (a == "--vault") {
            need("--vault");
            const auto u = utf8_args(args);  // a vault name or path in Cyrillic: the UTF-8 spelling of this value
            opt.vault = u.size() == args.size() ? u[i] : args[i];
        } else if (a == "--task-title") {
            task_title = need("--task-title");
        } else if (a == "--task-file" || a == "--pipeline") {
            std::string text;
            const std::string p = need(a.c_str());
            if (!read_file(p, text)) { std::fprintf(stderr, "llm tui: cannot read %s\n", p.c_str()); return 2; }
            if (a == "--pipeline") opt.initial = llm::pipeline::parse_pipeline_file(text);
            else opt.initial.push_back({task_title.empty() ? "Initial Task File" : task_title, text});
        } else if (a.rfind("--", 0) == 0) { std::fprintf(stderr, "llm tui: unknown option %s\n", a.c_str()); return 2; }
        else repo = repo_arg(a, "tui");
    }
    if (!task_title.empty())
        for (auto & st : opt.initial)
            if (st.title == "Initial Task File") st.title = task_title;
    if (!opt.effort.empty() && opt.effort != "auto" && opt.effort != "low" && opt.effort != "medium" && opt.effort != "high") {
        std::fputs("llm tui: --effort is auto, low, medium or high\n", stderr);
        return 2;
    }
    std::error_code ec;
    if (repo.empty()) {
        // The git repository around the current folder, else the repository used last.
        for (fs::path q = fs::current_path(ec); !q.empty(); q = q.parent_path()) {
            if (fs::exists(q / ".git", ec)) { repo = q; break; }
            if (q == q.parent_path()) break;
        }
        if (repo.empty()) {
            const auto known = llm::repos::known();
            if (known.empty()) {
                std::fputs("llm tui: no repository here and none used before. Run: llm tui <path or name>\n", stderr);
                return 2;
            }
            repo = known.front();
        }
    }
    opt.repo = fs::absolute(repo, ec);
    if (!fs::is_directory(opt.repo, ec)) {
        std::fprintf(stderr, "llm tui: not a folder: %s\n", opt.repo.string().c_str());
        return 2;
    }
    self_first_on_path(dir);
    llm::perm::policy policy;
    if (!policy.load() && stdin_is_terminal() && script.empty()) ask_permissions(policy);  // first run

    llm::tui::backend be;
    be.self = self_exe(dir);
    std::shared_ptr<llm::host> h;
    if (!script.empty()) {
        // For tests: the answers come from a file, one response JSON per line, in order.
        std::string text;
        if (!read_file(script, text)) { std::fprintf(stderr, "llm tui: cannot read %s\n", script.c_str()); return 2; }
        auto lines = std::make_shared<std::vector<std::string>>();
        std::stringstream ss(text);
        for (std::string ln; std::getline(ss, ln);)
            if (ln.find_first_not_of(" \t\r") != std::string::npos) lines->push_back(ln);
        auto next = std::make_shared<std::atomic<size_t>>(0);
        be.model = "script " + fs::path(script).filename().string();
        be.complete = [lines, next](const std::string &, const std::atomic<bool> & stop, std::string & out) {
            if (stop) { out = "stopped"; return false; }
            const size_t i = (*next)++;
            out = i < lines->size() ? (*lines)[i]
                                    : R"J({"choices":[{"message":{"role":"assistant","content":"(the script has no more answers)"},"finish_reason":"stop"}]})J";
            return true;
        };
    } else {
        auto r = resolve(dir, o);
        if (!r) return 1;
        be.model = r->model.name;
        if (local) {
            h = std::make_shared<llm::host>();
            if (const std::string err = load_local(*h, *r, o.verbose); !err.empty()) {
                std::fprintf(stderr, "llm: %s\n", err.c_str());
                return 1;
            }
            be.complete = [h](const std::string & body, const std::atomic<bool> & stop, std::string & out) {
                return h->complete(body, [&stop] { return stop.load(); }, out);
            };
        } else {
            const llm::owner_ref owner = r->owner;
            be.complete = [owner](const std::string & body, const std::atomic<bool> & stop, std::string & out) {
                return llm::complete_owner(body, owner, stop, out);
            };
            // --local loads one model in this process; a second one would not fit next to it.
            if (const auto hr = resolve_helper(dir, o)) {
                const llm::owner_ref light = hr->owner;
                be.light_model = hr->model.name;
                be.light = [light](const std::string & body, const std::atomic<bool> & stop, std::string & out) {
                    return llm::complete_owner(body, light, stop, out);
                };
            }
        }
    }
    llm::repos::remember(opt.repo);
    return llm::tui::run(opt, be);
}

static int cmd_agent(const fs::path & dir, const std::vector<std::string> & args) {
    llm::agent::options opt;
    opt.repo = fs::current_path();
    opt.compact_tokens = 48000;
    opt.cool_down = true;
    model_opts o;
    bool local = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string & a = args[i];
        auto need = [&](const char * what) -> std::string {
            if (i + 1 >= args.size()) { std::fprintf(stderr, "llm agent: %s needs a value\n", what); std::exit(2); }
            return args[++i];
        };
        if (model_option(args, i, o)) continue;
        if (a == "--task-file") {
            std::ifstream f(need("--task-file"), std::ios::binary);
            if (!f) { std::fputs("llm agent: cannot read the task file\n", stderr); return 2; }
            opt.task.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        } else if (a == "--dir") opt.repo = repo_arg(need("--dir"), "agent");
        else if (a == "--max-turns") opt.max_turns = std::stoi(need("--max-turns"));
        else if (a == "--effort") opt.effort = need("--effort");
        else if (a == "--compact-tokens") opt.compact_tokens = std::stol(need("--compact-tokens"));
        else if (a == "--no-cool-down") opt.cool_down = false;
        else if (a == "--local") local = true;
        else if (a.rfind("--", 0) == 0) { std::fprintf(stderr, "llm agent: unknown option %s\n", a.c_str()); return 2; }
        else opt.task += (opt.task.empty() ? "" : " ") + a;
    }
    if (opt.task.find_first_not_of(" \t\r\n") == std::string::npos) return usage(2);
    if (opt.effort != "low" && opt.effort != "medium" && opt.effort != "high") {
        std::fputs("llm agent: --effort is low, medium or high\n", stderr);
        return 2;
    }
    self_first_on_path(dir);
    std::error_code ec;
    opt.repo = fs::absolute(opt.repo, ec);
    if (!fs::is_directory(opt.repo, ec)) {
        std::fprintf(stderr, "llm agent: not a folder: %s\n", opt.repo.string().c_str());
        return 2;
    }

    llm::perm::policy policy;
    if (!policy.load() && stdin_is_terminal()) ask_permissions(policy);  // first run

    auto r = resolve(dir, o);
    if (!r) return 1;
    std::unique_ptr<llm::host> h;
    llm::agent::complete_fn complete;
    if (local) {
        h = std::make_unique<llm::host>();
        if (const std::string err = load_local(*h, *r, o.verbose); !err.empty()) {
            std::fprintf(stderr, "llm: %s\n", err.c_str());
            return 1;
        }
        complete = [&](const std::string & body, std::string & out) {
            return h->complete(body, [] { return g_interrupted.load(); }, out);
        };
    } else {
        const llm::owner_ref owner = r->owner;
        complete = [owner](const std::string & body, std::string & out) {
            return llm::complete_owner(body, owner, g_interrupted, out);
        };
    }

    llm::agent::events ev;
    ev.on_call = [](const std::string & tool, const std::string & a) {
        std::printf("* %s %s\n", tool.c_str(), first_line(a, 160).c_str());
        std::fflush(stdout);
    };
    ev.on_result = [](const std::string &, bool ok, const std::string & text) {
        std::printf("  %s %s\n", ok ? "ok " : "ERR", first_line(text).c_str());
        std::fflush(stdout);
    };
    ev.on_text = [](const std::string & text) {
        std::printf("%s\n", text.c_str());
        std::fflush(stdout);
    };
    ev.on_compact = [](long tokens, const std::string & note) {
        std::printf("[context compact at about %ldK tokens]\n%s\n", tokens / 1000, note.c_str());
        std::fflush(stdout);
    };
    ev.on_cool = [](int seconds, const std::string & why) {
        std::printf("[cool-down: %s; waiting %d s]\n", why.c_str(), seconds);
        std::fflush(stdout);
    };
    const auto t0 = std::chrono::steady_clock::now();
    const llm::agent::report rep = llm::agent::run(opt, policy, complete, ev, g_interrupted);
    const double minutes = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() / 60.0;
    std::printf("\n-- %s after %d turns, %d tool calls (%d failed), %.1f min\n", llm::agent::name_of(rep.reason),
                rep.turns, rep.tool_calls, rep.failed_calls, minutes);
    if (!rep.error.empty()) std::printf("error: %s\n", rep.error.c_str());
    std::printf("transcript: %s\n", rep.transcript.string().c_str());
    switch (rep.reason) {
        case llm::agent::stop_reason::done: return 0;
        case llm::agent::stop_reason::stuck: return 3;
        case llm::agent::stop_reason::stopped: return 130;
        default: return 1;
    }
}

// A repository argument: a path, or a short repository name in any case (repos.h). Exits with the reason when a
// name fits no repository or several.
static fs::path repo_arg(const std::string & arg, const char * cmd) {
    std::string error;
    const fs::path p = llm::repos::resolve(arg, &error);
    if (p.empty()) {
        std::fprintf(stderr, "llm %s: %s\n", cmd, error.c_str());
        std::exit(2);
    }
    return p;
}

// llm repos [--refresh]: the repositories llm knows by name.
static int cmd_repos(const std::vector<std::string> & args) {
    const bool refresh = std::find(args.begin(), args.end(), "--refresh") != args.end();
    for (const auto & r : llm::repos::known(refresh)) {
        fs::path q = r;
        if (!q.has_filename()) q = q.parent_path();
        std::printf("%-28s %s\n", q.filename().string().c_str(), r.string().c_str());
    }
    return 0;
}

// llm web search|fetch|lib: what the model's web tools see, for a person.
static int cmd_web(const std::vector<std::string> & args) {
    if (args.empty() || !llm::web::available()) {
        std::fputs(args.empty() ? "usage: llm web search \"query\" [--max N] | fetch URL [--query Q] [--max-chars N] | lib NAME\n"
                                : "llm web: this build has no HTTP client\n", stderr);
        return 2;
    }
    const std::string sub = args[0];
    std::string text, query, error;
    int max_results = 6;
    size_t max_chars = 5000;
    for (size_t i = 1; i < args.size(); ++i) {
        const std::string & a = args[i];
        if (a == "--max" && i + 1 < args.size()) max_results = std::stoi(args[++i]);
        else if (a == "--max-chars" && i + 1 < args.size()) max_chars = size_t(std::stoul(args[++i]));
        else if (a == "--query" && i + 1 < args.size()) query = args[++i];
        else text += (text.empty() ? "" : " ") + a;
    }
    if (text.empty()) return cmd_web({});
    if (sub == "search") {
        const auto hits = llm::web::search(text, max_results, &error);
        if (hits.empty()) { std::fprintf(stderr, "llm web search: %s\n", error.empty() ? "no results" : error.c_str()); return 1; }
        std::printf("Search: %s\n", text.c_str());
        for (size_t i = 0; i < hits.size(); ++i)
            std::printf("\n%zu. %s\n   %s\n   %s\n", i + 1, hits[i].title.c_str(), hits[i].url.c_str(), hits[i].snippet.c_str());
        return 0;
    }
    if (sub == "fetch") {
        std::string final_url;
        const std::string page = llm::web::fetch_text(text, query, max_chars, &final_url, &error);
        if (page.empty()) { std::fprintf(stderr, "llm web fetch: %s\n", error.c_str()); return 1; }
        std::printf("=== Fetched: %s ===\n%s\n", (final_url.empty() ? text : final_url).c_str(), page.c_str());
        return 0;
    }
    if (sub == "lib") {
        const std::string info = llm::web::library_info(text, &error);
        if (info.empty()) { std::fprintf(stderr, "llm web lib: %s\n", error.c_str()); return 1; }
        std::printf("%s\n", info.c_str());
        return 0;
    }
    return cmd_web({});
}

// The git repository that holds `p`: p or the nearest parent with a .git entry; p itself when there is none.
static fs::path git_root(const fs::path & p) {
    std::error_code ec;
    for (fs::path q = p; !q.empty(); q = q.parent_path()) {
        if (fs::exists(q / ".git", ec)) return q;
        if (q == q.parent_path()) break;
    }
    return p;
}

// llm vault: the user's Obsidian notes (search, read, note) and the review area of a project (sync); vault.h.
static int cmd_vault(const std::vector<std::string> & args) {
    std::string want, dir_arg;
    int max_results = 10, commits = 40;
    size_t max_chars = 20000;
    bool append = false;
    std::vector<std::string> pos;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string & a = args[i];
        auto need = [&](const char * what) -> std::string {
            if (i + 1 >= args.size()) { std::fprintf(stderr, "llm vault: %s needs a value\n", what); std::exit(2); }
            return args[++i];
        };
        if (a == "--vault") want = need("--vault");
        else if (a == "--max") max_results = std::max(1, std::stoi(need("--max")));
        else if (a == "--max-chars") max_chars = size_t(std::stoul(need("--max-chars")));
        else if (a == "--commits") commits = std::max(1, std::stoi(need("--commits")));
        else if (a == "--dir" || a == "-d") dir_arg = need("--dir");
        else if (a == "--append") append = true;
        else if (a.rfind("--", 0) == 0) { std::fprintf(stderr, "llm vault: unknown option %s\n", a.c_str()); return 2; }
        else pos.push_back(a);
    }
    const std::string sub = pos.empty() ? "show" : pos[0];
    auto rest = [&](size_t from) {
        std::string s;
        for (size_t i = from; i < pos.size(); ++i) s += (s.empty() ? "" : " ") + pos[i];
        return s;
    };
    auto out = [](const std::string & s) {
        std::fwrite(s.data(), 1, s.size(), stdout);
        if (!s.empty() && s.back() != '\n') std::fputc('\n', stdout);
    };
    auto u8 = [](const fs::path & p) {
        const std::u8string u = p.u8string();
        return std::string(u.begin(), u.end());
    };
    if (sub == "list") {
        const auto all = llm::vault::known();
        if (all.empty()) std::puts("Obsidian lists no vaults");
        for (size_t i = 0; i < all.size(); ++i) out((i == 0 ? "* " : "  ") + u8(all[i]));
        return 0;
    }
    std::string error;
    const fs::path vault = llm::vault::find(want, &error);
    if (vault.empty()) { std::fprintf(stderr, "llm vault: %s\n", error.c_str()); return 1; }
    if (sub == "show") {
        out("vault " + u8(vault));
        std::error_code ec;
        for (fs::directory_iterator it(vault / "llm", ec), end; !ec && it != end; it.increment(ec))
            if (it->is_directory(ec)) out("  project llm/" + u8(it->path().filename()));
        return 0;
    }
    if (sub == "search") {
        if (pos.size() < 2) return usage(2);
        out(llm::vault::search(vault, rest(1), max_results));
        return 0;
    }
    if (sub == "read") {
        if (pos.size() < 2) return usage(2);
        const std::string text = llm::vault::read(vault, rest(1), max_chars, &error);
        if (text.empty()) { std::fprintf(stderr, "llm vault read: %s\n", error.c_str()); return 1; }
        out(text);
        return 0;
    }
    if (sub == "note") {
        if (pos.size() < 2) return usage(2);
        std::string text = rest(2);
        if (text.empty() || text == "-") {
            std::stringstream ss;
            ss << std::cin.rdbuf();
            text = ss.str();
        }
        if (text.find_first_not_of(" \t\r\n") == std::string::npos) {
            std::fputs("llm vault note: no text\n", stderr);
            return 2;
        }
        const std::string rel = llm::vault::write_note(vault, pos[1], text, append, &error);
        if (rel.empty()) { std::fprintf(stderr, "llm vault note: %s\n", error.c_str()); return 1; }
        out((append ? "appended to " : "wrote ") + rel);
        return 0;
    }
    if (sub == "sync") {
        if (pos.size() > 2) return usage(2);
        fs::path repo = fs::current_path();
        if (pos.size() == 2) repo = repo_arg(pos[1], "vault");
        else if (!dir_arg.empty()) repo = repo_arg(dir_arg, "vault");
        std::error_code ec;
        repo = git_root(fs::absolute(repo, ec));
        const std::string line = llm::vault::sync(vault, repo, commits, &error);
        if (line.empty()) { std::fprintf(stderr, "llm vault sync: %s\n", error.c_str()); return 1; }
        out(line);
        const std::string folder = llm::vault::project_folder(vault, repo);
        const std::u8string rel = std::u8string(folder.begin(), folder.end()) + u8"/" +
                                  std::u8string(folder.begin() + 4, folder.end()) + u8".md";
        out("open " + u8((vault / fs::path(rel)).make_preferred()));
        return 0;
    }
    return usage(2);
}

// llm auto: the goals, the backlog and the daily note of work that llm does without a prompt.
static int cmd_auto(const fs::path & dir, const std::vector<std::string> & args) {
    std::string want, date, check, dir_arg, only_project, until, report_at, script_model, script_requests, steps;
    int priority = 5, item_timeout = 7200, days = 7;
    bool once = false, dry_run = false, stop_now = false;
    std::vector<std::string> pos;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string & a = args[i];
        auto need = [&](const char * what) -> std::string {
            if (i + 1 >= args.size()) { std::fprintf(stderr, "llm auto: %s needs a value\n", what); std::exit(2); }
            return args[++i];
        };
        if (a == "--vault") want = need("--vault");
        else if (a == "--priority") priority = std::atoi(need("--priority").c_str());
        else if (a == "--date") date = need("--date");
        else if (a == "--check") check = need("--check");
        else if (a == "--dir" || a == "-d") dir_arg = need("--dir");
        else if (a == "--once") once = true;
        else if (a == "--dry-run") dry_run = true;
        else if (a == "--now") stop_now = true;
        else if (a == "--project") only_project = need("--project");
        else if (a == "--until") until = need("--until");
        else if (a == "--report-at") report_at = need("--report-at");
        else if (a == "--item-timeout") item_timeout = std::max(1, std::atoi(need("--item-timeout").c_str()));
        else if (a == "--script-model") script_model = need("--script-model");
        else if (a == "--script-requests") script_requests = need("--script-requests");
        else if (a == "--steps") steps = need("--steps");
        else if (a == "--days") days = std::max(1, std::atoi(need("--days").c_str()));
        else if (a.rfind("--", 0) == 0) { std::fprintf(stderr, "llm auto: unknown option %s\n", a.c_str()); return 2; }
        else pos.push_back(a);
    }
    const std::string sub = pos.empty() ? "list" : pos[0];
    auto u8 = [](const fs::path & p) {
        const std::u8string u = p.u8string();
        return std::string(u.begin(), u.end());
    };
    auto out = [](const std::string & s) {
        std::fwrite(s.data(), 1, s.size(), stdout);
        if (!s.empty() && s.back() != '\n') std::fputc('\n', stdout);
    };
    if (sub == "stats") {
        std::fputs(llm::daily::stats(days, only_project).c_str(), stdout);
        return 0;
    }
    if (sub == "status" || sub == "pause" || sub == "resume" || sub == "stop") {
        const std::string reply = llm::supervisor::request(sub == "stop" && stop_now ? "stop_now" : sub);
        if (reply.empty()) {
            if (sub == "status") out("no supervisor runs");
            else std::fprintf(stderr, "llm auto %s: no supervisor runs\n", sub.c_str());
            return sub == "status" ? 0 : 1;
        }
        const json j = json::parse_no_throw(reply);
        auto text = [&](const char * k) { return j.is_object() && j.contains(k) && j.at(k).is_string() ? j.at(k).get<std::string>() : std::string(); };
        std::string line = std::string("supervisor runs") + (j.value("paused", false) ? ", paused" : "") +
                           (j.value("stopping", false) ? ", stopping after the item" : "");
        out(line);
        if (!text("item").empty()) out("  working on " + text("project") + " " + text("item") + ": " + text("title") + " (" +
                                       std::to_string(j.value("seconds", 0)) + " s)");
        if (j.is_object() && j.contains("recent"))
            for (const auto & r : j.at("recent")) out("  last: " + r.get<std::string>());
        return 0;
    }
    std::string error;
    const fs::path vault = llm::vault::find(want, &error);
    if (vault.empty()) { std::fprintf(stderr, "llm auto: %s\n", error.c_str()); return 1; }
    if (sub == "run" || sub == "start") {
        llm::supervisor::options so;
        so.self = self_exe(dir);
        so.vault = vault;
        so.once = once;
        so.dry_run = dry_run;
        so.project = only_project;
        so.until = until;
        so.report_at = report_at;
        so.item_timeout_s = item_timeout;
        so.script_model = script_model;
        so.script_requests = script_requests;
        so.steps = steps;
        if (sub == "run") {
            self_first_on_path(dir);  // the checks and the children find this llm
            // The supervisor's own model requests wait behind the user's: see owner_queue.h.
#if defined(_WIN32)
            _putenv_s("LLM_PRIORITY", "background");
#else
            setenv("LLM_PRIORITY", "background", 1);
#endif
            if (!script_requests.empty()) {
                std::ifstream f(script_requests, std::ios::binary);
                auto lines = std::make_shared<std::vector<std::string>>();
                for (std::string ln; std::getline(f, ln);) {
                    if (!ln.empty() && ln.back() == '\r') ln.pop_back();
                    if (!ln.empty()) lines->push_back(ln);
                }
                auto next = std::make_shared<std::atomic<size_t>>(0);
                so.have_light = true;
                so.model = [lines, next](bool, const std::string &, std::string & out) {
                    const size_t i = (*next)++;
                    out = "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":" + llm::json_str(i < lines->size() ? (*lines)[i] : "{}") +
                          "}}]}";
                    return true;
                };
            } else if (!script_model.empty()) {
                // A test with a scripted worker: the supervisor makes no request to a real model.
            } else if (const auto main_model = llm::find_model(llm::model_roots(dir), "")) {
                model_opts mo;
                const resolved main_r = resolve_for(dir, *main_model, mo);
                const auto light_r = resolve_helper(dir, mo);
                so.have_light = light_r.has_value();
                const llm::owner_ref main_owner = main_r.owner;
                const llm::owner_ref light_owner = light_r ? light_r->owner : main_r.owner;
                so.model = [main_owner, light_owner](bool light, const std::string & body, std::string & out) {
                    return llm::complete_owner(body, light ? light_owner : main_owner, g_interrupted, out);
                };
            }
            return llm::supervisor::run(so, g_interrupted);
        }
        std::vector<std::string> cmd = {u8(so.self), "auto", "run", "--vault", u8(vault)};
        if (once) cmd.push_back("--once");
        if (!only_project.empty()) cmd.insert(cmd.end(), {"--project", only_project});
        if (!until.empty()) cmd.insert(cmd.end(), {"--until", until});
        if (!report_at.empty()) cmd.insert(cmd.end(), {"--report-at", report_at});
        if (!steps.empty()) cmd.insert(cmd.end(), {"--steps", steps});
        if (item_timeout != 7200) cmd.insert(cmd.end(), {"--item-timeout", std::to_string(item_timeout)});
        if (!llm::supervisor::request("status").empty()) { std::fputs("llm auto start: a supervisor runs already\n", stderr); return 1; }
        const fs::path log = llm::dirs::state() / "auto" / "supervisor.log";
        if (!llm::spawn_detached(cmd, log)) { std::fputs("llm auto start: cannot start the supervisor\n", stderr); return 1; }
        out("started; log " + u8(log));
        return 0;
    }
    // The repository of a command: a path or a short name, else --dir, else the git repository around this folder.
    auto repo_of = [&](const std::string & given) {
        std::error_code ec;
        fs::path repo = fs::current_path();
        if (!given.empty()) repo = repo_arg(given, "auto");
        else if (!dir_arg.empty()) repo = repo_arg(dir_arg, "auto");
        return git_root(fs::absolute(repo, ec));
    };
    auto project_of = [&](const fs::path & repo, llm::backlog::project & found) {
        std::string warnings;
        std::error_code ec;
        for (const auto & p : llm::backlog::projects(vault, &warnings))
            if (fs::equivalent(p.g.repo, repo, ec)) { found = p; return true; }
        std::fprintf(stderr, "llm auto: no goals note for %s; run: llm auto add\n", u8(repo).c_str());
        return false;
    };

    if (sub == "add") {
        if (pos.size() > 2) return usage(2);
        const fs::path repo = repo_of(pos.size() == 2 ? pos[1] : "");
        const std::string line = llm::vault::sync(vault, repo, 40, &error);
        if (line.empty()) { std::fprintf(stderr, "llm auto add: %s\n", error.c_str()); return 1; }
        const auto p = llm::backlog::add(vault, repo, priority, &error);
        if (p.name.empty()) { std::fprintf(stderr, "llm auto add: %s\n", error.c_str()); return 1; }
        out("goals   " + u8(llm::backlog::goals_path(vault, p).make_preferred()));
        out("backlog " + u8(llm::backlog::backlog_path(vault, p).make_preferred()));
        return 0;
    }
    if (sub == "list") {
        std::string warnings;
        const auto all = llm::backlog::projects(vault, &warnings);
        if (all.empty()) out("no project has a goals note; run: llm auto add [REPO]");
        for (const auto & p : all) {
            std::map<std::string, int> n;
            for (const auto & it : llm::backlog::load(vault, p, &error)) ++n[it.state];
            std::string counts;
            for (const auto & kv : n) counts += (counts.empty() ? "" : ", ") + std::to_string(kv.second) + " " + kv.first;
            out(p.name + "  " + (p.g.on ? "on" : "off") + "  priority " + std::to_string(p.g.priority) + "  " +
                (counts.empty() ? "no items" : counts));
        }
        if (!warnings.empty()) std::fputs(warnings.c_str(), stderr);
        return 0;
    }
    if (sub == "backlog") {
        if (pos.size() > 2) return usage(2);
        llm::backlog::project p;
        if (!project_of(repo_of(pos.size() == 2 ? pos[1] : ""), p)) return 1;
        const auto items = llm::backlog::load(vault, p, &error);
        if (!error.empty()) { std::fprintf(stderr, "llm auto backlog: %s\n", error.c_str()); return 1; }
        if (items.empty()) out("no items");
        for (const auto & it : items)
            out(it.id + "  " + it.state + "  tries " + std::to_string(it.tries) + "  " + it.title);
        return 0;
    }
    if (sub == "item") {
        if (pos.size() != 2 && pos.size() != 3) return usage(2);
        llm::backlog::project p;
        if (!project_of(repo_of(pos.size() == 3 ? pos[1] : ""), p)) return 1;
        llm::backlog::item it;
        it.title = pos.back();
        it.check = check;
        it.source = "user";
        const std::string id = llm::backlog::append(vault, p, it, &error);
        if (id.empty()) { std::fprintf(stderr, "llm auto item: %s\n", error.c_str()); return 1; }
        out(id + (check.empty() ? "  proposed (no check yet: the daily note asks for it)" : "  ready"));
        return 0;
    }
    if (sub == "split") {
        // 1 backlog item per "## Card N" section of a task pack, in order. The worker reads the card from the pack
        // when the item runs, so a later edit of the pack counts.
        if (pos.size() != 2 && pos.size() != 3) return usage(2);
        llm::backlog::project p;
        if (!project_of(repo_of(pos.size() == 3 ? pos[1] : ""), p)) return 1;
        std::error_code pec;
        const fs::path pack = fs::absolute(fs::path(pos.back()), pec);
        std::ifstream f(pack, std::ios::binary);
        if (!f) { std::fprintf(stderr, "llm auto split: cannot read %s\n", pos.back().c_str()); return 1; }
        const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        const auto cards = llm::pipeline::split_cards(text);
        if (cards.empty()) { std::fprintf(stderr, "llm auto split: no \"## Card N\" section in %s\n", pos.back().c_str()); return 1; }
        for (const auto & c : cards) {
            llm::backlog::item it;
            it.title = llm::pipeline::card_title(pack.stem().string(), c);
            it.check = check.empty() ? std::string("llm verify") : check;
            it.source = "user";
            it.why = llm::supervisor::card_why(pack, c.number);
            const std::string id = llm::backlog::append(vault, p, it, &error);
            if (id.empty()) { std::fprintf(stderr, "llm auto split: %s\n", error.c_str()); return 1; }
            out(id + "  ready  " + it.title);
        }
        return 0;
    }
    if (sub == "answers") {
        const auto changes = llm::daily::take_answers(vault);
        if (changes.empty()) out("no answers to apply");
        for (const auto & c : changes) out(c);
        return 0;
    }
    if (sub == "daily") {
        for (const auto & c : llm::daily::take_answers(vault)) out(c);
        const std::string d = date.empty() ? llm::daily::today() : date;
        const std::string note = llm::daily::write(vault, d, &error);
        if (note.empty()) { std::fprintf(stderr, "llm auto daily: %s\n", error.c_str()); return 1; }
        out("wrote " + note);
        const std::u8string rel(note.begin(), note.end());
        out("open " + u8((vault / fs::path(rel + u8".md")).make_preferred()));
        return 0;
    }
    return usage(2);
}

// map / slice: find code without reading it (repomap.h).
static int cmd_repo(const std::string & cmd, const std::vector<std::string> & args) {
    fs::path repo = fs::current_path();
    size_t max_chars = 4500;
    std::string focus;
    std::vector<std::string> pos;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string & a = args[i];
        auto need = [&](const char * what) -> std::string {
            if (i + 1 >= args.size()) { std::fprintf(stderr, "llm %s: %s needs a value\n", cmd.c_str(), what); std::exit(2); }
            return args[++i];
        };
        if (a == "--dir" || a == "-d" || a == "--repo") repo = repo_arg(need("--dir"), cmd.c_str());
        else if (cmd == "map" && a == "--max-chars") max_chars = size_t(std::stoul(need("--max-chars")));
        else if (cmd == "map" && a == "--focus") focus = need("--focus");
        else if (a.rfind("--", 0) == 0) { std::fprintf(stderr, "llm %s: unknown option %s\n", cmd.c_str(), a.c_str()); return 2; }
        else pos.push_back(a);
    }
    std::error_code ec;
    if (cmd == "map") {
        if (pos.size() > 1) return usage(2);
        if (!pos.empty()) repo = repo_arg(pos[0], "map");
    } else if (pos.empty() || pos.size() > 2) {
        return usage(2);
    } else if (pos.size() == 1) {
        pos.emplace_back();  // llm slice FILE: the outline of the file
    }
    repo = fs::absolute(repo, ec);
    if (!fs::is_directory(repo, ec)) {
        std::fprintf(stderr, "llm %s: not a folder: %s\n", cmd.c_str(), repo.string().c_str());
        return 2;
    }
    const std::string out = cmd == "map" ? llm::repo::map(repo, max_chars, focus) : llm::repo::slice(repo, pos[0], pos[1]);
    std::fwrite(out.data(), 1, out.size(), stdout);
    std::fputc('\n', stdout);
    return out.rfind("ERROR:", 0) == 0 ? 1 : 0;
}

// verify / probe / contract: the checks the harness runs itself (check.h).
static int cmd_check(const std::string & cmd, const std::vector<std::string> & args) {
    fs::path repo = fs::current_path();
    std::string preset, exe, script = "q\\n";
    int timeout_s = 15;
    bool run = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string & a = args[i];
        auto need = [&](const char * what) -> std::string {
            if (i + 1 >= args.size()) { std::fprintf(stderr, "llm %s: %s needs a value\n", cmd.c_str(), what); std::exit(2); }
            return args[++i];
        };
        if (a == "--dir" || a == "-d") repo = repo_arg(need("--dir"), cmd.c_str());
        else if (cmd == "verify" && a == "--preset") preset = need("--preset");
        else if (cmd == "probe" && a == "--stdin") script = need("--stdin");
        else if (cmd == "probe" && a == "--timeout") timeout_s = std::stoi(need("--timeout"));
        else if (a.rfind("--", 0) == 0) { std::fprintf(stderr, "llm %s: unknown option %s\n", cmd.c_str(), a.c_str()); return 2; }
        else if (cmd == "verify" || cmd == "shader") repo = repo_arg(a, cmd.c_str());
        else if (cmd == "probe" && exe.empty()) exe = a;
        else if (cmd == "contract" && a == "check") run = true;
        else return usage(2);
    }
    std::error_code ec;
    repo = fs::absolute(repo, ec);
    if (!fs::is_directory(repo, ec)) {
        std::fprintf(stderr, "llm %s: not a folder: %s\n", cmd.c_str(), repo.string().c_str());
        return 2;
    }
    if (cmd == "verify") return llm::check::verify(repo, preset);
    if (cmd == "shader") return llm::check::shaders(repo);
    if (cmd == "probe") return exe.empty() ? usage(2) : llm::check::probe(repo, exe, script, timeout_s);
    return llm::check::contract(repo, run);
}

// The arguments after the command in UTF-8. On Windows argv is in the ANSI code page, so a question or a note name
// in Cyrillic arrives as bytes that are not UTF-8: take them from the UTF-16 command line instead. Paths among them
// must then be opened as UTF-8 (fs::path from a u8string).
static std::vector<std::string> utf8_args(std::vector<std::string> args) {
#if defined(_WIN32)
    int n = 0;
    if (LPWSTR * w = CommandLineToArgvW(GetCommandLineW(), &n)) {
        if (size_t(n) == args.size() + 2) {
            args.clear();
            for (int i = 2; i < n; ++i) {
                const int len = WideCharToMultiByte(CP_UTF8, 0, w[i], -1, nullptr, 0, nullptr, nullptr);
                std::string s(size_t(std::max(len, 1)) - 1, '\0');
                if (len > 1) WideCharToMultiByte(CP_UTF8, 0, w[i], -1, s.data(), len, nullptr, nullptr);
                args.push_back(s);
            }
        }
        LocalFree(w);
    }
#endif
    return args;
}

int main(int argc, char ** argv) {
    std::signal(SIGINT, on_signal);
#if defined(_WIN32)
    SetConsoleOutputCP(CP_UTF8);
#endif
    std::vector<std::string> args(argv + 1, argv + argc);
    if (args.empty()) return usage(2);
    const fs::path dir = exe_dir(argv[0]);
    const std::string cmd = args[0];
    args.erase(args.begin());
    if (cmd == "--version") { std::printf("llm %s\n", LLM_VERSION); return 0; }
    if (cmd == "-h" || cmd == "--help") return usage(0);
    if (cmd == "models") return cmd_models(dir);
    if (cmd == "fetch") return llm::fetch::run(args, dir, g_interrupted);
    if (cmd == "ask") return cmd_ask(dir, utf8_args(args));
    if (cmd == "host") return cmd_host(dir, args);
    if (cmd == "agent") return cmd_agent(dir, args);
    if (cmd == "request") return cmd_request(dir, args);
    if (cmd == "shell-init") return cmd_shell_init(dir, args);
    if (cmd == "permissions") return cmd_permissions(args);
    if (cmd == "verify" || cmd == "probe" || cmd == "contract" || cmd == "shader") return cmd_check(cmd, args);
    if (cmd == "map" || cmd == "slice") return cmd_repo(cmd, args);
    if (cmd == "repos") return cmd_repos(args);
    if (cmd == "web") return cmd_web(args);
    if (cmd == "vault") return cmd_vault(utf8_args(args));
    if (cmd == "auto") return cmd_auto(dir, utf8_args(args));
    if (cmd == "tui") return cmd_tui(dir, args);
    if (cmd == "lineedit-test") return llm::selftest::lineedit(args);  // for tools/test_native_lineedit.py
    if (cmd == "pipeline-test") return llm::selftest::pipeline(self_exe(dir).string());  // tools/test_native_tui.py
    if (cmd == "owner-test") return llm::selftest::owner_queue();  // tools/test_native_auto.py
    if (llm::screen_cli::handles(cmd)) {
        llm::screen_cli::env e;
#if defined(_WIN32)
        e.self = dir / "llm.exe";
#else
        e.self = dir / "llm";
#endif
        e.repo = [cmd](const std::string & a) { return repo_arg(a, cmd.c_str()); };
        e.toolchain = [](const fs::path & r) { return llm::check::toolchain_dirs(r); };
        e.compress = [](const std::string & t, size_t n) { return llm::check::compress_output(t, n); };
        return llm::screen_cli::run(cmd, args, e);
    }
    if (cmd == "status") return cmd_simple(dir, "status", args);
    if (cmd == "stop") return cmd_simple(dir, "stop", args);
    std::fprintf(stderr, "llm: unknown command %s\n", cmd.c_str());
    return usage(2);
}
