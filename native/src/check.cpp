#include "check.h"

#include "proc.h"
#include "repomap.h"
#include "server-common.h"

#include <algorithm>
#include <cctype>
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

namespace fs = std::filesystem;

namespace llm::check {

namespace {

constexpr int STEP_TIMEOUT_MS = 60 * 60 * 1000;       // one build or test step
constexpr int CRITERION_TIMEOUT_MS = 10 * 60 * 1000;  // one contract criterion
constexpr size_t STEP_OUTPUT = 512 * 1024;

#if defined(_WIN32)
const char * const SIDE = "Windows";
const char * const NULL_OUT = "NUL";
#else
const char * const SIDE = "Linux";
const char * const NULL_OUT = "/dev/null";
#endif

std::string read_text(const fs::path & p, size_t limit = 8 * 1024 * 1024) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return {};
    std::string s(limit, '\0');
    f.read(s.data(), std::streamsize(limit));
    s.resize(size_t(f.gcount()));
    return s;
}

bool has(const fs::path & repo, const std::string & rel) {
    std::error_code ec;
    return fs::exists(repo / rel, ec);
}

std::string lower(std::string s) {
    for (auto & c : s) c = char(std::tolower((unsigned char)c));
    return s;
}

std::vector<std::string> lines_of(const std::string & s) {
    std::vector<std::string> out;
    std::stringstream ss(s);
    std::string ln;
    while (std::getline(ss, ln)) {
        if (!ln.empty() && ln.back() == '\r') ln.pop_back();
        out.push_back(ln);
    }
    return out;
}

std::string tail_lines(const std::string & s, size_t n) {
    const auto ls = lines_of(s);
    std::string out;
    for (size_t i = ls.size() > n ? ls.size() - n : 0; i < ls.size(); ++i) out += ls[i] + "\n";
    while (!out.empty() && out.back() == '\n') out.pop_back();
    return out;
}

// A shell line at the repository root: cmd on Windows (as the Python harness), bash elsewhere.
proc::result sh(const fs::path & repo, const std::string & line, int timeout_ms = STEP_TIMEOUT_MS,
               const std::atomic<bool> * stop = nullptr) {
#if defined(_WIN32)
    const std::vector<std::string> argv = {"cmd.exe", "/d", "/s", "/c", line};
#else
    const std::vector<std::string> argv = {"/bin/bash", "-c", line};
#endif
    return proc::run(argv, repo, timeout_ms, stop, STEP_OUTPUT);
}

bool passed(const proc::result & r) { return r.exit_code == 0 && !r.timed_out; }

std::string out_of(const proc::result & r) {
    std::string s = r.output;
    if (r.timed_out) s += "\n(timed out)";
    if (r.exit_code == -1 && s.empty()) s = "could not start the command";
    return s;
}

std::vector<std::string> repo_files(const fs::path & repo) { return repo::files(repo); }

struct step {
    std::string name;
    bool ok;
    std::string text;
};

// ------------------------------------------------------------------------------------------------ CMake presets
struct preset_pick {
    std::string name;
    bool tests = false;
};

std::optional<preset_pick> pick_preset(const fs::path & repo, const std::string & wanted, std::string & error) {
    std::vector<json> conf, tests;
    for (const char * fn : {"CMakePresets.json", "CMakeUserPresets.json"}) {
        const std::string text = read_text(repo / fn);
        if (text.empty()) continue;
        const json j = json::parse_no_throw(text);
        if (j.is_discarded() || !j.is_object()) continue;
        for (const char * key : {"configurePresets", "testPresets"}) {
            if (!j.contains(key) || !j.at(key).is_array()) continue;
            const json & arr = j.at(key);
            for (size_t i = 0; i < arr.size(); ++i)
                if (arr.at(i).is_object()) (std::string(key) == "testPresets" ? tests : conf).push_back(arr.at(i));
        }
    }
    std::vector<std::string> names, by_dir;
    for (const auto & c : conf) {
        if (c.contains("hidden") && c.at("hidden").is_boolean() && c.at("hidden").get<bool>()) continue;
        const std::string n = c.value("name", "");
        if (n.empty()) continue;
        names.push_back(n);
        std::string bd = c.value("binaryDir", "");
        while (!bd.empty() && bd.back() == '/') bd.pop_back();
        if (bd.size() >= 6 && bd.compare(bd.size() - 6, 6, "/build") == 0) by_dir.push_back(n);
    }
    if (names.empty()) return std::nullopt;
    preset_pick p;
    if (!wanted.empty()) {
        if (std::find(names.begin(), names.end(), wanted) == names.end()) {
            error = "preset '" + wanted + "' not found";
            return std::nullopt;
        }
        p.name = wanted;
    } else {
        for (const char * n : {"dev", "default", "debug"})
            if (std::find(names.begin(), names.end(), n) != names.end()) { p.name = n; break; }
        if (p.name.empty()) p.name = by_dir.empty() ? names.front() : by_dir.front();
    }
    for (const auto & t : tests)
        if (t.value("configurePreset", "") == p.name || t.value("name", "") == p.name) p.tests = true;
    return p;
}

// ------------------------------------------------------------------------------------------------ loose sources
const std::set<std::string> & build_files() {
    static const std::set<std::string> s = {
        "CMakeLists.txt", "meson.build", "Makefile", "makefile", "GNUmakefile", "BUILD", "BUILD.bazel", "package.xml",
        "premake5.lua", "xmake.lua", "SConstruct", "build.bat", "build.sh", "build.ps1", "Cargo.toml",
        "conanfile.txt", "conanfile.py", "vcpkg.json"};
    return s;
}

// A build file at the root or one folder down (engine/CMakeLists.txt), or a Visual Studio solution.
bool has_build_system(const fs::path & repo) {
    std::error_code ec;
    for (const auto & e : fs::directory_iterator(repo, ec)) {
        const std::string n = e.path().filename().string();
        const std::string ext = lower(e.path().extension().string());
        if (build_files().count(n) || ext == ".sln" || ext == ".vcxproj") return true;
        if (!n.empty() && n[0] != '.' && e.is_directory(ec))
            if (fs::exists(e.path() / "CMakeLists.txt", ec) || fs::exists(e.path() / "meson.build", ec)) return true;
    }
    return false;
}

// Translation units of a small project with no build system. Sources another file #includes (unity-build
// fragments) are left out, and C++20 modules or more than `limit` files mean: do not check.
std::vector<std::string> loose_sources(const fs::path & repo, size_t limit = 40) {
    if (has_build_system(repo)) return {};
    std::vector<std::string> rels;
    for (const auto & r : repo_files(repo)) {
        const std::string e = lower(fs::path(r).extension().string());
        if (e != ".c" && e != ".cc" && e != ".cpp" && e != ".cxx") continue;
        bool skip = false;
        for (const char * d : {".scratch/", "build/", "third_party/", "external/", "vendor/"})
            if (r.rfind(d, 0) == 0) skip = true;
        if (!skip) rels.push_back(r);
    }
    if (rels.empty() || rels.size() > limit) return {};
    static const std::regex module_re(R"(^\s*(?:export\s+)?(?:module|import)\s+[\w.:<"])", std::regex::multiline);
    static const std::regex include_re(R"re(#\s*include\s*"([^"]+)")re");
    std::set<std::string> included;
    for (const auto & r : rels) {
        const std::string text = read_text(repo / r, 400000);
        if (std::regex_search(text, module_re)) return {};
        for (std::sregex_iterator it(text.begin(), text.end(), include_re), end; it != end; ++it)
            included.insert(fs::path((*it)[1].str()).filename().string());
    }
    std::vector<std::string> out;
    for (const auto & r : rels)
        if (!included.count(fs::path(r).filename().string())) out.push_back(r);
    return out;
}

// Every error is a missing <system> header (vulkan/vulkan.h without the include paths a build system gives).
bool only_missing_system_includes(const std::string & out) {
    static const std::regex missing(R"(fatal error: (?:'([^']+)' file not found|([^:\s]+): No such file or directory))");
    bool any = false;
    for (const auto & ln : lines_of(out)) {
        if (ln.find("error") == std::string::npos || ln.find(": ") == std::string::npos) continue;
        any = true;
        if (!std::regex_search(ln, missing)) return false;
    }
    return any && out.find("#include \"") == std::string::npos;  // a missing "local.h" is a real error
}

std::vector<step> compile_check(const fs::path & repo, const std::vector<std::string> & files) {
    std::vector<step> steps;
    fs::path cxx = proc::which("g++");
    std::string cc = "gcc";
    if (cxx.empty()) { cxx = proc::which("clang++"); cc = "clang"; }
    if (cxx.empty()) return {{"compile check", true, "no build system and no g++/clang++ found - nothing checked"}};
    for (const bool is_c : {false, true}) {
        std::vector<std::string> group;
        for (const auto & f : files)
            if ((lower(fs::path(f).extension().string()) == ".c") == is_c) group.push_back(f);
        if (group.empty()) continue;
        const std::string comp = is_c ? cc : cxx.stem().string();
        std::vector<std::string> argv = {is_c ? cc : cxx.string(), is_c ? "-std=c17" : "-std=c++20", "-Wall",
                                         "-Wextra", "-fsyntax-only", "-I", "."};
        argv.insert(argv.end(), group.begin(), group.end());
        const auto r = proc::run(argv, repo, 15 * 60 * 1000, nullptr, STEP_OUTPUT);
        const std::string label = "compile check (" + std::to_string(group.size()) + " file" +
                                  (group.size() == 1 ? "" : "s") + ", " + comp + " -fsyntax-only)";
        if (!passed(r) && only_missing_system_includes(r.output)) {
            steps.push_back({label, true, "not checked: system headers need include paths a build system would "
                                          "provide\n" + r.output});
            continue;
        }
        steps.push_back({label, passed(r), out_of(r)});
    }
    return steps;
}

// ------------------------------------------------------------------------------------------------ shaders
step shader_check(const fs::path & repo) {
    static const std::set<std::string> exts = {".vert", ".frag", ".comp", ".geom", ".tesc", ".tese", ".glsl",
                                               ".hlsl", ".slang", ".rgen", ".rmiss", ".rchit", ".rahit", ".rint",
                                               ".rcall", ".mesh", ".task"};
    std::vector<std::string> shaders, include_dirs;
    for (const auto & r : repo_files(repo)) {
        if (exts.count(lower(fs::path(r).extension().string()))) shaders.push_back(r);
    }
    if (shaders.empty()) return {"shaders", true, "no shader sources"};
    // .glsl / .hlsl are include snippets here: they compile as part of the stages that include them.
    std::vector<std::string> stages;
    for (const auto & s : shaders) {
        const std::string e = lower(fs::path(s).extension().string());
        if (e != ".glsl" && e != ".hlsl" && stages.size() < 300) stages.push_back(s);
    }
    if (stages.empty()) return {"shaders", true, "only shader include files (no stages to compile)"};
    std::set<std::string> incs;
    for (const auto & s : shaders) {
        const std::string d = fs::path(s).parent_path().generic_string();
        if (d.rfind("build", 0) != 0 && lower(d).find("shader") != std::string::npos &&
            fs::path(d).filename() == "include")
            incs.insert(d);
    }
    const fs::path glslc = proc::which("glslc"), glslang = proc::which("glslangValidator"),
                   slangc = proc::which("slangc");
    if (glslc.empty() && glslang.empty()) return {"shaders", true, "no shader compiler found (install shaderc or glslang)"};
    const std::string tool = glslc.empty() ? "glslangValidator" : "glslc";
    int failed = 0, n = 0;
    std::string report;
    for (const auto & s : stages) {
        const fs::path d = fs::path(s).parent_path();
        std::vector<std::string> argv;
        if (lower(fs::path(s).extension().string()) == ".slang") {
            if (slangc.empty()) continue;
            argv = {slangc.string(), s, "-o", NULL_OUT};
        } else if (!glslc.empty()) {
            argv = {glslc.string(), "--target-env=vulkan1.3", "-I", d.empty() ? "." : d.generic_string(), "-I",
                    d.parent_path().empty() ? "." : d.parent_path().generic_string()};
            for (const auto & i : incs) { argv.push_back("-I"); argv.push_back(i); }
            argv.insert(argv.end(), {"-o", NULL_OUT, s});
        } else {
            argv = {glslang.string(), "-V", "--target-env", "vulkan1.3", "-I" + (d.empty() ? "." : d.generic_string()),
                    "-I" + (d.parent_path().empty() ? "." : d.parent_path().generic_string()), "-o", NULL_OUT, s};
        }
        ++n;
        const auto r = proc::run(argv, repo, 120000, nullptr, 64 * 1024);
        if (!passed(r)) {
            ++failed;
            report += "== " + s + "\n" + tail_lines(out_of(r), 12) + "\n";
        }
    }
    report += "compiled " + std::to_string(n) + " shader stage(s) with " + tool + ", " + std::to_string(failed) + " failed";
    return {"shaders", failed == 0, report};
}

// ------------------------------------------------------------------------------------------------ toolchain
void use_toolchain(const fs::path & repo) {
#if defined(_WIN32)
    const auto dirs = toolchain_dirs(repo);
    if (dirs.empty()) return;
    std::string path;
    for (const auto & d : dirs) path += d.string() + ";";
    const char * old = std::getenv("PATH");
    path += old ? old : "";
    _putenv_s("PATH", path.c_str());
#else
    (void)repo;
#endif
}

void stamp(const fs::path & repo, bool ok) {
    if (!ok) return;
    std::error_code ec;
    fs::create_directories(repo / ".scratch", ec);
    std::ofstream f(repo / ".scratch" / ".last_verify_ok", std::ios::binary);
    const std::time_t t = std::time(nullptr);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S", std::localtime(&t));
    f << buf;
}

size_t utf8_length(const std::string & s) {
    size_t n = 0;
    for (unsigned char c : s) n += (c & 0xC0) != 0x80;
    return n;
}

}  // namespace

// ------------------------------------------------------------------------------------------------ public
std::string compress_output(const std::string & text, size_t max_lines) {
    if (text.find_first_not_of(" \t\r\n") == std::string::npos) return "(no output)";
    static const std::regex progress(R"(^(\[\d+/\d+\]\s+Building\s+|Consolidate compiler generated|-- Up-to-date:|-- Installing:))");
    static const std::regex vuid_re(R"((VUID-[^\s\]:]+))");
    static const std::regex template_noise(R"(^(in instantiation of|required from|\[with\s))");
    std::vector<std::string> kept;
    std::map<std::string, size_t> vuid_count;
    std::map<std::string, std::string> vuid_sample;
    std::vector<std::string> vuid_order;
    size_t skipped = 0;
    for (const auto & ln : lines_of(text)) {
        const size_t a = ln.find_first_not_of(" \t");
        if (a == std::string::npos) continue;
        const std::string s = ln.substr(a);
        if (std::regex_search(s, progress)) { ++skipped; continue; }
        std::smatch m;
        if (std::regex_search(s, m, vuid_re)) {
            const std::string id = m[1].str();
            if (!vuid_count[id]++) { vuid_order.push_back(id); vuid_sample[id] = s.substr(0, 180); }
            continue;
        }
        if (std::regex_search(s, template_noise)) continue;
        kept.push_back(ln);
    }
    std::vector<std::string> summary;
    if (skipped) summary.push_back("[compressed: hid " + std::to_string(skipped) + " routine build progress lines]");
    if (!vuid_count.empty()) {
        size_t total = 0;
        for (const auto & kv : vuid_count) total += kv.second;
        summary.push_back("[Vulkan Validation Summary: " + std::to_string(total) + " total hits across " +
                          std::to_string(vuid_count.size()) + " unique VUID(s)]");
        std::stable_sort(vuid_order.begin(), vuid_order.end(),
                         [&](const std::string & x, const std::string & y) { return vuid_count[x] > vuid_count[y]; });
        for (size_t i = 0; i < vuid_order.size() && i < 12; ++i)
            summary.push_back("  [x" + std::to_string(vuid_count[vuid_order[i]]) + "] " + vuid_sample[vuid_order[i]]);
    }
    if (kept.size() > max_lines) {
        summary.push_back("[... truncated " + std::to_string(kept.size() - max_lines) + " earlier log lines ...]");
        kept.erase(kept.begin(), kept.end() - long(max_lines));
    }
    std::string out;
    for (const auto & s : summary) out += s + "\n";
    for (const auto & s : kept) out += s + "\n";
    while (!out.empty() && out.back() == '\n') out.pop_back();
    return out;
}

std::vector<fs::path> toolchain_dirs(const fs::path & repo) {
#if defined(_WIN32)
    const std::vector<std::string> roots = {"C:\\msys64", "C:\\msys2"};
    std::vector<fs::path> found;
    auto add = [&](const fs::path & d) {
        if (std::find(found.begin(), found.end(), d) == found.end()) found.push_back(d);
    };
    static const std::regex tool_re(R"(^CMAKE_(?:C_COMPILER|CXX_COMPILER|MAKE_PROGRAM):[A-Z]+=(.+)$)", std::regex::multiline);
    std::error_code ec;
    for (const auto & e : fs::directory_iterator(repo, ec)) {
        const std::string n = lower(e.path().filename().string());
        if (!e.is_directory(ec) || (n.rfind("build", 0) != 0 && n.rfind("out", 0) != 0)) continue;
        const std::string cache = read_text(e.path() / "CMakeCache.txt", 4 * 1024 * 1024);
        for (std::sregex_iterator it(cache.begin(), cache.end(), tool_re), end; it != end; ++it) {
            std::string v = (*it)[1].str();
            while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();
            const fs::path d = fs::path(v).make_preferred().parent_path();
            if (!d.is_absolute() || !fs::is_directory(d, ec)) continue;
            for (const auto & r : roots)
                if (lower(d.string()).rfind(lower(r) + "\\", 0) == 0) add(d);
        }
    }
    if (found.empty() && read_text(repo / "CMakePresets.json").find("\"clang") != std::string::npos &&
        proc::which("clang").empty()) {
        for (const auto & r : roots) {
            for (const char * env : {"clang64", "ucrt64", "mingw64"}) {
                const fs::path d = fs::path(r) / env / "bin";
                if (fs::is_regular_file(d / "clang.exe", ec)) { add(d); break; }
            }
            if (!found.empty()) break;
        }
    }
    // MSYS2's own tools (git with https, sh) come right after the toolchain, as in a CLANG64 shell.
    for (const auto & d : std::vector<fs::path>(found))
        for (const auto & r : roots)
            if (lower(d.string()).rfind(lower(r) + "\\", 0) == 0 && fs::is_directory(fs::path(r) / "usr" / "bin", ec))
                add(fs::path(r) / "usr" / "bin");
    return found;
#else
    (void)repo;
    return {};
#endif
}

std::string unescape(const std::string & s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '\\' || i + 1 >= s.size()) { out += s[i]; continue; }
        const char c = s[++i];
        if (c == 'n') out += '\n';
        else if (c == 't') out += '\t';
        else if (c == 'r') out += '\r';
        else if (c == 'e') out += '\x1b';
        else if (c == '\\') out += '\\';
        else if (c == 'x' && i + 2 < s.size() && std::isxdigit((unsigned char)s[i + 1]) &&
                 std::isxdigit((unsigned char)s[i + 2])) {
            out += char(std::stoi(s.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            out += '\\';
            out += c;
        }
    }
    return out;
}

int verify(const fs::path & repo, const std::string & preset) {
    use_toolchain(repo);
    std::vector<step> steps;
    std::error_code ec;
    bool colcon = false;
    if (has(repo, "src") && !has(repo, "CMakeLists.txt"))
        for (const auto & e : fs::directory_iterator(repo / "src", ec))
            if (fs::is_regular_file(e.path() / "package.xml", ec)) colcon = true;

    std::string preset_error;
    const auto pick = has(repo, "CMakeLists.txt") ? pick_preset(repo, preset, preset_error) : std::nullopt;
    if (!preset_error.empty()) {
        steps.push_back({"cmake preset", false, preset_error});
    } else if (colcon) {
#if defined(_WIN32)
        steps.push_back({"colcon", false, "ROS/colcon workspace on Windows - build it on Linux"});
#else
        const auto r = sh(repo, "source /opt/ros/*/setup.bash 2>/dev/null; colcon build --event-handlers "
                                "console_cohesion+ && colcon test && colcon test-result --verbose");
        steps.push_back({"colcon build+test", passed(r), out_of(r)});
#endif
    } else if (pick) {
        const auto r = sh(repo, "cmake --preset " + pick->name);
        if (!passed(r)) {
            steps.push_back({"cmake --preset " + pick->name, false, out_of(r)});
        } else {
            const auto b = sh(repo, "cmake --build --preset " + pick->name + " --parallel");
            steps.push_back({"build (preset " + pick->name + ")", passed(b), out_of(b)});
            if (passed(b) && pick->tests) {
                const auto t = sh(repo, "ctest --preset " + pick->name);
                steps.push_back({"ctest (preset " + pick->name + ")", passed(t), out_of(t)});
            }
        }
    } else if (has(repo, "CMakeLists.txt")) {
        const bool configured = has(repo, "build/CMakeCache.txt");
        proc::result r;
        if (!configured) {
            std::string cfg = "cmake -S . -B build -DCMAKE_EXPORT_COMPILE_COMMANDS=ON";
#if !defined(_WIN32)
            if (!proc::which("ninja").empty()) cfg += " -G Ninja";
#endif
            r = sh(repo, cfg);
        } else {
            r.exit_code = 0;
        }
        if (!passed(r)) {
            steps.push_back({"cmake configure", false, out_of(r)});
        } else {
            const auto b = sh(repo, "cmake --build build --parallel");
            steps.push_back({"build", passed(b), out_of(b)});
            if (passed(b) && has(repo, "build/CTestTestfile.cmake")) {
                const auto t = sh(repo, "ctest --test-dir build --output-on-failure");
                steps.push_back({"ctest", passed(t), out_of(t)});
            }
        }
    } else if (has(repo, "pyproject.toml") || has(repo, "pytest.ini") || has(repo, "tests")) {
#if defined(_WIN32)
        const std::string py = "python";
#else
        const std::string py = "python3";
#endif
        auto r = sh(repo, py + " -m pytest -q");
        std::string name = "pytest";
        if (!passed(r) && r.output.find("No module named pytest") != std::string::npos) {
            // No pytest here: unittest still runs unittest-style tests.
            r = sh(repo, py + " -m unittest discover -s " + (has(repo, "tests") ? "tests" : ".") + " -t .");
            name = "unittest";
            if (r.output.find("Ran 0 tests") != std::string::npos) r.exit_code = 5;
        }
        if (r.exit_code != 5) steps.push_back({name, passed(r), out_of(r)});  // 5 = no tests collected
    } else {
        const auto loose = loose_sources(repo);
        if (loose.empty()) {
            steps.push_back({"build", true, "no CMakeLists.txt / colcon workspace / python tests found - nothing to build"});
        } else {
            for (auto & s : compile_check(repo, loose)) steps.push_back(std::move(s));
        }
    }
    steps.push_back(shader_check(repo));

    bool ok = true;
    for (size_t i = 0; i < steps.size(); ++i) {
        const auto & s = steps[i];
        ok = ok && s.ok;
        std::printf("[%zu/%zu %s (%s)] %s\n", i + 1, steps.size(), s.name.c_str(), SIDE, s.ok ? "OK" : "FAILED");
        if (!s.text.empty() && (!s.ok || s.text.size() < 600))
            std::printf("%s\n", compress_output(s.text, s.ok ? 12 : 50).c_str());
    }
    std::printf("\nVERIFY SUMMARY: %s\n", ok ? "PASS" : "FAIL");
    std::fflush(stdout);
    stamp(repo, ok);
    return ok ? 0 : 1;
}

int shaders(const fs::path & repo) {
    use_toolchain(repo);
    const step s = shader_check(repo);
    std::printf("%s\n", s.text.c_str());
    return s.ok ? 0 : 1;
}

int probe(const fs::path & repo, const std::string & exe, const std::string & script, int timeout_s) {
    use_toolchain(repo);
    fs::path target = fs::path(exe).is_absolute() ? fs::path(exe) : repo / exe;
    std::error_code ec;
#if defined(_WIN32)
    if (!fs::is_regular_file(target, ec) && fs::is_regular_file(target.string() + ".exe", ec)) target += ".exe";
#endif
    if (!fs::is_regular_file(target, ec)) {
        std::fprintf(stderr, "llm probe: no program %s\n", target.string().c_str());
        return 2;
    }
    const std::string input = unescape(script);
    const auto r = proc::run({target.string()}, target.parent_path(), timeout_s * 1000, nullptr, 256 * 1024, &input);
    if (r.timed_out) {
        std::printf("TIMEOUT after %ds (program did not exit on the scripted input)\n%s\n", timeout_s,
                    r.output.substr(r.output.size() > 3000 ? r.output.size() - 3000 : 0).c_str());
        return 1;
    }
    std::printf("exit=%d (%s)\n", r.exit_code, r.exit_code == 0 ? "ok" : "error");
    std::printf("%s\n", r.output.substr(r.output.size() > 6000 ? r.output.size() - 6000 : 0).c_str());
    std::set<size_t> widths;
    for (const auto & ln : lines_of(r.output)) {
        const size_t a = ln.find_first_not_of(" \t");
        if (a == std::string::npos) continue;
        const std::string s = ln.substr(a);
        for (const char * box : {"\xE2\x95\x91", "\xE2\x94\x82", "|", "+", "\xE2\x95\x94", "\xE2\x94\x8C"})  // ║ │ | + ╔ ┌
            if (s.rfind(box, 0) == 0) { widths.insert(utf8_length(ln)); break; }
    }
    if (widths.size() > 1) {
        std::printf("\n[layout] box lines have %zu different widths:", widths.size());
        size_t k = 0;
        for (size_t w : widths) if (k++ < 12) std::printf(" %zu", w);
        std::printf("\n");
    }
    return r.exit_code == 0 ? 0 : 1;
}

command_result run_command(const fs::path & repo, const std::string & command, int timeout_s,
                           const std::atomic<bool> * stop, size_t tail_lines_n) {
    command_result res;
    if (stop && *stop) {
        res.stopped = true;
        res.tail = "not run: stopped";
        return res;
    }
    if (command.find_first_not_of(" \t") == std::string::npos) {
        res.tail = "no command";
        return res;
    }
    use_toolchain(repo);
    const auto p = proc::run(proc::shell_argv(command), repo, timeout_s * 1000, stop, STEP_OUTPUT);
    res.exit_code = p.exit_code;
    res.timed_out = p.timed_out;
    res.stopped = stop && *stop;
    res.tail = tail_lines(out_of(p), tail_lines_n);
    return res;
}

contract_run run_contract(const fs::path & repo, const std::atomic<bool> * stop,
                          const std::function<void(const criterion &)> & on_done) {
    contract_run out;
    const fs::path path = repo / ".llm-contract.json";
    const std::string text = read_text(path);
    if (text.empty()) {
        out.error = "No `.llm-contract.json` found in this repository yet.";
        return out;
    }
    json c = json::parse_no_throw(text);
    if (c.is_discarded() || !c.is_object() || !c.contains("criteria") || !c.at("criteria").is_array()) {
        out.error = path.string() + " is not a contract (an object with a \"criteria\" array)";
        return out;
    }
    out.present = true;
    out.goal = c.value("goal", "(unspecified)");
    use_toolchain(repo);
    json & crits = c["criteria"];
    for (size_t i = 0; i < crits.size(); ++i) {
        json & k = crits[i];
        if (!k.is_object()) continue;
        criterion r;
        r.id = k.value("id", "?");
        r.description = k.value("description", "");
        r.command = k.value("verify_cmd", "");
        r.claimed = k.contains("passed") && k.at("passed").is_boolean() && k.at("passed").get<bool>();
        r.tail = "no verify_cmd";
        if (stop && *stop) {
            r.tail = "not run: stopped";
        } else if (r.command.find_first_not_of(" \t") != std::string::npos) {
            // The worker wrote and tried the command in its own shell (Git Bash on Windows), so it runs there too.
            const auto p = proc::run(proc::shell_argv(r.command), repo, CRITERION_TIMEOUT_MS, stop, STEP_OUTPUT);
            r.passed = passed(p);
            r.tail = tail_lines(out_of(p), 12);
        }
        k["passed"] = r.passed;
        k["checked_by"] = "harness";
        if (on_done) on_done(r);
        out.criteria.push_back(std::move(r));
    }
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f << c.dump(1) << "\n";
    return out;
}

int contract(const fs::path & repo, bool run) {
    const fs::path path = repo / ".llm-contract.json";
    const std::string text = read_text(path);
    if (text.empty()) {
        std::printf("No `.llm-contract.json` found in this repository yet.\n");
        return 2;
    }
    const json c = json::parse_no_throw(text);
    if (c.is_discarded() || !c.is_object() || !c.contains("criteria") || !c.at("criteria").is_array()) {
        std::fprintf(stderr, "llm contract: %s is not a contract (an object with a \"criteria\" array)\n",
                     path.string().c_str());
        return 2;
    }
    std::printf("Contract goal: %s\n", c.value("goal", "(unspecified)").c_str());
    if (!run) {
        for (const json & k : c.at("criteria")) {
            if (!k.is_object()) continue;
            const bool p = k.contains("passed") && k.at("passed").is_boolean() && k.at("passed").get<bool>();
            const bool by_us = k.value("checked_by", "") == "harness";
            std::printf("  [%s] %s: %s%s\n", p ? "PASS" : "PENDING", k.value("id", "?").c_str(),
                        k.value("description", "").c_str(), p && !by_us ? " (marked by the worker, not checked)" : "");
        }
        return 0;
    }
    std::fflush(stdout);
    const contract_run res = run_contract(repo, nullptr, [&](const criterion & r) {
        std::printf("  [%s] %s: %s\n", r.passed ? "PASS" : "FAIL", r.id.c_str(), r.description.c_str());
        if (!r.passed) {
            std::printf("      command: %s\n", r.command.empty() ? "(none)" : r.command.c_str());
            for (const auto & ln : lines_of(r.tail.empty() ? "(no output)" : r.tail)) std::printf("      %s\n", ln.c_str());
        }
        std::fflush(stdout);
    });
    if (!res.present) {
        std::fprintf(stderr, "llm contract: %s\n", res.error.c_str());
        return 2;
    }
    size_t n = res.criteria.size(), failed = 0, claimed = 0;
    for (const auto & r : res.criteria)
        if (!r.passed) {
            ++failed;
            claimed += r.claimed;
        }
    if (!failed) {
        std::printf("Contract: all %zu criteria pass (run by llm)\n", n);
        return 0;
    }
    std::printf("Contract: %zu of %zu criteria fail when llm runs them", failed, n);
    if (claimed) std::printf(" (%zu were marked passed by the worker)", claimed);
    std::printf("\n");
    return 1;
}

}  // namespace llm::check
