#include "agent.h"

#include "dirs.h"

#include "handoff.h"
#include "proc.h"
#include "resources.h"
#include "server-common.h"
#include "tools.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <sstream>
#include <thread>

namespace fs = std::filesystem;

namespace llm::agent {

namespace {

constexpr int STUCK_NUDGE = 3;  // the same failing step this often: tell the model to change approach
constexpr int STUCK_STOP = 5;   // this often: stop the run
constexpr size_t NOTES_MAX = 3000;
constexpr size_t FILE_LIST_MAX = 4000;
// Request body characters per prompt token, for a body the engine has not counted yet. Measured 2.9 on Qwen3.8 (JSON
// escapes make a body longer than its text).
constexpr double BODY_CHARS_PER_TOKEN = 3.0;
// Turns between 2 compacts: a first message that alone fills the budget must not clear the context on each turn.
constexpr int COMPACT_GAP_TURNS = 3;
constexpr int HANDOFF_OUTPUT_TOKENS = 2048;

const char * NUDGE =
    "[harness] The same step failed %d times: %s. Do not repeat it. Read the error, check the assumption behind the "
    "step, and take a different approach.";
const char * CUT_OFF =
    "[harness] Your reply was cut off at the output limit, so nothing in it was run or written. Do not repeat it. "
    "Change an existing file with Edit on the specific lines; create a large new file in parts (Write about 150 "
    "lines, then add the rest with Edit).";

fs::path sessions_dir() {
    const fs::path d = dirs::state() / "sessions";
    std::error_code ec;
    fs::create_directories(d, ec);
    return d;
}

std::string stamp() {
    const std::time_t t = std::time(nullptr);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y%m%d-%H%M%S", std::localtime(&t));
    return buf;
}

std::string str_of(const json & j, const char * key) {
    return j.contains(key) && j.at(key).is_string() ? j.at(key).get<std::string>() : std::string();
}

// Thinking per request: on for a new instruction and after a failed step, off after a step that worked. Within one
// effort every request renders the same system prefix (see the chat template), so the prompt cache stays warm.
json think_kwargs(const std::string & effort, bool think) {
    if (effort == "low") return json{{"enable_thinking", false}};
    json kw = json::object();
    if (effort == "high") kw["reasoning_effort"] = "xhigh";
    if (!think) kw["enable_thinking"] = false;
    return kw;
}

const char * ASK_USER_SCHEMA = R"J({"type":"function","function":{"name":"AskUser","description":"Ask the user one question when the decision is theirs (a choice between approaches, a fact you cannot find in the repository). Give 2 to 4 short options; the user answers with a number or text. Do not ask for permission to do the task, and do not ask what you can find out yourself.","parameters":{"type":"object","properties":{"question":{"type":"string"},"options":{"type":"array","items":{"type":"string"}}},"required":["question"]}}})J";

tools::result ask(const events & ev, const std::string & args) {
    const json a = json::parse_no_throw(args);
    const std::string q = a.is_object() ? str_of(a, "question") : std::string();
    if (q.empty()) return {"AskUser needs a question.", true};
    std::vector<std::string> opts;
    if (a.contains("options") && a.at("options").is_array())
        for (size_t i = 0; i < a.at("options").size(); ++i)
            if (a.at("options").at(i).is_string()) opts.push_back(a.at("options").at(i).get<std::string>());
    const std::string answer = ev.ask_user(q, opts);
    if (answer.empty()) return {"(no answer: the run was stopped)", true};
    return {"The user answered: " + answer, false};
}

// The program that a shell command is about: the first word of its last "&&" or ";" part, after VAR=value words.
// A later command that runs the same program and passes clears the blocker, also with other options or a "cd" first.
std::string program_of(const std::string & command) {
    std::string part = command;
    for (const char * sep : {"&&", ";"}) {
        const size_t at = part.rfind(sep);
        if (at != std::string::npos) part = part.substr(at + std::strlen(sep));
    }
    part = part.substr(0, part.find('|'));
    std::istringstream ss(part);
    for (std::string w; ss >> w;)
        if (w.find('=') == std::string::npos) return w;
    return "";
}

// "<command>|<last output line>", digits as '#': the same failure gives the same text in a later context.
std::string blocker_of(const std::string & command, const std::string & output) {
    std::string line;
    std::istringstream ss(output);
    for (std::string l; std::getline(ss, l);) {
        if (!l.empty() && l.back() == '\r') l.pop_back();
        if (l.find_first_not_of(" \t") != std::string::npos) line = l;
    }
    std::string out = command.substr(0, 300) + "|" + line.substr(0, 160);
    for (char & c : out) {
        if (std::isdigit(static_cast<unsigned char>(c))) c = '#';
        if (c == '\n' || c == '\t') c = ' ';
    }
    return out;
}

// Decode speed per context size, kept per model in <state>/speed.json across runs. A rate is forward passes per second
// (tokens minus accepted drafts, per second of decode), so drafting does not change it much. The baseline of a size
// is the best median of COOL_WINDOW requests seen so far.
constexpr size_t COOL_WINDOW = 6;
constexpr double COOL_RATIO = 0.6;
constexpr int COOL_SECONDS = 900;
constexpr int COOL_ACCEPT_AFTER = 2;  // pauses in a row without recovery: the slower speed is the new normal
constexpr long COOL_MIN_TOKENS = 32;

struct speed_book {
    std::string model;
    std::map<int, std::vector<double>> window;  // size bucket -> recent rates
    int cools_in_a_row = 0;

