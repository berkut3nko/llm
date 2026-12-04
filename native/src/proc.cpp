#include "proc.h"

#include <cctype>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <sstream>
#include <thread>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace llm::proc {

namespace {

// Keeps the first and the last part of a long output.
class capped_buffer {
public:
    explicit capped_buffer(size_t cap) : cap_(cap) {}
    void append(const char * p, size_t n) {
        total_ += n;
        if (head_.size() < cap_ / 2) {
            const size_t take = std::min(n, cap_ / 2 - head_.size());
            head_.append(p, take);
            p += take;
            n -= take;
        }
        if (n) {
            tail_.append(p, n);
            if (tail_.size() > cap_ / 2) tail_.erase(0, tail_.size() - cap_ / 2);
        }
    }
    std::string str() const {
        if (total_ <= head_.size() + tail_.size()) return head_ + tail_;
        std::ostringstream os;
        os << head_ << "\n[... " << (total_ - head_.size() - tail_.size()) << " bytes of output left out ...]\n"
           << tail_;
        return os.str();
    }

private:
    size_t cap_;
    size_t total_ = 0;
    std::string head_, tail_;
};

}  // namespace

fs::path which(const std::string & name) {
    const char * path = std::getenv("PATH");
    if (!path) return {};
#if defined(_WIN32)
    const char sep = ';';
    const std::vector<std::string> exts = {"", ".exe", ".cmd", ".bat"};
#else
    const char sep = ':';
    const std::vector<std::string> exts = {""};
#endif
    std::stringstream ss(path);
    std::string dir;
    while (std::getline(ss, dir, sep)) {
        if (dir.empty()) continue;
        for (const auto & e : exts) {
            std::error_code ec;
            const fs::path p = fs::path(dir) / (name + e);
            if (fs::is_regular_file(p, ec)) return p;
        }
    }
    return {};
}

std::vector<std::string> shell_argv(const std::string & command) {
#if defined(_WIN32)
    for (const char * p : {"C:\\Program Files\\Git\\bin\\bash.exe", "C:\\Program Files\\Git\\usr\\bin\\bash.exe"}) {
        std::error_code ec;
        if (fs::is_regular_file(p, ec)) return {p, "-c", command};
    }
    return {"cmd.exe", "/d", "/s", "/c", command};
#else
    return {"/bin/bash", "-c", command};
#endif
}

#if defined(_WIN32)

static std::wstring widen(const std::string & s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), w.data(), n);
    return w;
}

static std::wstring quote_arg(const std::wstring & a) {
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring out = L"\"";
    size_t bs = 0;
    for (wchar_t ch : a) {
        if (ch == L'\\') { ++bs; continue; }
        if (ch == L'"') { out.append(bs * 2 + 1, L'\\'); out += ch; bs = 0; continue; }
        out.append(bs, L'\\');
        bs = 0;
        out += ch;
    }
    out.append(bs * 2, L'\\');
    return out + L"\"";
}

