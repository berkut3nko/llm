#include "pick.h"

#include "proc.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace llm::pick {

static const char * SHELL_FENCES[] = {"", "bash", "sh", "shell", "zsh", "fish", "console", "powershell", "pwsh", "ps1",
                                      "ps", "cmd", "bat", "terminal"};

std::vector<std::string> commands_in(const std::string & answer) {
    std::vector<std::string> out;
    std::stringstream ss(answer);
    std::string line;
    bool in_block = false, shell_block = false;
    while (std::getline(ss, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        const size_t first = line.find_first_not_of(" \t");
        const std::string t = first == std::string::npos ? "" : line.substr(first);
        if (t.rfind("```", 0) == 0) {
            if (in_block) { in_block = false; continue; }
            in_block = true;
            std::string lang = t.substr(3);
            std::transform(lang.begin(), lang.end(), lang.begin(), [](unsigned char c) { return char(std::tolower(c)); });
            shell_block = std::find(std::begin(SHELL_FENCES), std::end(SHELL_FENCES), lang) != std::end(SHELL_FENCES);
            continue;
        }
        if (!in_block || !shell_block || t.empty() || t[0] == '#') continue;
        std::string cmd = t;
        if (cmd.rfind("$ ", 0) == 0 || cmd.rfind("> ", 0) == 0) cmd = cmd.substr(2);
        if (cmd.rfind("PS> ", 0) == 0) cmd = cmd.substr(4);
        if (!out.empty() && (out.back().back() == '\\' || out.back().back() == '`')) continue;  // continued line
        if (cmd.size() > 400 || std::find(out.begin(), out.end(), cmd) != out.end()) continue;
        out.push_back(cmd);
        if (out.size() == 9) break;
    }
    return out;
}

#if defined(_WIN32)

bool interactive() {
    DWORD m;
    return GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &m) && GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), &m);
}

// Typed into this console's input buffer: the shell reads it as if the user had typed it, after llm exits.
static bool place(const std::string & cmd) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, cmd.c_str(), int(cmd.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, cmd.c_str(), int(cmd.size()), w.data(), n);
    std::vector<INPUT_RECORD> recs;
    for (wchar_t ch : w) {
        INPUT_RECORD r{};
        r.EventType = KEY_EVENT;
        r.Event.KeyEvent.bKeyDown = TRUE;
        r.Event.KeyEvent.wRepeatCount = 1;
        r.Event.KeyEvent.uChar.UnicodeChar = ch;
        recs.push_back(r);
        r.Event.KeyEvent.bKeyDown = FALSE;
        recs.push_back(r);
    }
    DWORD written = 0;
    return WriteConsoleInputW(GetStdHandle(STD_INPUT_HANDLE), recs.data(), DWORD(recs.size()), &written) != 0;
}

struct raw_mode {
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE), out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD in_mode = 0, out_mode = 0;
    raw_mode() {
        GetConsoleMode(in, &in_mode);
        GetConsoleMode(out, &out_mode);
        SetConsoleMode(in, ENABLE_VIRTUAL_TERMINAL_INPUT | ENABLE_EXTENDED_FLAGS);
        SetConsoleMode(out, out_mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    }
    ~raw_mode() {
        SetConsoleMode(in, in_mode);
        SetConsoleMode(out, out_mode);
    }
    int read_byte() {
        wchar_t ch;
        DWORD n = 0;
        if (!ReadConsoleW(in, &ch, 1, &n, nullptr) || n == 0) return -1;
        return ch < 128 ? int(ch) : 0;
    }
};

#else

bool interactive() { return isatty(0) && isatty(1); }

static bool place(const std::string & cmd) {
    for (char c : cmd) {
        if (ioctl(0, TIOCSTI, &c) != 0) {
            // Disabled on current kernels (dev.tty.legacy_tiocsti = 0): the clipboard instead.
            for (const char * tool : {"wl-copy", "xclip"}) {
                if (proc::which(tool).empty()) continue;
                FILE * p = popen(std::string(tool) == "xclip" ? "xclip -selection clipboard" : "wl-copy", "w");
                if (!p) continue;
                std::fputs(cmd.c_str(), p);
                if (pclose(p) == 0) {
                    std::fputs("copied to the clipboard; paste it with Ctrl+Shift+V\n", stderr);
                    return true;
                }
            }
            return false;
        }
    }
    return true;
}

