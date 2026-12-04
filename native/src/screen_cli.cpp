#include "screen_cli.h"

#include "proc.h"
#include "screen.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <thread>

namespace fs = std::filesystem;

namespace llm::screen_cli {

namespace {

// ------------------------------------------------------------------------------------------------ helpers
struct parsed {
    std::map<std::string, std::string> opt;  // options with a value
    std::set<std::string> flag;              // options without one
    std::vector<std::string> pos;            // the rest, in order
    std::vector<std::string> after;          // everything after "--"
};

// Splits args; `with_value` options take the next argument. An unknown option is an error.
bool parse(const std::string & cmd, const std::vector<std::string> & args, const std::set<std::string> & with_value,
           const std::set<std::string> & flags, parsed & p) {
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string & a = args[i];
        if (a == "--") {
            p.after.assign(args.begin() + long(i) + 1, args.end());
            return true;
        }
        if (with_value.count(a)) {
            if (i + 1 >= args.size()) {
                std::fprintf(stderr, "llm %s: %s needs a value\n", cmd.c_str(), a.c_str());
                return false;
            }
            p.opt[a] = args[++i];
        } else if (flags.count(a)) {
            p.flag.insert(a);
        } else if (a.size() > 1 && a[0] == '-' && !std::isdigit((unsigned char)a[1])) {
            std::fprintf(stderr, "llm %s: unknown option %s\n", cmd.c_str(), a.c_str());
            return false;
        } else {
            p.pos.push_back(a);
        }
    }
    return true;
}

int fail(const std::string & cmd, const std::string & msg) {
    std::fprintf(stderr, "llm %s: %s\n", cmd.c_str(), msg.c_str());
    return 1;
}

std::string lower(std::string s) {
    for (auto & c : s) c = char(std::tolower((unsigned char)c));
    return s;
}

// At most n characters of UTF-8 text, cut at a character boundary.
std::string cut(const std::string & s, size_t n) {
    size_t chars = 0, i = 0;
    for (; i < s.size(); ++i) {
        if ((s[i] & 0xC0) != 0x80) {
            if (chars == n) break;
            ++chars;
        }
    }
    return s.substr(0, i);
}

std::string pad(const std::string & s, size_t width) {
    size_t chars = 0;
    for (char c : s) chars += (c & 0xC0) != 0x80;
    return chars >= width ? s : s + std::string(width - chars, ' ');
}

std::string hms() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[16];
    std::strftime(buf, sizeof buf, "%H%M%S", &tm);
    return buf;
}

std::string slug(const std::string & text) {
    std::string out;
    bool dash = false;
    for (char c : text) {
        if (std::isalnum((unsigned char)c) && (unsigned char)c < 128) {
            if (dash && !out.empty()) out += '-';
            out += char(std::tolower((unsigned char)c));
            dash = false;
        } else {
            dash = true;
        }
        if (out.size() >= 40) break;
    }
    return out.empty() ? "shot" : out;
}

std::string fmt(double v) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%g", v);
    return buf;
}

int to_int(const std::string & cmd, const std::string & s) {
    try {
        size_t used = 0;
        const int v = std::stoi(s, &used);
        if (used == s.size()) return v;
    } catch (const std::exception &) {
    }
    std::fprintf(stderr, "llm %s: '%s' is not a whole number\n", cmd.c_str(), s.c_str());
    std::exit(2);
}

double to_double(const std::string & cmd, const std::string & s) {
    try {
        return std::stod(s);
    } catch (const std::exception &) {
        std::fprintf(stderr, "llm %s: '%s' is not a number\n", cmd.c_str(), s.c_str());
        std::exit(2);
    }
}

std::optional<screen::region> region_of(const std::string & cmd, const std::string & text) {
    if (text.empty()) return std::nullopt;
    int v[4];
    std::string t;
    for (char c : text)
        if (c != ' ') t += c;
    if (std::sscanf(t.c_str(), "%d,%d,%d,%d", &v[0], &v[1], &v[2], &v[3]) != 4) {
        std::fprintf(stderr, "llm %s: --region must be X,Y,W,H in pixels, e.g. --region 0,0,800,600\n", cmd.c_str());
        std::exit(2);
    }
    return screen::region{v[0], v[1], v[2], v[3]};
}