result run(const std::vector<std::string> & argv, const fs::path & cwd, int timeout_ms,
           const std::atomic<bool> * stop, size_t max_output, const std::string * input, const output_fn & on_output,
           bool low_priority) {
    result r;
    if (argv.empty()) return r;
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return r;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    HANDLE in_rd = nullptr, in_wr = nullptr;
    if (input) {
        if (CreatePipe(&in_rd, &in_wr, &sa, 0)) SetHandleInformation(in_wr, HANDLE_FLAG_INHERIT, 0);
        else in_rd = in_wr = nullptr;
    }

    std::wstring line;
    // cmd.exe parses its own command line, so it gets the command text as it is.
    const bool is_cmd = argv.size() >= 5 && argv[0] == "cmd.exe";
    for (size_t i = 0; i < argv.size(); ++i) {
        const std::wstring w = widen(argv[i]);
        line += (line.empty() ? L"" : L" ") + ((is_cmd && i == argv.size() - 1) ? w : quote_arg(w));
    }
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in_rd ? in_rd : nul;
    si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = wr;
    // Only the child's own standard handles are inherited. With plain inheritance a program that another thread
    // started at the same moment also got this pipe's write end, and the reader below waited for that program too.
    std::vector<HANDLE> inherit = {wr};
    if (si.StartupInfo.hStdInput && si.StartupInfo.hStdInput != INVALID_HANDLE_VALUE)
        inherit.push_back(si.StartupInfo.hStdInput);
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<char> attr_buf(attr_size);
    auto * attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    const bool listed = InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) &&
                        UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit.data(),
                                                  inherit.size() * sizeof(HANDLE), nullptr, nullptr);
    if (listed) si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi{};
    // A job object, so a timeout also ends the programs the command started.
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim{};
    lim.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (job) SetInformationJobObject(job, JobObjectExtendedLimitInformation, &lim, sizeof lim);
    const std::wstring wcwd = cwd.wstring();
    const BOOL ok = CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW | CREATE_SUSPENDED | (listed ? EXTENDED_STARTUPINFO_PRESENT : 0) |
                                       (low_priority ? BELOW_NORMAL_PRIORITY_CLASS : 0),
                                   nullptr, wcwd.empty() ? nullptr : wcwd.c_str(), &si.StartupInfo, &pi);
    if (listed) DeleteProcThreadAttributeList(attrs);
    CloseHandle(wr);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (in_rd) CloseHandle(in_rd);  // the child has its own copy; ours would keep the pipe open after it exits
    if (!ok) {
        CloseHandle(rd);
        if (in_wr) CloseHandle(in_wr);
        if (job) CloseHandle(job);
        r.output = "could not start " + argv[0];
        return r;
    }
    if (job) AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    // The input goes in from its own thread: a program that reads slowly (or never) must not block the timeout.
    std::thread writer;
    if (in_wr) {
        writer = std::thread([in_wr, input] {
            const char * p = input->data();
            size_t left = input->size();
            while (left) {
                DWORD done = 0;
                if (!WriteFile(in_wr, p, DWORD(std::min<size_t>(left, 65536)), &done, nullptr) || !done) break;
                p += done;
                left -= done;
            }
            CloseHandle(in_wr);  // end of file for the program
        });
    }

    capped_buffer buf(max_output);
    std::mutex mu;
    std::atomic<bool> ended{false};
    // The reader does not block in ReadFile: a program that the command started outside its job (or that inherited
    // the pipe some other way) can hold the write end open for hours, and a blocked ReadFile then ignored both the
    // timeout and the stop flag. After the command has ended, output is taken until the pipe is quiet for a moment.
    std::thread reader([&] {
        constexpr auto GRACE = std::chrono::seconds(2);
        char tmp[8192];
        std::chrono::steady_clock::time_point quiet_since{};
        bool quiet = false;
        for (;;) {
            DWORD avail = 0;
            if (!PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr)) break;  // every write end closed: the end
            if (avail == 0) {
                if (ended.load()) {
                    const auto now = std::chrono::steady_clock::now();
                    if (!quiet) { quiet = true; quiet_since = now; }
                    else if (now - quiet_since >= GRACE) break;
                }
                Sleep(10);
                continue;
            }
            quiet = false;
            DWORD n = 0;
            if (!ReadFile(rd, tmp, std::min<DWORD>(avail, DWORD(sizeof tmp)), &n, nullptr) || n == 0) break;
            if (on_output) on_output(tmp, n);
            std::lock_guard<std::mutex> lk(mu);
            buf.append(tmp, n);
        }
    });
    const auto t_end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        if (WaitForSingleObject(pi.hProcess, 100) == WAIT_OBJECT_0) break;
        if (stop && stop->load()) { r.stopped = true; break; }
        if (std::chrono::steady_clock::now() >= t_end) { r.timed_out = true; break; }
    }
    if (r.stopped || r.timed_out) {
        if (job) TerminateJobObject(job, 1);
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
    }
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    r.exit_code = int(code);
    CloseHandle(pi.hProcess);
    if (job) CloseHandle(job);  // ends anything the command left running
    ended = true;
    reader.join();
    if (writer.joinable()) writer.join();  // the program has ended, so a blocked write has failed by now
    CloseHandle(rd);
    r.output = buf.str();
    return r;
}

static std::wstring command_line(const std::vector<std::string> & argv) {
    std::wstring line;
    for (const auto & a : argv) line += (line.empty() ? L"" : L" ") + quote_arg(widen(a));
    return line;
}

