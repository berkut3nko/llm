// llm lineedit-test: the line editor and the key reader driven by a test program (tools/test_native_lineedit.py).
//
//   llm lineedit-test           JSON requests on stdin, one per line; one JSON reply per request on stdout
//   llm lineedit-test --read [--idle S] [--mouse]   decodes the terminal's keys, one JSON line per key, until S
//                                         seconds pass without a key (default 5) or the input ends; --mouse also
//                                         reports clicks
#include "selftest.h"

#include "check.h"
#include "fetch.h"
#include "handoff.h"
#include "lineedit.h"
#include "owner_queue.h"
#include "permissions.h"
#include "pipeline.h"
#include "server-common.h"
#include "sha256.h"
#include "term.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <thread>
#include <cstdio>
#include <iostream>
#include <memory>
#include <string>

namespace llm::selftest {

namespace {

using lineedit::key;

json key_json(const key & k) {
    if (k.is_paste) {
        json a = json::array();
        a.push_back("paste");
        a.push_back(k.paste);
        return a;
    }
    if (k.none()) return json();
    if (k.name == "click") return json::array({"click", k.col, k.row});
    return json(k.name);
}

key key_from(const json & j) {
    if (j.is_string()) return key::named(j.get<std::string>());
    if (j.is_array() && j.size() == 2) return key::pasted(j.at(1).get<std::string>());
    return {};
}

std::vector<std::string> strings(const json & j) {
    std::vector<std::string> out;
    if (j.is_array())
        for (size_t i = 0; i < j.size(); ++i) out.push_back(j.at(i).get<std::string>());
    return out;
}

json string_array(const std::vector<std::string> & v) {
    json a = json::array();
    for (const auto & s : v) a.push_back(s);
    return a;
}

void reply(const json & j) {
    std::fputs((j.dump() + "\n").c_str(), stdout);
    std::fflush(stdout);
}

void add_all(lineedit::vocabulary & v, const json & adds) {
    if (!adds.is_array()) return;
    for (size_t i = 0; i < adds.size(); ++i) v.add_text(adds.at(i).at(0).get<std::string>(), adds.at(i).at(1).get<int>());
}

int read_keys(double idle_s, bool mouse) {
    auto reader = term::open_reader();
    if (!reader) {
        std::fputs("{\"error\":\"the input is not a terminal\"}\n", stdout);
        return 1;
    }
    reader->report_mouse(mouse);
    std::fputs("{\"ready\":true}\n", stdout);
    std::fflush(stdout);
    auto last = std::chrono::steady_clock::now();
    while (std::chrono::duration<double>(std::chrono::steady_clock::now() - last).count() < idle_s) {
        const key k = reader->read(20);
        if (k.none()) continue;
        last = std::chrono::steady_clock::now();
        json line = json::object();
        line["k"] = key_json(k);
        reply(line);
        if (k.name == "eof") break;
    }
    return 0;
}

}  // namespace

int lineedit(const std::vector<std::string> & args) {
    for (size_t i = 0; i < args.size(); ++i)
        if (args[i] == "--read") {
            double idle = 5.0;
            if (i + 2 < args.size() && args[i + 1] == "--idle") idle = std::stod(args[i + 2]);
            bool mouse = false;
            for (const auto & a : args) mouse = mouse || a == "--mouse";
            return read_keys(idle, mouse);
        }
    std::unique_ptr<lineedit::editor> ed;
    lineedit::vocabulary vocab;
    std::string line;
    while (std::getline(std::cin, line)) {
        json req = json::parse_no_throw(line);
        if (req.is_discarded() || !req.is_object()) {
            reply(json{{"error", "not a JSON object"}});
            continue;
        }
        const std::string op = req.value("op", std::string());
        if (op == "new") {
            lineedit::completer_fn comp;
            if (req.value("complete", false)) {
                // The test program answers each completion request on stdin.
                comp = [](const std::string & before) -> std::pair<size_t, std::vector<std::string>> {
                    reply(json{{"ask", before}});
                    std::string answer;
                    std::getline(std::cin, answer);
                    const json a = json::parse_no_throw(answer);
                    if (a.is_discarded()) return {0, {}};
                    return {a.value("start", size_t(0)), strings(a.value("cands", json::array()))};
                };
            }
            ed = std::make_unique<lineedit::editor>(strings(req.value("history", json::array())), comp);
            vocab = lineedit::vocabulary();
            reply(json{{"ok", true}});
        } else if (op == "vocab" && ed) {
            vocab = lineedit::vocabulary();
            add_all(vocab, req.value("add", json::array()));
            ed->set_vocabulary(req.value("add", json()).is_null() ? nullptr : &vocab);
            reply(json{{"ok", true}});
        } else if (op == "feed" && ed) {
            lineedit::action last;
            const json keys = req.value("keys", json::array());
            for (size_t i = 0; i < keys.size(); ++i) last = ed->feed(key_from(keys.at(i)));
            json act;
            if (!last.kind.empty()) {
                act = json::array();
                act.push_back(last.kind);
                if (last.kind == "submit") act.push_back(last.line);
                if (last.kind == "show") act.push_back(string_array(last.candidates));
            }
            json r = json::object();
            r["action"] = act;
            r["text"] = ed->text();
            r["cursor"] = ed->cursor();
            r["history"] = string_array(ed->history());
            r["ghost"] = ed->ghost();
            reply(r);
        } else if (op == "vt") {
            const auto [k, used] = lineedit::parse_vt(lineedit::to_u32(req.value("s", std::string())));
            json r = json::object();
            r["key"] = key_json(k);
            r["used"] = used;
            reply(r);
        } else if (op == "word") {
            lineedit::vocabulary v;
            add_all(v, req.value("add", json::array()));
            const std::string w = req.value("w", std::string());
            reply(json{{"r", req.value("fn", std::string()) == "complete" ? v.complete(w) : v.correct(w)}});
        } else if (op == "fuzzy") {
            reply(json{{"r", string_array(lineedit::fuzzy_files(req.value("q", std::string()),
                                                                strings(req.value("files", json::array())),
                                                                req.value("limit", size_t(30))))}});
        } else if (op == "sha256") {
            llm::sha256 h;
            const std::string s = req.value("s", std::string());
            const int repeat = req.value("repeat", 1);
            const size_t piece = req.value("piece", size_t(0));  // feed in pieces of this size, to test the buffering
            for (int i = 0; i < repeat; ++i) {
                if (piece == 0) {
                    h.update(s.data(), s.size());
                } else {
                    for (size_t o = 0; o < s.size(); o += piece) h.update(s.data() + o, std::min(piece, s.size() - o));
                }
            }
            reply(json{{"r", h.hex()}});
        } else if (op == "classify") {
            json keys = json::array();
            for (const auto a : perm::classify(req.value("cmd", std::string()))) keys.push_back(perm::key_of(a));
            reply(json{{"r", keys}});
        } else if (op == "glob") {
            reply(json{{"r", fetch::glob_match(req.value("p", std::string()), req.value("s", std::string()))}});
        } else if (op == "links") {
            const auto u8 = [](const std::string & s) { return std::filesystem::path(std::u8string(s.begin(), s.end())); };
            reply(json{{"r", term::linkify(req.value("text", std::string()), u8(req.value("root", std::string())),
                                           u8(req.value("cwd", std::string())))},
                       {"url", term::file_url(u8(req.value("file", std::string("x"))))}});
        } else if (op == "path") {
            reply(json{{"r", string_array(lineedit::complete_path(req.value("fragment", std::string()),
                                                                  req.value("base", std::string())))}});
        } else {
            reply(json{{"error", "unknown op or no editor: " + op}});
        }
    }
    return 0;
}

// llm pipeline-test: one JSON request per line on stdin, one JSON reply per line on stdout.
int pipeline(const std::string & self) {
    namespace fs = std::filesystem;
    namespace pl = llm::pipeline;
    auto utf8 = [](const std::string & s) { return fs::path(std::u8string(s.begin(), s.end())); };
    for (std::string line; std::getline(std::cin, line);) {
        const json req = json::parse_no_throw(line);
        if (req.is_discarded() || !req.is_object()) {
            reply(json{{"error", "not a JSON object"}});
            continue;
        }
        const std::string op = req.value("op", "");
        const fs::path repo = utf8(req.value("repo", std::string()));
        if (op == "effort") {
            reply(json{{"r", pl::infer_task_effort(req.value("text", ""))}});
        } else if (op == "operate") {
            reply(json{{"r", pl::is_operate_task(req.value("text", ""))}});
        } else if (op == "policy") {
            const auto [turns, eff] = pl::stage_policy(req.value("title", ""), req.value("base", 28),
                                                       req.value("mode", "auto"), req.value("task", ""));
            reply(json{{"turns", turns}, {"effort", eff}});
        } else if (op == "route") {
            const auto r = req.value("ask", false)
                               ? pl::route_question(req.value("text", ""), req.value("light", true))
                               : pl::route_task(req.value("title", ""), req.value("base", 28), req.value("mode", "auto"),
                                                req.value("task", ""), req.value("light", true), req.value("retries", 0));
            reply(json{{"light", r.light}, {"turns", r.turns}, {"effort", r.effort}, {"why", r.why}});
        } else if (op == "generator") {
            reply(json{{"r", pl::generator_of(req.value("cmd", ""), req.value("last", ""))},
                       {"short", pl::short_model(req.value("model", ""))}});
        } else if (op == "extension") {
            const auto e = pl::extension_for(req.value("title", ""), req.value("budget", 28), req.value("effort", "medium"),
                                             req.value("turns", 0), req.value("finished", false),
                                             req.value("failed_verify", false), req.value("stuck", false),
                                             req.value("mode", "auto"), req.value("continuations", 0),
                                             req.value("changed", false));
            reply(e ? json{{"turns", e->first}, {"effort", e->second}} : json{{"r", nullptr}});
        } else if (op == "handoff") {
            llm::handoff::facts f;
            f.changes = req.value("repo", std::string()).empty() ? std::string() : llm::handoff::changes(repo);
            f.last_command = req.value("last_command", "");
            f.last_tail = req.value("last_tail", "");
            f.last_ok = req.value("last_ok", true);
            f.turns = req.value("turns", 0);
            f.max_turns = req.value("max_turns", 0);
            f.compacts = req.value("compacts", 0);
            reply(json{{"note", llm::handoff::note(req.value("reply", ""), f, req.value("end", false))},
                       {"changes", f.changes}});
        } else if (op == "cards") {
            json a = json::array();
            for (const auto & c : pl::split_cards(req.value("text", "")))
                a.push_back(json{{"number", c.number}, {"title", c.title}, {"body", c.body},
                                 {"stage", pl::card_title(req.value("pack", "pack"), c)},
                                 {"goal", pl::pack_goal(pl::card_title(req.value("pack", "pack"), c))}});
            reply(json{{"r", a}, {"not_a_card", pl::pack_goal(req.value("title", ""))}});
        } else if (op == "parse_pipeline") {
            json a = json::array();
            for (const auto & s : pl::parse_pipeline_file(req.value("text", ""))) a.push_back(json{{"title", s.title}, {"task", s.task}});
            reply(json{{"r", a}});
        } else if (op == "tree_clean") {
            reply(json{{"r", pl::tree_clean(repo)}});
        } else if (op == "checkpoint") {
            reply(json{{"r", pl::checkpoint(repo, req.value("label", ""), req.value("clean", true))}});
        } else if (op == "rollback") {
            reply(json{{"r", pl::rollback(repo, req.value("commit", ""), req.value("clean", true))}});
        } else if (op == "write_checkpoint") {
            pl::memory_state st;
            st.goal = req.value("goal", "");
            st.goal_base = req.value("base", "");
            st.completed = strings(req.value("completed", json::array()));
            st.blocked = strings(req.value("blocked", json::array()));
            st.last_summary = req.value("summary", "");
            pl::write_checkpoint(repo, st, req.value("next", ""));
            reply(json{{"r", pl::read_memory(repo)}});
        } else if (op == "stamp_fresh") {
            reply(json{{"r", pl::stamp_fresh(repo)}});
        } else if (op == "verify_gate") {
            // abort_after: seconds until the gate is told to stop (the /abort of a running verify).
            std::atomic<bool> stop{req.value("stop", false)};
            const double after = req.value("abort_after", 0.0);
            std::thread timer;
            if (after > 0) timer = std::thread([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(int(after * 1000)));
                stop = true;
            });
            const fs::path exe = utf8(req.value("self", self));
            const auto t0 = std::chrono::steady_clock::now();
            const auto v = pl::verify_gate(exe, repo, stop);
            const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            if (timer.joinable()) {
                stop = true;
                timer.join();
            }
            reply(json{{"ok", v.ok}, {"ran", v.ran}, {"stopped", v.stopped}, {"tail", v.tail}, {"seconds", took}});
        } else if (op == "contract") {
            const auto res = check::run_contract(repo);
            std::vector<check::criterion> failed;
            json crits = json::array();
            for (const auto & c : res.criteria) {
                crits.push_back(json{{"id", c.id}, {"passed", c.passed}, {"claimed", c.claimed}});
                if (!c.passed) failed.push_back(c);
            }
            reply(json{{"present", res.present},
                       {"criteria", crits},
                       {"fix_task", failed.empty() ? "" : pl::contract_fix_task(failed)},
                       {"fix_title", pl::contract_fix_title(req.value("title", ""))}});
        } else if (op == "vulkan") {
            reply(json{{"r", pl::repo_has_vulkan(repo)}});
        } else {
            reply(json{{"error", "unknown op: " + op}});
        }
    }
    return 0;
}