struct raw_mode {
    termios old{};
    raw_mode() {
        tcgetattr(0, &old);
        termios t = old;
        t.c_lflag &= ~tcflag_t(ICANON | ECHO);
        t.c_cc[VMIN] = 1;
        t.c_cc[VTIME] = 0;
        tcsetattr(0, TCSANOW, &t);
    }
    ~raw_mode() { tcsetattr(0, TCSANOW, &old); }
    int read_byte() {
        unsigned char c;
        return read(0, &c, 1) == 1 ? int(c) : -1;
    }
};

#endif

// Terminal width, for keeping each listed command on one row (so a click row maps to one command).
static int columns() {
#if defined(_WIN32)
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info)) return info.srWindow.Right - info.srWindow.Left + 1;
#else
    winsize ws{};
    if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col) return ws.ws_col;
#endif
    return 80;
}

std::string offer(const std::vector<std::string> & cmds, const std::string & to_file) {
    if (cmds.empty() || !interactive()) return "";
    const int width = std::max(20, columns() - 6);
    raw_mode raw;
    std::string list;
    for (size_t i = 0; i < cmds.size(); ++i) {
        std::string shown = cmds[i];
        if (int(shown.size()) > width) shown = shown.substr(0, size_t(width - 3)) + "...";
        list += "\x1b[1;36m[" + std::to_string(i + 1) + "]\x1b[0m " + shown + "\n";
    }
    std::fputs(("\n" + list + "\x1b[2mclick a command or press its number to put it on your command line; "
                "any other key: none\x1b[0m").c_str(), stdout);
    // Where the hint ended up: the commands are on the rows just above it.
    std::fputs("\x1b[6n", stdout);
    std::fflush(stdout);
    int hint_row = -1;
    {
        std::string reply;
        for (int c; (c = raw.read_byte()) >= 0;) {
            reply += char(c);
            if (c == 'R') break;
            if (reply.size() > 32) break;
        }
        const size_t bracket = reply.find('[');
        if (bracket != std::string::npos) hint_row = std::atoi(reply.c_str() + bracket + 1);
    }
    std::fputs("\x1b[?1000h\x1b[?1006h", stdout);  // mouse clicks, SGR encoding; only while the list waits
    std::fflush(stdout);

    int chosen = -1;
    for (;;) {
        const int c = raw.read_byte();
        if (c < 0) break;
        if (c >= '1' && c < '1' + int(cmds.size())) { chosen = c - '1'; break; }
        if (c != 0x1b) break;
        // ESC [ < b ; x ; y M  (press) or m (release)
        std::string seq;
        for (int k; (k = raw.read_byte()) >= 0;) {
            seq += char(k);
            if (k == 'M' || k == 'm' || seq.size() > 24) break;
        }
        if (seq.rfind("[<", 0) != 0) break;  // a lone Esc or another key: no choice
        int b = 0, x = 0, y = 0;
        if (std::sscanf(seq.c_str(), "[<%d;%d;%d", &b, &x, &y) != 3) break;
        if (seq.back() != 'M' || (b & 3) != 0) continue;  // left button press only
        const int idx = y - (hint_row - int(cmds.size()));
        if (hint_row > 0 && idx >= 0 && idx < int(cmds.size())) { chosen = idx; break; }
    }
    std::fputs("\x1b[?1006l\x1b[?1000l\r\x1b[2K", stdout);  // mouse off, hint line cleared
    std::fflush(stdout);
    if (chosen < 0) return "";
    if (!to_file.empty()) {
        // to_file is UTF-8: llm ask reads its arguments as UTF-8, also on Windows.
        if (std::ofstream f(std::filesystem::path(std::u8string(to_file.begin(), to_file.end())), std::ios::binary); f) {
            f << cmds[size_t(chosen)];
            return cmds[size_t(chosen)];
        }
    }
    if (!place(cmds[size_t(chosen)])) {
        std::fprintf(stderr, "could not put it on the command line; here it is:\n%s\n", cmds[size_t(chosen)].c_str());
    }
    return cmds[size_t(chosen)];
}

}  // namespace llm::pick