long spawn(const std::vector<std::string> & argv, const fs::path & cwd, const fs::path & log) {
    if (argv.empty()) return 0;
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    std::error_code ec;
    fs::create_directories(log.parent_path(), ec);
    HANDLE out = CreateFileW(log.wstring().c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) return 0;
    // Only the log handle is inherited. Inheriting everything handed the program the caller's stdout pipe, so
    // whatever read the caller's output (a shell pipe, an agent) waited for an end of file that never came.
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<char> attr_buf(attr_size);
    auto * attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    HANDLE inherit[1] = {out};
    if (!InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) ||
        !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof inherit, nullptr, nullptr)) {
        CloseHandle(out);
        return 0;
    }
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = nullptr;
    si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = out;
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi{};
    std::wstring line = command_line(argv);
    const std::wstring wcwd = cwd.wstring();
    // Breaking away from the caller's job keeps the program alive when a terminal or an agent session that started
    // it closes; some jobs forbid it, so retry without.
    DWORD flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB |
                  EXTENDED_STARTUPINFO_PRESENT;
    BOOL ok = CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE, flags, nullptr,
                             wcwd.empty() ? nullptr : wcwd.c_str(), &si.StartupInfo, &pi);
    if (!ok) {
        flags &= ~DWORD(CREATE_BREAKAWAY_FROM_JOB);
        ok = CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE, flags, nullptr,
                            wcwd.empty() ? nullptr : wcwd.c_str(), &si.StartupInfo, &pi);
    }
    DeleteProcThreadAttributeList(attrs);
    CloseHandle(out);
    if (!ok) return 0;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return long(pi.dwProcessId);
}

bool alive(long pid) {
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, DWORD(pid));
    if (!p) return false;
    const bool running = WaitForSingleObject(p, 0) == WAIT_TIMEOUT;
    CloseHandle(p);
    return running;
}

long self_pid() { return long(GetCurrentProcessId()); }

std::string exe_name(long pid) {
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(pid));
    if (!p) return "";
    wchar_t buf[MAX_PATH * 2];
    DWORD n = DWORD(sizeof buf / sizeof buf[0]);
    const bool ok = QueryFullProcessImageNameW(p, 0, buf, &n) != 0;
    CloseHandle(p);
    if (!ok) return "";
    std::string name = fs::path(std::wstring(buf, n)).filename().string();
    for (auto & c : name) c = char(std::tolower((unsigned char)c));
    return name;
}

int call(const std::vector<std::string> & argv, const fs::path & cwd) {
    if (argv.empty()) return -1;
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi{};
    // cmd.exe parses its own command line, so it gets the command text as it is.
    const bool is_cmd = argv.size() >= 5 && argv[0] == "cmd.exe";
    std::wstring line;
    for (size_t i = 0; i < argv.size(); ++i) {
        const std::wstring w = widen(argv[i]);
        line += (line.empty() ? L"" : L" ") + ((is_cmd && i == argv.size() - 1) ? w : quote_arg(w));
    }
    const std::wstring wcwd = cwd.wstring();
    const BOOL ok = CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE, 0, nullptr,
                                   wcwd.empty() ? nullptr : wcwd.c_str(), &si, &pi);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) return -1;
    CloseHandle(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    return int(code);
}

#else