// \n, \t, \r and \\ in typed text.
std::string unescape(const std::string & s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '\\' || i + 1 >= s.size()) { out += s[i]; continue; }
        const char c = s[++i];
        if (c == 'n') out += '\n';
        else if (c == 't') out += '\t';
        else if (c == 'r') out += '\r';
        else if (c == '\\') out += '\\';
        else { out += '\\'; out += c; }  // an unknown escape stays as typed
    }
    return out;
}

void set_env(const std::string & name, const std::string & value) {
#if defined(_WIN32)
    _putenv_s(name.c_str(), value.c_str());
#else
    setenv(name.c_str(), value.c_str(), 1);
#endif
}

// The toolchain of the repository goes in front of PATH, as `llm verify` builds with it.
void path_with_toolchain(const env & e, const fs::path & repo) {
    if (!e.toolchain) return;
#if defined(_WIN32)
    const char sep = ';';
#else
    const char sep = ':';
#endif
    std::string front;
    for (const auto & d : e.toolchain(repo)) front += d.string() + sep;
    if (front.empty()) return;
    const char * cur = std::getenv("PATH");
    set_env("PATH", front + (cur ? cur : ""));
}

fs::path resolve_in(const fs::path & repo, const std::string & p) {
    fs::path q = fs::path(p);
    if (!p.empty() && p[0] == '~') {
#if defined(_WIN32)
        const char * h = std::getenv("USERPROFILE");
#else
        const char * h = std::getenv("HOME");
#endif
        q = fs::path(h ? h : "") / fs::path(p.size() > 2 ? p.substr(2) : "");
    }
    std::error_code ec;
    return fs::absolute(q.is_absolute() ? q : repo / q, ec).lexically_normal();
}

void print_saved(const screen::shot & r, const std::string & what) {
    std::error_code ec;
    std::printf("saved %s (%dx%d) - %s\n", fs::absolute(r.path, ec).string().c_str(), r.w, r.h, what.c_str());
    if (r.flat)
        std::printf("warning: the capture is one flat color - the window has not drawn yet or shows nothing; "
                    "wait a few seconds and capture again\n");
}

void print_windows() {
    const auto rows = screen::list_windows();
    if (rows.empty()) {
        std::printf("no windows found\n");
        return;
    }
    for (const auto & w : rows) {
        std::string flags = std::string(w.foreground ? " [front]" : "") + (w.minimized ? " [minimized]" : "");
        char size[32];
        std::snprintf(size, sizeof size, "%5dx%-5d", w.w, w.h);
        std::printf("%s %s %s %s%s\n", pad("#" + std::to_string(w.id), 10).c_str(), pad(cut(w.process, 22), 22).c_str(), size,
                    cut(w.title, 80).c_str(), flags.c_str());
    }
}

std::string listing(const std::vector<std::pair<uint64_t, std::string>> & ws, size_t max = 5) {
    std::string s;
    for (size_t i = 0; i < ws.size() && i < max; ++i)
        s += (s.empty() ? "" : "; ") + ("#" + std::to_string(ws[i].first) + " " + cut(ws[i].second, 50));
    return s;
}

// Asks the local vision model about a capture: `llm ask --image`, with the image shrunk to what the model sees.
void inspect(const env & e, const fs::path & png, const std::string & question) {
    try {
        const auto [vpath, scale] = screen::downscale_for_vision(png);
        if (scale < 1.0)
            std::printf("(the vision model sees it at %.2fx: divide its x,y by %.2f for `llm win ... click X Y`)\n", scale, scale);
        std::fflush(stdout);
        const auto r = proc::run({e.self.string(), "ask", "--image", vpath.string(), "--no-web", "--no-pick", question},
                                 fs::current_path(), 1800 * 1000, nullptr, 256 * 1024);
        std::printf("\n%s\n", r.output.c_str());
    } catch (const screen::error & ex) {
        std::printf("\n(no vision check: %s)\n", ex.what());
    }
}