    static int bucket(long context) { return context < 16000 ? 0 : context < 32000 ? 1 : context < 64000 ? 2 : 3; }
    static fs::path file() { return dirs::state() / "speed.json"; }

    double baseline(int b) const {
        std::ifstream f(file());
        const json j = json::parse_no_throw(std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()));
        const std::string k = std::to_string(b);
        if (!j.is_object() || !j.contains(model) || !j.at(model).is_object() || !j.at(model).contains(k)) return 0;
        return j.at(model).at(k).is_number() ? j.at(model).at(k).get<double>() : 0;
    }
    void set_baseline(int b, double v) const {
        std::string text;
        {
            std::ifstream f(file());
            text.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        }
        json j = json::parse_no_throw(text);
        if (!j.is_object()) j = json::object();
        if (!j.contains(model) || !j.at(model).is_object()) j[model] = json::object();
        j[model][std::to_string(b)] = std::round(v * 100) / 100;
        const fs::path tmp = file().string() + ".tmp";
        {
            std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
            o << j.dump(2);
        }
        std::error_code ec;
        fs::rename(tmp, file(), ec);
    }

    // A new rate. Returns the reason text when the run should cool down, else empty.
    std::string add(long context, double rate) {
        const int b = bucket(context);
        auto & w = window[b];
        w.push_back(rate);
        if (w.size() > COOL_WINDOW) w.erase(w.begin());
        if (w.size() < COOL_WINDOW) return "";
        std::vector<double> sorted = w;
        std::sort(sorted.begin(), sorted.end());
        const double median = (sorted[COOL_WINDOW / 2 - 1] + sorted[COOL_WINDOW / 2]) / 2;
        const double base = baseline(b);
        if (median >= COOL_RATIO * base) {
            cools_in_a_row = 0;
            if (median > base) set_baseline(b, median);
            return "";
        }
        window.clear();
        if (++cools_in_a_row > COOL_ACCEPT_AFTER) {
            set_baseline(b, median);  // still slow after the pauses: this is the machine's speed now
            cools_in_a_row = 0;
            return "";
        }
        char buf[200];
        std::snprintf(buf, sizeof buf, "decode %.1f passes/s, %.0f%% of the usual %.1f at this context size", median,
                      100 * median / base, base);
        return buf;
    }
};

}  // namespace

std::string blocker_question(const std::string & blocker) {
    const size_t bar = blocker.find('|');
    const std::string cmd = blocker.substr(0, bar);
    const std::string line = bar == std::string::npos ? "" : blocker.substr(bar + 1);
    return "QUESTION: The command `" + cmd + "` fails the same way in 2 contexts in a row" +
           (line.empty() ? std::string() : " (`" + line + "`)") + ". What must change before the task can go on?";
}

fs::path new_transcript() { return sessions_dir() / (stamp() + ".jsonl"); }

size_t remove_old_transcripts(int days) {
    const auto limit = fs::file_time_type::clock::now() - std::chrono::hours(24) * days;
    size_t n = 0;
    std::error_code ec;
    for (const fs::path & d : {sessions_dir(), sessions_dir() / "deleted"}) {
        if (!fs::is_directory(d, ec)) continue;
        for (const auto & e : fs::directory_iterator(d, ec)) {
            if (!e.is_regular_file(ec) || e.path().extension() != ".jsonl") continue;
            const auto t = fs::last_write_time(e.path(), ec);
            if (!ec && t < limit && fs::remove(e.path(), ec)) ++n;
        }
    }
    return n;
}