// llm owner-test: the owner's request queue (owner_queue.h) over JSON lines, with the clock given in each request.
int owner_queue() {
    std::unique_ptr<llm::request_queue<std::string>> q = std::make_unique<llm::request_queue<std::string>>(20.0);
    for (std::string line; std::getline(std::cin, line);) {
        const json req = json::parse_no_throw(line);
        if (req.is_discarded() || !req.is_object()) {
            reply(json{{"error", "not a JSON object"}});
            continue;
        }
        const std::string op = req.value("op", "");
        if (op == "new") {
            q = std::make_unique<llm::request_queue<std::string>>(req.value("hold", 20.0));
            reply(json{{"ok", true}});
        } else if (op == "interactive") {
            q->push_interactive(req.value("id", ""));
            reply(json{{"ok", true}});
        } else if (op == "background") {
            reply(json{{"ok", q->offer_background(req.value("id", ""))}});
        } else if (op == "take") {
            const auto j = q->take(req.value("now", 0.0));
            reply(json{{"id", j ? *j : std::string()}, {"got", bool(j)}});
        } else if (op == "done") {
            q->on_done(req.value("now", 0.0));
            reply(json{{"ok", true}});
        } else if (op == "preempt") {
            reply(json{{"r", q->should_preempt()}});
        } else if (op == "status") {
            reply(json{{"busy", q->busy()}, {"waiting", int(q->waiting())}});
        } else {
            reply(json{{"error", "unknown op: " + op}});
        }
    }
    return 0;
}

}  // namespace llm::selftest