result run(const std::vector<std::string> & argv, const fs::path & cwd, int timeout_ms,
           const std::atomic<bool> * stop, size_t max_output, const std::string * input, const output_fn & on_output,
           bool low_priority) {
    result r;
    if (argv.empty()) return r;
    int fds[2];
    if (pipe(fds) != 0) return r;
    int in[2] = {-1, -1};
    if (input && pipe(in) != 0) in[0] = in[1] = -1;
    const pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        if (in[0] >= 0) { close(in[0]); close(in[1]); }
        return r;
    }
    if (pid == 0) {
        setpgid(0, 0);  // own process group, so a timeout ends the whole command
        if (low_priority && nice(10) == -1) {
            // a failed nice only leaves the program at normal priority
        }
        if (in[0] >= 0) {
            dup2(in[0], 0);
            close(in[0]);
            close(in[1]);
        } else {
            const int nul = open("/dev/null", O_RDONLY);
            if (nul >= 0) dup2(nul, 0);
        }
        dup2(fds[1], 1);
        dup2(fds[1], 2);
        close(fds[0]);
        close(fds[1]);
        if (!cwd.empty() && chdir(cwd.c_str()) != 0) _exit(127);
        std::vector<char *> a;
        for (const auto & s : argv) a.push_back(const_cast<char *>(s.c_str()));
        a.push_back(nullptr);
        execvp(a[0], a.data());
        _exit(127);
    }
    close(fds[1]);
    std::thread writer;
    if (in[0] >= 0) {
        close(in[0]);
        std::signal(SIGPIPE, SIG_IGN);  // a program that exits before reading all input must not end us
        writer = std::thread([fd = in[1], input] {
            const char * p = input->data();
            size_t left = input->size();
            while (left) {
                const ssize_t n = write(fd, p, left);
                if (n <= 0) break;
                p += n;
                left -= size_t(n);
            }
            close(fd);  // end of file for the program
        });
    }
    capped_buffer buf(max_output);
    const auto t_end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    bool open_pipe = true;
    while (open_pipe) {
        pollfd p{fds[0], POLLIN, 0};
        const int pr = poll(&p, 1, 100);
        if (pr > 0) {
            char tmp[8192];
            const ssize_t n = read(fds[0], tmp, sizeof tmp);
            if (n > 0) {
                if (on_output) on_output(tmp, size_t(n));
                buf.append(tmp, size_t(n));
            } else {
                open_pipe = false;
            }
        }
        if (stop && stop->load()) { r.stopped = true; break; }
        if (std::chrono::steady_clock::now() >= t_end) { r.timed_out = true; break; }
    }
    if (r.stopped || r.timed_out) kill(-pid, SIGKILL);
    close(fds[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    if (writer.joinable()) writer.join();  // the program has ended, so a blocked write has failed by now
    r.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    r.output = buf.str();
    return r;
}

long spawn(const std::vector<std::string> & argv, const fs::path & cwd, const fs::path & log) {
    if (argv.empty()) return 0;
    std::error_code ec;
    fs::create_directories(log.parent_path(), ec);
    const pid_t pid = fork();
    if (pid < 0) return 0;
    if (pid > 0) return long(pid);
    setsid();  // a new session: closing the terminal or the agent's process group does not end it
    const int fd = ::open(log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
    const int nul = ::open("/dev/null", O_RDONLY);
    if (nul >= 0) dup2(nul, 0);
    if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); }
    // Nothing else from the caller stays open (see the Windows branch for why).
    for (int other = 3; other < 1024; ++other) ::close(other);
    if (!cwd.empty() && chdir(cwd.c_str()) != 0) _exit(127);
    std::vector<char *> a;
    for (const auto & s : argv) a.push_back(const_cast<char *>(s.c_str()));
    a.push_back(nullptr);
    execvp(a[0], a.data());
    _exit(127);
}

bool alive(long pid) {
    int status = 0;
    if (waitpid(pid_t(pid), &status, WNOHANG) == pid_t(pid)) return false;  // our own child that has ended
    return kill(pid_t(pid), 0) == 0;
}

long self_pid() { return long(getpid()); }

std::string exe_name(long pid) {
    std::error_code ec;
    const fs::path exe = fs::read_symlink("/proc/" + std::to_string(pid) + "/exe", ec);
    if (ec) return "";
    std::string name = exe.filename().string();
    for (auto & c : name) c = char(std::tolower((unsigned char)c));
    return name;
}

int call(const std::vector<std::string> & argv, const fs::path & cwd) {
    if (argv.empty()) return -1;
    const pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        const int nul = ::open("/dev/null", O_RDONLY);
        if (nul >= 0) dup2(nul, 0);
        if (!cwd.empty() && chdir(cwd.c_str()) != 0) _exit(127);
        std::vector<char *> a;
        for (const auto & s : argv) a.push_back(const_cast<char *>(s.c_str()));
        a.push_back(nullptr);
        execvp(a[0], a.data());
        _exit(127);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
}

#endif

#if defined(_WIN32)

void full_speed() {
    PROCESS_POWER_THROTTLING_STATE s{};
    s.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    s.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    s.StateMask = 0;  // controlled and off: never throttled
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &s, sizeof s);
}

keep_awake::keep_awake() { SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED); }
keep_awake::~keep_awake() { SetThreadExecutionState(ES_CONTINUOUS); }

#else

void full_speed() {}
keep_awake::keep_awake() {}
keep_awake::~keep_awake() {}

#endif

}  // namespace llm::proc