const char * name_of(stop_reason r) {
    switch (r) {
        case stop_reason::done: return "done";
        case stop_reason::turn_limit: return "turn limit";
        case stop_reason::output_limit: return "output limit";
        case stop_reason::stuck: return "stuck";
        case stop_reason::stopped: return "stopped";
        case stop_reason::failure: return "failure";
    }
    return "?";
}

std::string first_message(const fs::path & repo, const std::string & task, const std::string & context) {
    std::string msg;
    std::ifstream notes(repo / ".llm-worker.md");
    if (notes) {
        std::string text((std::istreambuf_iterator<char>(notes)), std::istreambuf_iterator<char>());
        if (text.size() > NOTES_MAX) text = text.substr(0, text.rfind('\n', NOTES_MAX)) + "\n[... cut: keep this file short]";
        if (text.find_first_not_of(" \t\r\n") != std::string::npos)
            msg += "Notes for this repository (from .llm-worker.md, written by the user):\n" + text + "\n\n";
    }
    if (!context.empty()) return msg + context + "\n\nTASK:\n" + task;
    std::atomic<bool> never{false};
    const auto files = proc::run({"git", "-C", repo.string(), "ls-files", "-co", "--exclude-standard"}, repo, 30000,
                                 &never, 256 * 1024);
    msg += "Repository: " + repo.string() + "\n";
    if (files.exit_code == 0 && !files.output.empty()) {
        std::string list = files.output;
        size_t n = std::count(list.begin(), list.end(), '\n');
        if (list.size() > FILE_LIST_MAX) {
            list = list.substr(0, list.rfind('\n', FILE_LIST_MAX) + 1);
            list += "[... " + std::to_string(n - size_t(std::count(list.begin(), list.end(), '\n'))) + " more files; use Glob]\n";
        }
        msg += "Files:\n" + list + "\n";
    }
    return msg + "TASK:\n" + task;
}