// The newest program a build made, when none is named: the build folders are searched for executables whose name
// does not look like a build helper or a test.
std::optional<fs::path> built_executable(const fs::path & repo, const std::string & explicit_exe) {
    std::error_code ec;
    if (!explicit_exe.empty()) {
        fs::path p = resolve_in(repo, explicit_exe);
#if defined(_WIN32)
        if (!fs::is_regular_file(p, ec) && fs::is_regular_file(fs::path(p.string() + ".exe"), ec)) p += ".exe";
#endif
        if (fs::is_regular_file(p, ec)) return p;
        return std::nullopt;
    }
    std::optional<std::pair<fs::file_time_type, fs::path>> best;
    for (const char * sub : {"build", "build-release", "build-debug", "out", "bin", "Binaries"}) {
        const fs::path base = repo / sub;
        if (!fs::is_directory(base, ec)) continue;
        for (auto it = fs::recursive_directory_iterator(base, fs::directory_options::skip_permission_denied, ec);
             it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (ec || !it->is_regular_file(ec)) continue;
            const fs::path & p = it->path();
            const std::string name = lower(p.filename().string());
#if defined(_WIN32)
            if (lower(p.extension().string()) != ".exe") continue;
#else
            if (p.has_extension() && p.extension() != ".x86_64" && p.extension() != ".bin") continue;
            if ((fs::status(p, ec).permissions() & fs::perms::owner_exec) == fs::perms::none) continue;
#endif
            bool helper = false;
            for (const char * tok : {"cmake", "compilerid", "test", "gtest", "catch"}) helper = helper || name.find(tok) != std::string::npos;
            if (helper) continue;
            const auto t = fs::last_write_time(p, ec);
            if (!best || t > best->first) best = {t, p};
        }
    }
    if (!best) return std::nullopt;
    return best->second;
}

std::string tail_lines(const std::string & text, size_t n) {
    std::vector<std::string> lines;
    std::istringstream is(text);
    for (std::string l; std::getline(is, l);) lines.push_back(l);
    std::string out;
    for (size_t i = lines.size() > n ? lines.size() - n : 0; i < lines.size(); ++i) out += lines[i] + "\n";
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) out.pop_back();
    return out;
}

std::string read_file(const fs::path & p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

void sleep_s(double s) { std::this_thread::sleep_for(std::chrono::milliseconds(int64_t(s * 1000))); }

// ------------------------------------------------------------------------------------------------ shot
int cmd_shot(const std::vector<std::string> & args, const env & e) {
    parsed p;
    if (!parse("shot", args, {"--monitor", "--region", "--out", "--inspect"}, {"--list", "--screen"}, p)) return 2;
    if (p.flag.count("--list")) {
        print_windows();
        return 0;
    }
    const std::string query = p.pos.empty() ? "" : p.pos[0];
    const int monitor_n = p.opt.count("--monitor") ? to_int("shot", p.opt["--monitor"]) : 0;
    const auto part = region_of("shot", p.opt.count("--region") ? p.opt["--region"] : "");
    const fs::path dir = fs::current_path() / ".agent" / "screenshots";
    screen::shot r;
    std::string what;
    screen::window win;
    const bool whole = p.flag.count("--screen") || monitor_n;
    try {
        if (whole) {
            const fs::path out = p.opt.count("--out") ? fs::path(p.opt["--out"]) : dir / ("screen-" + hms() + ".png");
            r = screen::capture_screen(out, monitor_n, part);
            what = "screen" + (monitor_n ? " (monitor " + std::to_string(monitor_n) + ")" : std::string());
        } else if (!query.empty()) {
            win = screen::find_window(query);
            const fs::path out = p.opt.count("--out") ? fs::path(p.opt["--out"]) : dir / (slug(win.title) + "-" + hms() + ".png");
            r = screen::capture_window(win, out, part);
            what = "window '" + cut(win.title, 60) + "' (" + win.process + ")";
        } else {
            std::fputs("usage: llm shot \"TITLE\" | --screen | --monitor N | --list   [--region X,Y,W,H] [--out FILE] "
                       "[--inspect \"question\"]\n", stderr);
            return 2;
        }
    } catch (const screen::error & ex) {
        return fail("shot", ex.what());
    }
    print_saved(r, what);
    if (!whole && !win.others.empty()) std::printf("also matched: %s\n", listing(win.others).c_str());
    if (p.opt.count("--inspect")) inspect(e, r.path, p.opt["--inspect"]);
    return 0;
}

// ------------------------------------------------------------------------------------------------ win
int cmd_win(const std::vector<std::string> & args) {
    if (args.size() == 1 && (args[0] == "list" || args[0] == "--list")) {
        try {
            print_windows();
        } catch (const screen::error & ex) {
            return fail("win", ex.what());
        }
        return 0;
    }
    parsed p;
    if (!parse("win", args, {"--index", "--timeout"}, {"--right", "--double", "--escapes"}, p)) return 2;
    if (p.pos.size() < 2) {
        std::fputs("usage: llm win list | llm win \"TITLE\" ACTION [ARGS]\n"
                   "  ACTION: wait [--timeout S] | focus | restore | minimize | maximize | close | move X Y | resize W H\n"
                   "          click X Y [--right] [--double] | type \"text\" [--escapes] | key ctrl+s ... | scroll N [X Y]\n"
                   "          controls | press \"Button name\" [--index N]\n"
                   "  TITLE: a part of the title, exe:NAME, pid:N or #ID\n", stderr);
        return 2;
    }
    const std::string query = p.pos[0], act = p.pos[1];
    const std::vector<std::string> a(p.pos.begin() + 2, p.pos.end());
    static const std::set<std::string> changes = {"type", "key", "click", "scroll", "press", "close", "minimize",
                                                  "maximize", "move", "resize", "focus", "restore"};
    static const std::set<std::string> known = {"wait", "controls", "type", "key", "click", "scroll", "press", "close",
                                                "minimize", "maximize", "move", "resize", "focus", "restore"};
    if (!known.count(act)) return fail("win", "unknown action '" + act + "'; run: llm win -h");
    auto need = [&](size_t n, const char * usage) {
        if (a.size() < n) {
            std::fprintf(stderr, "usage: llm win \"TITLE\" %s\n", usage);
            std::exit(2);
        }
    };
    try {
        const screen::window win = act == "wait"
            ? screen::wait_window(query, p.opt.count("--timeout") ? to_double("win", p.opt["--timeout"]) : 15.0)
            : screen::find_window(query);
        if (changes.count(act) && win.ambiguous) {
            std::vector<std::pair<uint64_t, std::string>> all = {{win.id, win.title}};
            all.insert(all.end(), win.others.begin(), win.others.end());
            std::fprintf(stderr, "llm win: several windows match '%s': %s  - repeat with the #id you mean\n",
                         query.c_str(), listing(all, 11).c_str());
            return 2;
        }
        if (act == "wait") std::printf("found #%llu '%s' (%s)\n", (unsigned long long)win.id, win.title.c_str(), win.process.c_str());
        if (!win.others.empty()) std::printf("also matched: %s\n", listing(win.others).c_str());
        if (act == "wait") return 0;
        const std::string name = "'" + cut(win.title, 60) + "'";
        if (act == "focus") {
            if (!screen::focus(win)) return fail("win", "could not bring " + name + " to the front");
            std::printf("focus: %s\n", name.c_str());
        } else if (act == "restore" || act == "minimize" || act == "maximize") {
            act == "restore" ? screen::restore(win) : act == "minimize" ? screen::minimize(win) : screen::maximize(win);
            std::printf("%s: %s\n", act.c_str(), name.c_str());
        } else if (act == "close") {
            const bool gone = screen::close(win);
            std::printf("close: %s%s\n", name.c_str(),
                        gone ? "" : " (still open: it may ask to save changes; capture it and answer)");
        } else if (act == "move") {
            need(2, "move X Y");
            screen::move(win, to_int("win", a[0]), to_int("win", a[1]));
            std::printf("moved %s to %s,%s\n", name.c_str(), a[0].c_str(), a[1].c_str());
        } else if (act == "resize") {
            need(2, "resize W H");
            screen::resize(win, to_int("win", a[0]), to_int("win", a[1]));
            std::printf("resized %s to %sx%s\n", name.c_str(), a[0].c_str(), a[1].c_str());
        } else if (act == "click") {
            need(2, "click X Y [--right] [--double]");
            screen::click(win, to_int("win", a[0]), to_int("win", a[1]), p.flag.count("--right") ? "right" : "left",
                          p.flag.count("--double") > 0);
            std::printf("clicked %s,%s in %s\n", a[0].c_str(), a[1].c_str(), name.c_str());
        } else if (act == "type") {
            need(1, "type \"text\"");
            std::string text;
            for (const auto & s : a) text += (text.empty() ? "" : " ") + s;
            if (p.flag.count("--escapes")) text = unescape(text);
            screen::type_text(win, text);
            size_t chars = 0;
            for (char c : text) chars += (c & 0xC0) != 0x80;
            std::printf("typed %zu characters into %s\n", chars, name.c_str());
        } else if (act == "key") {
            need(1, "key ctrl+s");
            std::string all;
            for (const auto & combo : a) {
                screen::key(win, combo);
                all += (all.empty() ? "" : " ") + combo;
            }
            std::printf("pressed %s in %s\n", all.c_str(), name.c_str());
        } else if (act == "scroll") {
            need(1, "scroll N [X Y]");
            std::optional<int> x, y;
            if (a.size() >= 3) { x = to_int("win", a[1]); y = to_int("win", a[2]); }
            screen::scroll(win, to_int("win", a[0]), x, y);
            std::printf("scrolled %s in %s\n", a[0].c_str(), name.c_str());
        } else if (act == "controls") {
            const auto items = screen::controls(win);
            if (items.empty())
                std::printf("no named controls found in %s (UI Automation sees nothing; use llm shot + click X Y)\n", name.c_str());
            for (const auto & c : items)
                std::printf("%s %5d,%-5d %4dx%-4d %s%s%s\n", pad(cut(c.type, 14), 14).c_str(), c.x, c.y, c.w, c.h,
                            c.enabled ? "" : "(disabled) ", c.focused ? "(focused) " : "", cut(c.name, 70).c_str());
        } else if (act == "press") {
            need(1, "press \"Button name\" [--index N]");
            std::string label;
            for (const auto & s : a) label += (label.empty() ? "" : " ") + s;
            const std::string how = screen::press(win, label, p.opt.count("--index") ? to_int("win", p.opt["--index"]) : 0);
            std::printf("pressed '%s' in %s (%s)\n", label.c_str(), name.c_str(), how.c_str());
        }
    } catch (const screen::error & ex) {
        return fail("win", ex.what());
    }
    return 0;
}

// ------------------------------------------------------------------------------------------------ launch
int cmd_launch(const std::vector<std::string> & args, const env & e) {
    parsed p;
    if (!parse("launch", args, {"-d", "--dir", "--cwd", "--wait", "--shot", "--settle", "--monitor"}, {}, p)) return 2;
    if (p.pos.empty()) {
        std::fputs("usage: llm launch EXE [ARGS] [-d REPO] [--cwd DIR] [--wait S] [--monitor N] [--shot FILE.png] "
                   "[--settle S] [-- PROGRAM OPTIONS]\n", stderr);
        return 2;
    }
    const std::string dir_arg = p.opt.count("-d") ? p.opt["-d"] : p.opt.count("--dir") ? p.opt["--dir"] : "";
    const fs::path repo = dir_arg.empty() ? fs::current_path() : e.repo(dir_arg);
    std::error_code ec;
    fs::path exe = resolve_in(repo, p.pos[0]);
#if defined(_WIN32)
    if (!fs::is_regular_file(exe, ec) && fs::is_regular_file(fs::path(exe.string() + ".exe"), ec)) exe += ".exe";
#endif
    if (!fs::is_regular_file(exe, ec)) return fail("launch", "no program " + exe.string() + "; build it first (llm verify)");
    const fs::path cwd = p.opt.count("--cwd") ? resolve_in(repo, p.opt["--cwd"]) : repo;
    const double wait_s = p.opt.count("--wait") ? to_double("launch", p.opt["--wait"]) : 30.0;
    const double settle_s = p.opt.count("--settle") ? to_double("launch", p.opt["--settle"]) : 3.0;
    const fs::path log = repo / ".agent" / "run" / (exe.stem().string() + "-" + hms() + ".log");
    std::vector<std::string> argv = {exe.string()};
    argv.insert(argv.end(), p.pos.begin() + 1, p.pos.end());
    argv.insert(argv.end(), p.after.begin(), p.after.end());
    path_with_toolchain(e, repo);
    const long pid = proc::spawn(argv, cwd, log);
    if (!pid) return fail("launch", "could not start " + exe.string());
    const std::string base = exe.filename().string();
    std::optional<screen::window> win;
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(int64_t(wait_s * 1000));
    try {
        while (std::chrono::steady_clock::now() < end) {
            if (!proc::alive(pid))
                return fail("launch", base + " (pid " + std::to_string(pid) + ") exited at once. Its output:\n" +
                                          tail_lines(read_file(log), 15));
            for (const auto & w : screen::list_windows(false))
                if (w.pid == pid && w.w > 1 && w.h > 1) { win = w; break; }
            if (win) break;
            sleep_s(0.25);
        }
    } catch (const screen::error & ex) {
        std::printf("started %s as pid %ld (output: %s); its window is not visible to llm: %s\n", exe.string().c_str(), pid,
                    log.string().c_str(), ex.what());
        return 0;
    }
    std::printf("started %s as pid %ld - detached, it keeps running after this command (output: %s)\n",
                exe.string().c_str(), pid, log.string().c_str());
    if (!win) {
        std::printf("no window within %ss (a console program, or still loading): llm win pid:%ld wait\n", fmt(wait_s).c_str(), pid);
        return 0;
    }
    std::string where;
    try {
        const auto mons = screen::monitors();
        // Off the user's main screen when there is a second one.
        const int want = p.opt.count("--monitor") ? to_int("launch", p.opt["--monitor"]) : (mons.size() > 1 ? 2 : 1);
        if (want >= 1 && want <= int(mons.size()) && want != 1) {
            const auto & m = mons[size_t(want - 1)];
            screen::move(*win, m.x + std::max(0, (m.w - win->w) / 2), m.y + std::max(0, (m.h - win->h) / 2));
            where = " on monitor " + std::to_string(want);
        }
    } catch (const screen::error &) {
    }
    std::printf("window #%llu '%s' %dx%d%s; stop it with: llm win pid:%ld close\n", (unsigned long long)win->id,
                cut(win->title, 60).c_str(), win->w, win->h, where.c_str(), pid);
    if (p.opt.count("--shot")) {
        sleep_s(settle_s);  // the first frames: a fresh swapchain is often still black
        try {
            const auto r = screen::capture_window(screen::find_window("pid:" + std::to_string(pid)), resolve_in(repo, p.opt["--shot"]));
            print_saved(r, "window '" + cut(win->title, 60) + "' (" + base + ")");
        } catch (const screen::error & ex) {
            return fail("launch", std::string("screenshot failed: ") + ex.what());
        }
    }
    return 0;
}

// ------------------------------------------------------------------------------------------------ render
int cmd_render(const std::vector<std::string> & args, const env & e) {
    parsed p;
    if (!parse("render", args, {"-d", "--dir", "--exe", "--wait", "--inspect"}, {}, p)) return 2;
    const std::string dir_arg = p.opt.count("-d") ? p.opt["-d"] : p.opt.count("--dir") ? p.opt["--dir"]
                                : p.pos.empty() ? "" : p.pos[0];
    const fs::path repo = dir_arg.empty() ? fs::current_path() : e.repo(dir_arg);
    const auto exe = built_executable(repo, p.opt.count("--exe") ? p.opt["--exe"] : "");
    if (!exe) {
        std::printf("Error: could not locate built executable in %s. Build first or pass --exe <path>.\n", repo.string().c_str());
        return 1;
    }
    const double wait_s = p.opt.count("--wait") ? to_double("render", p.opt["--wait"]) : 3.0;
    if (!std::getenv("VK_INSTANCE_LAYERS")) set_env("VK_INSTANCE_LAYERS", "VK_LAYER_KHRONOS_validation");
    path_with_toolchain(e, repo);
    const fs::path out_png = repo / ".agent" / "screenshots" / ("capture_" + std::to_string(std::time(nullptr)) + ".png");
    std::printf("Launching: %s\n", exe->string().c_str());
    std::fflush(stdout);
    std::atomic<bool> stop{false};
    proc::result res;
    std::thread runner([&] { res = proc::run({exe->string()}, exe->parent_path(), 600 * 1000, &stop, 512 * 1024); });
    sleep_s(wait_s);
    bool cap_ok = false;
    std::string cap_msg = "No visible window detected (headless or exited early).";
    std::optional<screen::shot> shot;
    try {
        const std::string name = lower(exe->filename().string());
        for (const auto & w : screen::list_windows(false)) {
            if (lower(w.process) != name || w.w <= 1 || w.h <= 1) continue;
            shot = screen::capture_window(w, out_png);
            cap_ok = true;
            std::error_code ec;
            cap_msg = "saved " + fs::absolute(shot->path, ec).string() + " (" + std::to_string(shot->w) + "x" +
                      std::to_string(shot->h) + ")" + (shot->flat ? " - one flat color: it has not drawn yet; try a longer --wait" : "");
            break;
        }
    } catch (const screen::error & ex) {
        cap_msg = std::string("capture failed: ") + ex.what();
    }
    stop = true;
    runner.join();
    static const std::regex gfx(
        R"((?:VUID-[^\s:]+|Validation Error|DXGI_ERROR_[A-Z0-9_]+|VK_ERROR_[A-Z0-9_]+|Shader compilation failed|Assertion failed))",
        std::regex::icase);
    std::vector<std::string> errors;
    std::istringstream is(res.output);
    for (std::string l; std::getline(is, l);) {
        if (std::regex_search(l, gfx)) {
            l.erase(0, l.find_first_not_of(" \t"));
            while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
            errors.push_back(l);
        }
    }
    std::printf("Capture: %s\n", cap_msg.c_str());
    if (res.stopped) std::printf("Process exit code: (still running after %ss, stopped)\n", fmt(wait_s).c_str());
    else std::printf("Process exit code: %d\n", res.exit_code);
    int rc = 0;
    if (!errors.empty()) {
        std::printf("Graphics/Validation issues (%zu):\n", errors.size());
        for (size_t i = 0; i < errors.size() && i < 25; ++i) std::printf("  - %s\n", errors[i].c_str());
        rc = 1;
    } else {
        const std::string tail = tail_lines(res.output, 15);
        if (!tail.empty()) {
            std::printf("Runtime stdout/stderr tail:\n");
            std::istringstream ts(tail);
            for (std::string l; std::getline(ts, l);) std::printf("  %s\n", l.c_str());
        }
        rc = cap_ok || res.stopped || res.exit_code == 0 || res.exit_code == 1 ? 0 : 1;
    }
    if (shot && p.opt.count("--inspect")) {
        std::printf("\nVision check of %s:", shot->path.string().c_str());
        inspect(e, shot->path, p.opt["--inspect"]);
    }
    return rc;
}

// ------------------------------------------------------------------------------------------------ perf
int cmd_perf(const std::vector<std::string> & args, const env & e) {
    parsed p;
    if (!parse("perf", args, {"-d", "--dir", "--exe"}, {}, p)) return 2;
    const std::string dir_arg = p.opt.count("-d") ? p.opt["-d"] : p.opt.count("--dir") ? p.opt["--dir"] : "";
    std::vector<std::string> extra = p.pos;
    fs::path repo = fs::current_path();
    if (!dir_arg.empty()) repo = e.repo(dir_arg);
    else if (!extra.empty() && !p.opt.count("--exe")) {
        // `llm perf REPO`: a first argument that names a folder or a known repository is the repository.
        std::error_code ec;
        if (fs::is_directory(extra[0], ec)) { repo = e.repo(extra[0]); extra.erase(extra.begin()); }
    }
    extra.insert(extra.end(), p.after.begin(), p.after.end());
    const auto exe = built_executable(repo, p.opt.count("--exe") ? p.opt["--exe"] : "");
    if (!exe) {
        std::printf("Error: could not locate executable in %s. Pass --exe <path>.\n", repo.string().c_str());
        return 1;
    }
    path_with_toolchain(e, repo);
    std::vector<std::string> argv = {exe->string()};
    argv.insert(argv.end(), extra.begin(), extra.end());
    const auto t0 = std::chrono::steady_clock::now();
    const auto res = proc::run(argv, exe->parent_path(), 60 * 1000, nullptr, 512 * 1024);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::printf("Executable: %s\n", exe->string().c_str());
    std::printf("Wall time:  %.2f ms (exit=%d%s)\n", ms, res.exit_code, res.timed_out ? ", stopped at the 60 s limit" : "");
    std::string out = res.output;
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) out.pop_back();
    if (!out.empty()) std::printf("%s\n", (e.compress ? e.compress(out, 40) : tail_lines(out, 40)).c_str());
    return res.exit_code == 0 && !res.timed_out ? 0 : 1;
}