report run(const options & opt, const perm::policy & policy, const complete_fn & complete, const events & ev,
           const std::atomic<bool> & stop) {
    report rep;
    rep.transcript = opt.transcript.empty() ? new_transcript() : opt.transcript;
    std::ofstream log(rep.transcript, std::ios::app);
    auto record = [&](const json & m) { log << m.dump() << "\n"; log.flush(); };
    // Timing lines in the transcript, so a slow or stopped run can be explained afterwards. They have no "role", so
    // a conversation loaded back from the transcript skips them. Per request: request_s is the whole wait for the
    // model, timings is the engine's own share of it (the rest went to the queue, retries or the UI); outside_s is
    // the time since the previous request that no tool used (normally near 0: the harness and its UI); wall_s
    // differs from request_s when the clocks disagree, for example over a system sleep.
    using steady = std::chrono::steady_clock;
    using wall = std::chrono::system_clock;
    auto secs = [](auto d) { return std::round(std::chrono::duration<double>(d).count() * 10) / 10; };
    auto meta = [&](json m) { record(json{{"meta", std::move(m)}}); };
    auto iso_now = [] {
        const std::time_t t = wall::to_time_t(wall::now());
        char buf[32];
        std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%S", std::localtime(&t));
        return std::string(buf);
    };
    steady::time_point last_request_end{};
    double tool_s_since = 0;

    tools::toolbox box(opt.repo, policy, stop);
    json tool_schema = json::parse(tools::toolbox::schema());
    if (ev.ask_user) tool_schema.push_back(json::parse(ASK_USER_SCHEMA));
    json messages = json::array();
    // The conversation goes back to the caller however the run ends.
    struct keep {
        const json & m;
        std::string * out;
        ~keep() { if (out) *out = m.dump(); }
    } keep_session{messages, opt.session};
    auto add = [&](json m) { record(m); messages.push_back(std::move(m)); };
    const json earlier = opt.session && !opt.session->empty() ? json::parse_no_throw(*opt.session) : json();
    if (earlier.is_array() && !earlier.empty()) {
        messages = earlier;
        add(json{{"role", "user"}, {"content", opt.task}});
    } else {
        add(json{{"role", "system"}, {"content", std::string(resources::system_prompt)}});
        add(json{{"role", "user"}, {"content", first_message(opt.repo, opt.task, opt.context)}});
    }
    auto steer = [&]() {
        const std::string s = ev.take_steer ? ev.take_steer() : std::string();
        if (!s.empty()) add(json{{"role", "user"}, {"content", "[user, while you worked] " + s}});
        return !s.empty();
    };

    std::map<std::string, int> failures;  // tool name + arguments -> times it failed
    bool think = true;
    int cut_offs = 0;

    // The context size: the engine's count for the last request, plus an estimate for what was added since.
    long counted_tokens = 0;
    size_t counted_chars = 0;
    int last_compact_turn = -COMPACT_GAP_TURNS;
    handoff::facts hf;
    std::string failing_command;   // the last Bash command that failed and did not pass since
    std::string context_blocker;   // the blocker at the last compact
    bool blocker_failed_here = false;  // the blocker failed again after the last compact
    speed_book speeds;
    auto body_of = [&](const json & msgs, int max_tokens, bool with_thinking) {
        return json{{"messages", msgs},
                    {"tools", tool_schema},
                    {"stream", false},
                    {"max_tokens", max_tokens},
                    {"chat_template_kwargs", think_kwargs(opt.effort, with_thinking)}}
            .dump();
    };
    // The model's part of the handoff note, then the harness facts. The exchange stays out of the conversation; the
    // transcript keeps the note in a meta line. False when the request failed.
    auto write_handoff = [&](bool end, long tokens, std::string & note) {
        json msgs = messages;
        msgs.push_back(json{{"role", "user"}, {"content", handoff::request(end, tokens)}});
        std::string out;
        const auto t0 = steady::now();
        const bool answered = complete(body_of(msgs, HANDOFF_OUTPUT_TOKENS, false), out);
        if (!answered) {
            meta(json{{"handoff", {{"end", end}, {"ok", false}, {"error", out.substr(0, 300)}}}});
            return false;
        }
        const json resp = json::parse_no_throw(out);
        std::string reply;
        if (resp.is_object() && resp.contains("choices") && !resp.at("choices").empty())
            reply = str_of(resp.at("choices").at(size_t(0)).at("message"), "content");
        hf.changes = handoff::changes(opt.repo);
        hf.turns = rep.turns;
        hf.max_turns = opt.max_turns;
        hf.compacts = rep.compacts;
        note = handoff::note(reply, hf, end);
        meta(json{{"handoff", {{"end", end}, {"ok", true}, {"tokens", tokens},
                               {"request_s", secs(steady::now() - t0)}, {"note", note}}}});
        return true;
    };

    for (rep.turns = 0; rep.turns < opt.max_turns; ++rep.turns) {
        if (stop) { rep.reason = stop_reason::stopped; return rep; }
        std::string body_text = body_of(messages, opt.max_output_tokens, think);
        const long tokens = counted_chars > 0 && body_text.size() >= counted_chars
                                ? counted_tokens + long(double(body_text.size() - counted_chars) / BODY_CHARS_PER_TOKEN)
                                : long(double(body_text.size()) / BODY_CHARS_PER_TOKEN);
        if (opt.compact_tokens > 0 && tokens >= opt.compact_tokens && rep.turns > 0 &&
            rep.turns - last_compact_turn >= COMPACT_GAP_TURNS) {
            last_compact_turn = rep.turns;
            if (!rep.blocker.empty() && rep.blocker == context_blocker && blocker_failed_here) {
                // The context before this one ended on the same failure: a third one would not move either.
                rep.reason = stop_reason::stuck;
                rep.summary = "stopped: blocked in 2 contexts in a row\n" + blocker_question(rep.blocker);
                meta(json{{"blocked", rep.blocker}});
                return rep;
            }
            context_blocker = rep.blocker;
            blocker_failed_here = false;
            std::string note;
            if (write_handoff(false, tokens, note)) {
                messages = json::array();
                add(json{{"role", "system"}, {"content", std::string(resources::system_prompt)}});
                add(json{{"role", "user"}, {"content", first_message(opt.repo, opt.task, opt.context) + "\n\n" + note}});
                ++rep.compacts;
                counted_tokens = 0;
                counted_chars = 0;
                think = true;
                if (ev.on_compact) ev.on_compact(tokens, note);
                body_text = body_of(messages, opt.max_output_tokens, think);
            } else if (stop) {
                rep.reason = stop_reason::stopped;
                return rep;
            }
        }
        if (ev.on_turn) ev.on_turn(rep.turns + 1);
        std::string out;
        const std::string started = iso_now();
        const auto t0 = steady::now();
        const auto w0 = wall::now();
        const double outside = last_request_end == steady::time_point{}
                                   ? 0.0
                                   : std::max(0.0, secs(t0 - last_request_end) - tool_s_since);
        const bool answered = complete(body_text, out);
        last_request_end = steady::now();
        tool_s_since = 0;
        json m = {{"t", started},
                  {"turn", rep.turns + 1},
                  {"request_s", secs(last_request_end - t0)},
                  {"wall_s", secs(wall::now() - w0)},
                  {"outside_s", std::round(outside * 10) / 10},
                  {"body_chars", body_text.size()},
                  {"ok", answered}};
        if (!answered) {
            m["error"] = out.substr(0, 300);
            meta(std::move(m));
            rep.reason = stop ? stop_reason::stopped : stop_reason::failure;
            rep.error = out;
            return rep;
        }
        const json resp = json::parse_no_throw(out);
        if (resp.is_object() && resp.contains("timings") && resp.at("timings").is_object()) {
            json t = json::object();
            for (const char * k : {"cache_n", "prompt_n", "prompt_ms", "predicted_n", "predicted_ms", "draft_n",
                                   "draft_n_accepted"})
                if (resp.at("timings").contains(k)) t[k] = resp.at("timings").at(k);
            const auto count = [&](const char * k) {
                return t.contains(k) && t.at(k).is_number() ? t.at(k).get<long>() : 0L;
            };
            if (count("cache_n") + count("prompt_n") > 0) {
                counted_tokens = count("cache_n") + count("prompt_n");
                counted_chars = body_text.size();
            }
            const long passes = count("predicted_n") - count("draft_n_accepted");
            const double decode_ms = t.contains("predicted_ms") && t.at("predicted_ms").is_number()
                                         ? t.at("predicted_ms").get<double>() : 0.0;
            if (opt.cool_down && count("predicted_n") >= COOL_MIN_TOKENS && passes > 0 && decode_ms > 0) {
                if (speeds.model.empty()) speeds.model = resp.contains("model") && resp.at("model").is_string()
                                                             ? resp.at("model").get<std::string>() : "default";
                const std::string why = speeds.add(counted_tokens, passes * 1000.0 / decode_ms);
                if (!why.empty()) {
                    const char * env = std::getenv("LLM_COOL_SECONDS");  // tests: a short pause
                    const int seconds = env && *env ? std::atoi(env) : COOL_SECONDS;
                    meta(json{{"cool", {{"seconds", seconds}, {"why", why}}}});
                    if (ev.on_cool) ev.on_cool(seconds, why);
                    for (int s = 0; s < seconds && !stop; ++s) std::this_thread::sleep_for(std::chrono::seconds(1));
                }
            }
            m["timings"] = std::move(t);
        }
        meta(std::move(m));
        if (resp.is_discarded() || !resp.contains("choices") || resp.at("choices").empty()) {
            rep.reason = stop_reason::failure;
            rep.error = "unreadable response from the model";
            return rep;
        }
        const json & choice = resp.at("choices").at(size_t(0));
        const json & msg = choice.at("message");
        const std::string content = str_of(msg, "content");
        const std::string reasoning = str_of(msg, "reasoning_content");
        const std::string finish = str_of(choice, "finish_reason");
        const bool has_calls = msg.contains("tool_calls") && msg.at("tool_calls").is_array() && !msg.at("tool_calls").empty();

        json am = {{"role", "assistant"}, {"content", content}};
        if (!reasoning.empty()) am["reasoning_content"] = reasoning;
        // A call whose arguments are not a JSON object (cut off at the output limit, or malformed) is kept in the
        // history with "{}": the chat template parses every earlier call's arguments, and one broken call would
        // make every later request fail.
        std::vector<bool> bad_args;
        if (has_calls) {
            json calls_copy = msg.at("tool_calls");
            for (auto & c : calls_copy) {
                bool bad = false;
                if (c.contains("function") && c["function"].contains("arguments") && c["function"]["arguments"].is_string()) {
                    const json a = json::parse_no_throw(c["function"]["arguments"].get<std::string>());
                    if (a.is_discarded() || !a.is_object()) {
                        c["function"]["arguments"] = "{}";
                        bad = true;
                    }
                }
                bad_args.push_back(bad);
            }
            am["tool_calls"] = calls_copy;
        }
        add(am);
        if (!content.empty() && ev.on_text) ev.on_text(content);

        if (!has_calls) {
            if (finish == "length") {
                if (++cut_offs >= 2) { rep.reason = stop_reason::output_limit; rep.summary = content; return rep; }
                add(json{{"role", "user"}, {"content", std::string(CUT_OFF)}});
                think = true;
                continue;
            }
            if (steer()) {  // the user wrote while the model finished: it answers that first
                think = true;
                continue;
            }
            rep.reason = stop_reason::done;
            rep.summary = content;
            return rep;
        }
        cut_offs = 0;

        bool any_failed = false;
        std::string nudge;
        const json & calls = msg.at("tool_calls");
        for (size_t ci = 0; ci < calls.size(); ++ci) {
            const json & call = calls.at(ci);
            const std::string id = str_of(call, "id");
            const json & fn = call.at("function");
            const std::string name = str_of(fn, "name");
            const std::string args = fn.contains("arguments") && fn.at("arguments").is_string()
                                         ? fn.at("arguments").get<std::string>()
                                         : (fn.contains("arguments") ? fn.at("arguments").dump() : std::string("{}"));
            if (ev.on_call) ev.on_call(name, args);
            const auto tool_t0 = steady::now();
            tools::result r = stop ? tools::result{"(stopped by the user)", true}
                              : ci < bad_args.size() && bad_args[ci] && finish == "length"
                                  ? tools::result{"Your reply hit the output limit, so this " + name +
                                                      " call was cut off and nothing was run. Think less before a call, "
                                                      "and write a long file in parts: Write the first part, then add "
                                                      "the rest with Edit, at most about 150 lines per call.",
                                                  true}
                              : name == "AskUser" && ev.ask_user ? ask(ev, args)
                                                                 : box.call(name, args);
            const double tool_s = secs(steady::now() - tool_t0);
            tool_s_since += tool_s;
            if (name == "Bash") {
                const json a = json::parse_no_throw(args);
                hf.last_command = a.is_object() ? str_of(a, "command") : std::string();
                hf.last_ok = !r.is_error;
                hf.last_tail = r.text.size() > 2000 ? r.text.substr(r.text.size() - 2000) : r.text;
                if (r.is_error) {
                    failing_command = hf.last_command;
                    rep.blocker = blocker_of(hf.last_command, r.text);
                    blocker_failed_here = true;
                } else if (!failing_command.empty() &&
                           (hf.last_command == failing_command ||
                            (!program_of(failing_command).empty() &&
                             program_of(hf.last_command) == program_of(failing_command)))) {
                    failing_command.clear();
                    rep.blocker.clear();
                }
            }
            meta(json{{"tool", name}, {"s", tool_s}, {"ok", !r.is_error}});
            ++rep.tool_calls;
            if (r.is_error) {
                ++rep.failed_calls;
                any_failed = true;
                const int n = ++failures[name + "\x1f" + args];
                if (n >= STUCK_STOP) {
                    rep.reason = stop_reason::stuck;
                    rep.summary = "stopped: the same " + name + " step failed " + std::to_string(n) + " times";
                    if (ev.on_result) ev.on_result(name, false, r.text);
                    add(json{{"role", "tool"}, {"tool_call_id", id}, {"content", r.text}});
                    return rep;
                }
                if (n == STUCK_NUDGE) {
                    char buf[512];
                    std::snprintf(buf, sizeof buf, NUDGE, n, name.c_str());
                    nudge = buf;
                }
            }
            if (ev.on_result) ev.on_result(name, !r.is_error, r.text);
            add(json{{"role", "tool"}, {"tool_call_id", id}, {"content", r.text}});
        }
        if (!nudge.empty()) add(json{{"role", "user"}, {"content", nudge}});
        const bool steered = steer();
        think = any_failed || !nudge.empty() || steered;
    }
    rep.reason = stop_reason::turn_limit;
    if (opt.handoff_at_end && !stop) {
        std::string note;
        if (write_handoff(true, 0, note)) rep.handoff = std::move(note);
    }
    return rep;
}

}  // namespace llm::agent