// ------------------------------------------------------------------------------------------------ x
int cmd_x(const std::vector<std::string> & args, const env & e) {
    fs::path repo = fs::current_path();
    std::vector<std::string> cmd;
    for (size_t i = 0; i < args.size(); ++i) {
        if (cmd.empty() && (args[i] == "-d" || args[i] == "--dir") && i + 1 < args.size()) {
            repo = e.repo(args[++i]);
        } else if (cmd.empty() && args[i] == "--") {
            cmd.assign(args.begin() + long(i) + 1, args.end());
            break;
        } else {
            cmd.assign(args.begin() + long(i), args.end());
            break;
        }
    }
    if (cmd.empty()) {
        std::fputs("usage: llm x [-d REPO] -- COMMAND ...   (runs COMMAND in the repository with its toolchain on PATH)\n", stderr);
        return 2;
    }
    path_with_toolchain(e, repo);
    std::string shown;
    for (const auto & c : cmd) shown += (shown.empty() ? "" : " ") + c;
    std::fprintf(stderr, "[%s] %s\n", repo.string().c_str(), shown.c_str());
    std::fflush(stderr);
    std::vector<std::string> argv = cmd;
#if defined(_WIN32)
    // A shell built-in, a .cmd or a .bat runs through cmd.exe; a program runs as it is.
    if (lower(fs::path(cmd[0]).extension().string()) != ".exe") {
        std::string line;
        for (const auto & c : cmd)
            line += (line.empty() ? "" : " ") + (c.find_first_of(" \t\"") == std::string::npos ? c : "\"" + c + "\"");
        argv = {"cmd.exe", "/d", "/s", "/c", line};
    }
#endif
    const int rc = proc::call(argv, repo);
    if (rc == -1) return fail("x", "could not start " + cmd[0]);
    return rc;
}

}  // namespace

bool handles(const std::string & cmd) {
    return cmd == "shot" || cmd == "win" || cmd == "launch" || cmd == "render" || cmd == "perf" || cmd == "x";
}

int run(const std::string & cmd, const std::vector<std::string> & args, const env & e) {
    if (cmd == "shot") return cmd_shot(args, e);
    if (cmd == "win") return cmd_win(args);
    if (cmd == "launch") return cmd_launch(args, e);
    if (cmd == "render") return cmd_render(args, e);
    if (cmd == "perf") return cmd_perf(args, e);
    if (cmd == "x") return cmd_x(args, e);
    return 2;
}

}  // namespace llm::screen_cli
