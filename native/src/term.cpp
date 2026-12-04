#include "term.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <sys/ioctl.h>
#include <sys/select.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace llm::term {

using lineedit::key;

namespace {

double now_s() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

#if defined(_WIN32)

class windows_reader : public key_reader {
public:
    explicit windows_reader(HANDLE in) : in_(in) {
        GetConsoleMode(in_, &saved_);
        // Ctrl+C arrives as a key (ctrl-c), not as a signal; no line buffering or echo. Quick edit stays as it was,
        // so the mouse can still select text.
        DWORD mode = saved_ & ~DWORD(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT |
                                     ENABLE_VIRTUAL_TERMINAL_INPUT | ENABLE_MOUSE_INPUT);
        mode_ = mode | ENABLE_EXTENDED_FLAGS | (saved_ & ENABLE_QUICK_EDIT_MODE);
        SetConsoleMode(in_, mode_);
    }
    ~windows_reader() override { SetConsoleMode(in_, saved_); }

    // Quick edit takes every click for a text selection: it is off while clicks are reported.
    void report_mouse(bool on) override {
        if (on == mouse_) return;
        mouse_ = on;
        apply();
    }

    void allow_selection(bool on) override {
        if (on == select_) return;
        select_ = on;
        apply();
    }

    void apply() {
        DWORD m = mode_;
        if (mouse_) m = (m | ENABLE_MOUSE_INPUT) & ~DWORD(ENABLE_QUICK_EDIT_MODE);
        if (!select_) m &= ~DWORD(ENABLE_QUICK_EDIT_MODE);
        SetConsoleMode(in_, m);
    }

    int cursor_row() override {
        CONSOLE_SCREEN_BUFFER_INFO info;
        if (!GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info)) return 0;
        return info.dwCursorPosition.Y - info.srWindow.Top + 1;
    }

    key read(int timeout_ms) override {
        if (queue_.empty()) {
            drop_non_input();
            if (!input_waiting()) {
                burst_ = 0;
                const double end = now_s() + timeout_ms / 1000.0;
                while (!input_waiting()) {
                    const double left = end - now_s();
                    if (left <= 0 || WaitForSingleObject(in_, DWORD(left * 1000) + 1) != WAIT_OBJECT_0) return {};
                    drop_non_input();  // the handle is signalled for every record: key-up, focus, size
                }
            }
            while (queue_.empty()) {
                INPUT_RECORD rec;
                DWORD n = 0;
                if (!ReadConsoleInputW(in_, &rec, 1, &n) || n == 0) return {};
                if (rec.EventType == KEY_EVENT && rec.Event.KeyEvent.bKeyDown) decode(rec.Event.KeyEvent);
                else if (is_input(rec) && rec.EventType == MOUSE_EVENT) queue_.push_back(click(rec.Event.MouseEvent));
                else if (is_input(rec)) queue_.push_back(key::named(rec.Event.FocusEvent.bSetFocus ? "focus-in" : "focus-out"));
                else if (!input_waiting()) return {};
            }
        }
        key k = pop();
        if (k.name != "focus-in" && k.name != "focus-out" && k.name != "click") ++burst_;
        return k;
    }

private:
    // A key press, a focus change when those are reported, or a left-button press when clicks are reported.
    bool is_input(const INPUT_RECORD & rec) const {
        if (rec.EventType == MOUSE_EVENT) {
            const MOUSE_EVENT_RECORD & m = rec.Event.MouseEvent;
            return mouse_ && m.dwEventFlags == 0 && (m.dwButtonState & FROM_LEFT_1ST_BUTTON_PRESSED);
        }
        return (rec.EventType == KEY_EVENT && rec.Event.KeyEvent.bKeyDown) || (focus_ && rec.EventType == FOCUS_EVENT);
    }

    // The console gives buffer coordinates; a click is counted in the visible window, as on POSIX.
    static key click(const MOUSE_EVENT_RECORD & m) {
        int top = 0, left = 0;
        CONSOLE_SCREEN_BUFFER_INFO info;
        if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info)) {
            top = info.srWindow.Top;
            left = info.srWindow.Left;
        }
        return key::clicked(m.dwMousePosition.X - left + 1, m.dwMousePosition.Y - top + 1);
    }

    // Removes the records in front that are not input.
    void drop_non_input() {
        INPUT_RECORD rec;
        DWORD n = 0;
        while (PeekConsoleInputW(in_, &rec, 1, &n) && n == 1 && !is_input(rec)) ReadConsoleInputW(in_, &rec, 1, &n);
    }

    bool input_waiting() {
        INPUT_RECORD recs[64];
        DWORD n = 0;
        if (!PeekConsoleInputW(in_, recs, 64, &n)) return false;
        for (DWORD i = 0; i < n; ++i)
            if (is_input(recs[i])) return true;
        return false;
    }

    key pop() {
        key k = queue_.front();
        queue_.pop_front();
        return k;
    }

    // A key-down record waits in the input buffer.
    bool key_waiting() {
        INPUT_RECORD recs[64];
        DWORD n = 0;
        if (!PeekConsoleInputW(in_, recs, 64, &n)) return false;
        for (DWORD i = 0; i < n; ++i)
            if (recs[i].EventType == KEY_EVENT && recs[i].Event.KeyEvent.bKeyDown) return true;
        return false;
    }

    void push(const key & k, int times) {
        for (int i = 0; i < times; ++i) queue_.push_back(k);
    }

    void decode(const KEY_EVENT_RECORD & e) {
        const int times = std::max<int>(1, e.wRepeatCount);
        const DWORD st = e.dwControlKeyState;
        const bool ctrl = st & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED);
        const bool alt = st & (LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED);
        const bool shift = st & SHIFT_PRESSED;
        switch (e.wVirtualKeyCode) {
            case VK_UP: return push(key::named("up"), times);
            case VK_DOWN: return push(key::named("down"), times);
            case VK_LEFT: return push(key::named(ctrl ? "ctrl-left" : "left"), times);
            case VK_RIGHT: return push(key::named(ctrl ? "ctrl-right" : "right"), times);
            case VK_HOME: return push(key::named("home"), times);
            case VK_END: return push(key::named("end"), times);
            case VK_DELETE: return push(key::named(ctrl ? "delete-word" : "delete"), times);
            case VK_INSERT: return push(key::named("insert"), times);
            case VK_PRIOR: return push(key::named("pgup"), times);
            case VK_NEXT: return push(key::named("pgdn"), times);
            case VK_ESCAPE: return push(key::named("esc"), times);
            case VK_TAB: return push(key::named(shift ? "shift-tab" : "tab"), times);
            case VK_RETURN:
                if (alt || ctrl) return push(key::named("newline"), times);
                // Pasted text arrives as a burst of keys; Enter inside or at the end of a burst is a line break.
                return push(key::named(key_waiting() || burst_ + 1 >= PASTE_BURST ? "newline" : "enter"), times);
            default: break;
        }
        const wchar_t c = e.uChar.UnicodeChar;
        if (!c) return;  // a modifier key alone
        if (c >= 0xD800 && c <= 0xDBFF) {
            high_ = c;
            return;
        }
        char32_t cp = c;
        if (c >= 0xDC00 && c <= 0xDFFF && high_) cp = 0x10000 + ((char32_t(high_) - 0xD800) << 10) + (c - 0xDC00);
        high_ = 0;
        const key k = lineedit::key_of(cp);
        if (!k.none()) push(k, times);
    }

    HANDLE in_;
    DWORD saved_ = 0, mode_ = 0;
    bool select_ = true;
    int burst_ = 0;
    wchar_t high_ = 0;
    std::deque<key> queue_;
};

#else

class posix_reader : public key_reader {
public:
    explicit posix_reader(int fd) : fd_(fd) {
        if (tcgetattr(fd_, &saved_) == 0) {
            termios raw = saved_;
            raw.c_iflag &= ~tcflag_t(ICRNL | INLCR | IXON);  // Enter stays \r; Ctrl+Q and Ctrl+S reach us
            raw.c_lflag &= ~tcflag_t(ICANON | ECHO | ISIG | IEXTEN);
            raw.c_cc[VMIN] = 1;
            raw.c_cc[VTIME] = 0;
            if (tcsetattr(fd_, TCSADRAIN, &raw) == 0) {
                raw_ = true;
                // Bracketed paste on. It goes to the terminal itself: stdout may be a pipe.
                const char on[] = "\x1b[?2004h";
                (void)!::write(fd_, on, sizeof on - 1);
            }
        }
    }
    ~posix_reader() override {
        if (raw_) {
            report_mouse(false);
            const char off[] = "\x1b[?2004l";
            (void)!::write(fd_, off, sizeof off - 1);
            tcsetattr(fd_, TCSADRAIN, &saved_);
        }
    }

    void report_mouse(bool on) override {
        if (on == mouse_ || !raw_) return;
        mouse_ = on;
        const char * seq = on ? "\x1b[?1000h\x1b[?1006h" : "\x1b[?1006l\x1b[?1000l";
        (void)!::write(fd_, seq, std::strlen(seq));
    }

    // Asks the terminal (CSI 6n) and takes its reply (CSI row;col R) out of the input. Keys that come before the
    // reply stay in the input, in their order.
    int cursor_row() override {
        if (!raw_) return 0;
        const char ask[] = "\x1b[6n";
        if (::write(fd_, ask, sizeof ask - 1) != ssize_t(sizeof ask - 1)) return 0;
        const double end = now_s() + 0.5;
        for (;;) {
            for (size_t at = pending_.find(U"\x1b["); at != std::u32string::npos; at = pending_.find(U"\x1b[", at + 1)) {
                size_t i = at + 2;
                int row = 0, cols_digits = 0;
                while (i < pending_.size() && pending_[i] >= '0' && pending_[i] <= '9') row = row * 10 + int(pending_[i++] - '0');
                if (i == at + 2 || i >= pending_.size() || pending_[i] != ';') continue;
                ++i;
                while (i < pending_.size() && pending_[i] >= '0' && pending_[i] <= '9') ++i, ++cols_digits;
                if (cols_digits == 0 || i >= pending_.size() || pending_[i] != 'R') continue;
                pending_.erase(at, i + 1 - at);
                return row;
            }
            const double left = end - now_s();
            if (left <= 0 || fill(int(left * 1000) + 1) <= 0) return 0;
        }
    }

    key read(int timeout_ms) override {
        if (pending_.empty()) {
            const int r = fill(timeout_ms);
            if (r < 0) return key::named("eof");
            if (r == 0) return {};
        }
        auto [k, used] = lineedit::parse_vt(pending_);
        if (used) {
            esc_since_ = 0;
            pending_.erase(0, used);
            if (!focus_ && (k.name == "focus-in" || k.name == "focus-out")) return {};
            if (!mouse_ && k.name == "click") return {};
            return k;
        }
        // An incomplete sequence: wait for the rest. A lone ESC that stays alone for 50 ms is the Esc key; a started
        // sequence gets 0.5 s (slow SSH links) and is then dropped whole; an unfinished paste keeps collecting.
        if (!esc_since_) esc_since_ = now_s();
        const int r = fill(30);
        if (r < 0) return key::named("eof");
        if (r > 0) return {};
        const bool lone = pending_ == U"\x1b";
        const bool paste = pending_.compare(0, 6, U"\x1b[200~") == 0;
        if (paste || now_s() - esc_since_ < (lone ? 0.05 : 0.5)) return {};
        esc_since_ = 0;
        pending_.clear();
        return lone ? key::named("esc") : key{};
    }

private:
    // Reads what the tty has; 1 when something came, 0 on timeout, -1 at end of input.
    int fill(int timeout_ms) {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(fd_, &set);
        timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
        if (select(fd_ + 1, &set, nullptr, nullptr, &tv) <= 0) return 0;
        char buf[4096];
        const ssize_t n = ::read(fd_, buf, sizeof buf);
        if (n <= 0) return -1;
        bytes_.append(buf, size_t(n));
        // Decode whole UTF-8 characters; an unfinished one waits in bytes_.
        size_t end = bytes_.size(), back = 0;
        while (back < 4 && back < end && (static_cast<unsigned char>(bytes_[end - 1 - back]) & 0xC0) == 0x80) ++back;
        if (back < end) {
            const unsigned char lead = static_cast<unsigned char>(bytes_[end - 1 - back]);
            const size_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
            if (need > back + 1) end -= back + 1;
        }
        pending_ += lineedit::to_u32(bytes_.substr(0, end));
        bytes_.erase(0, end);
        return 1;
    }

    int fd_;
    termios saved_{};
    bool raw_ = false;
    std::string bytes_;
    std::u32string pending_;
    double esc_since_ = 0;
};

#endif

}  // namespace

std::unique_ptr<key_reader> open_reader() {
#if defined(_WIN32)
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    if (in == INVALID_HANDLE_VALUE || !GetConsoleMode(in, &mode)) return nullptr;
    return std::make_unique<windows_reader>(in);
#else
    if (!isatty(STDIN_FILENO)) return nullptr;
    return std::make_unique<posix_reader>(STDIN_FILENO);
#endif
}

bool enable_vt_output() {
#if defined(_WIN32)
    SetConsoleOutputCP(CP_UTF8);
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (!GetConsoleMode(out, &mode)) return false;
    return SetConsoleMode(out, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING | ENABLE_PROCESSED_OUTPUT) != 0;
#else
    return isatty(STDOUT_FILENO) != 0;
#endif
}

int width(char32_t c) {
    if (c == 0 || (c >= 0x300 && c <= 0x36F) || (c >= 0x200B && c <= 0x200F) || (c >= 0xFE00 && c <= 0xFE0F) ||
        (c >= 0x1AB0 && c <= 0x1AFF) || (c >= 0x20D0 && c <= 0x20FF))
        return 0;
    if ((c >= 0x1100 && c <= 0x115F) || (c >= 0x2E80 && c <= 0x303E) || (c >= 0x3041 && c <= 0xA4CF) ||
        (c >= 0xAC00 && c <= 0xD7A3) || (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFE30 && c <= 0xFE4F) ||
        (c >= 0xFF00 && c <= 0xFF60) || (c >= 0xFFE0 && c <= 0xFFE6) || (c >= 0x1F300 && c <= 0x1F64F) ||
        (c >= 0x1F900 && c <= 0x1F9FF) || (c >= 0x20000 && c <= 0x3FFFD))
        return 2;
    return 1;
}

int width(const std::u32string & s) {
    int w = 0;
    for (char32_t c : s) w += width(c);
    return w;
}

std::pair<int, int> size() {
#if defined(_WIN32)
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info))
        return {info.srWindow.Right - info.srWindow.Left + 1, info.srWindow.Bottom - info.srWindow.Top + 1};
#else
    winsize ws{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) return {ws.ws_col, ws.ws_row};
#endif
    return {80, 24};
}

// ------------------------------------------------------------------ hyperlinks

namespace {

namespace fs = std::filesystem;

fs::path from_utf8(const std::string & s) { return fs::path(std::u8string(s.begin(), s.end())); }

std::string to_utf8(const std::u8string & u) { return std::string(u.begin(), u.end()); }

bool is_alnum(char c) { return std::isalnum((unsigned char)c) != 0; }

// Characters that end a path token. ':' is not one: C:\x and the :line suffix are part of the token.
bool ends_token(char c) {
    return (unsigned char)c <= ' ' || c == '\x1b' || std::strchr("\"'`<>|*?()[]{},;", c) != nullptr;
}

size_t escape_end(const std::string & t, size_t i) {
    if (i + 1 >= t.size()) return t.size();
    if (t[i + 1] == '[') {  // CSI: parameters, then one final byte
        size_t j = i + 2;
        while (j < t.size() && !((unsigned char)t[j] >= 0x40 && (unsigned char)t[j] <= 0x7E)) ++j;
        return std::min(t.size(), j + 1);
    }
    if (t[i + 1] == ']') {  // OSC: ends at BEL or ESC backslash
        for (size_t j = i + 2; j < t.size(); ++j) {
            if (t[j] == '\x07') return j + 1;
            if (t[j] == '\x1b' && j + 1 < t.size() && t[j + 1] == '\\') return j + 2;
        }
        return t.size();
    }
    return i + 2;
}

bool is_url_at(const std::string & t, size_t i) {
    return t.compare(i, 7, "http://") == 0 || t.compare(i, 8, "https://") == 0;
}

// The end of the URL that starts at i: no closing punctuation, no unmatched closing bracket.
size_t url_end(const std::string & t, size_t i) {
    size_t j = i;
    while (j < t.size() && (unsigned char)t[j] > ' ' && t[j] != '\x1b' && !std::strchr("\"'`<>", t[j])) ++j;
    for (;;) {
        const std::string u = t.substr(i, j - i);
        const char last = u.back();
        if (std::strchr(".,;:!?*", last)) {
            --j;
        } else if (last == ')' && std::count(u.begin(), u.end(), '(') < std::count(u.begin(), u.end(), ')')) {
            --j;
        } else if (last == ']' && std::count(u.begin(), u.end(), '[') < std::count(u.begin(), u.end(), ']')) {
            --j;
        } else {
            return j;
        }
    }
}

// Splits "file.cpp:12:5" into "file.cpp" and ":12:5".
std::pair<std::string, std::string> split_line_suffix(const std::string & s) {
    size_t end = s.size();
    for (int n = 0; n < 2; ++n) {
        size_t d = end;
        while (d > 0 && std::isdigit((unsigned char)s[d - 1])) --d;
        if (d == end || d == 0 || s[d - 1] != ':') break;
        end = d - 1;
    }
    return {s.substr(0, end), s.substr(end)};
}

// The existing file or folder that the token names, or an empty path.
fs::path resolve(const std::string & tok, const fs::path & root, const fs::path & cwd) {
    if (tok.size() > 400 || tok == "." || tok == ".." || std::none_of(tok.begin(), tok.end(), is_alnum)) return {};
    if (tok.find_first_of("/\\") == std::string::npos && tok.find('.') == std::string::npos) return {};
    std::error_code ec;
    const fs::path p = from_utf8(tok);
    if (p.is_absolute()) return fs::exists(p, ec) ? p.lexically_normal() : fs::path();
    if (p.has_root_name()) return {};  // C:x is relative to that drive's current folder
#if defined(_WIN32)
    if (!tok.empty() && (tok[0] == '/' || tok[0] == '\\')) return {};  // \x is drive-relative: not a stable target
#endif
    for (const fs::path & base : {cwd, root}) {
        if (base.empty()) continue;
        const fs::path c = (base / p).lexically_normal();
        if (fs::exists(c, ec)) return c;
    }
    return {};
}

}  // namespace

std::string file_url(const fs::path & p) {
    const std::string s = to_utf8(p.generic_u8string());
    std::string out = s.starts_with("//") ? "file:" : s.starts_with("/") ? "file://" : "file:///";
    for (const char ch : s) {
        const unsigned char c = (unsigned char)ch;
        if (std::isalnum(c) || std::strchr("/:-._~", c)) {
            out += ch;
        } else {
            char b[4];
            std::snprintf(b, sizeof b, "%%%02X", c);
            out += b;
        }
    }
    return out;
}

std::string hyperlink(const std::string & url, const std::string & text) {
    return "\x1b]8;;" + url + "\x1b\\" + text + "\x1b]8;;\x1b\\";
}

std::string linkify(const std::string & text, const fs::path & root, const fs::path & cwd) {
    std::string out;
    out.reserve(text.size() + 64);
    size_t i = 0;
    bool boundary = true;  // a token can start here: after a delimiter or an escape sequence, not inside a word
    while (i < text.size()) {
        const char c = text[i];
        if (c == '\x1b') {
            const size_t e = escape_end(text, i);
            out.append(text, i, e - i);
            i = e;
            boundary = true;
            continue;
        }
        if (c == '[') {  // [label](target)
            const size_t close = text.find("](", i + 1);
            const size_t nl = text.find('\n', i);
            if (close != std::string::npos && close < nl) {
                const size_t end = text.find(')', close + 2);
                if (end != std::string::npos && end < nl) {
                    const std::string label = text.substr(i + 1, close - i - 1);
                    const std::string target = text.substr(close + 2, end - close - 2);
                    std::string url;
                    if (is_url_at(target, 0)) {
                        url = target;
                    } else if (const fs::path p = resolve(split_line_suffix(target).first, root, cwd); !p.empty()) {
                        url = file_url(p);
                    }
                    if (!url.empty() && !label.empty() && label.find('[') == std::string::npos) {
                        out += hyperlink(url, label);
                        i = end + 1;
                        continue;
                    }
                }
            }
        }
        if (boundary && is_url_at(text, i)) {
            const size_t e = url_end(text, i);
            const std::string u = text.substr(i, e - i);
            out += hyperlink(u, u);
            i = e;
            boundary = false;
            continue;
        }
        if (boundary && !ends_token(c)) {
            size_t e = i;
            while (e < text.size() && !ends_token(text[e])) ++e;
            std::string tok = text.substr(i, e - i);
            size_t lead = 0;
            while (lead < tok.size() && tok[lead] == '@') ++lead;  // @file mentions
            size_t trail = tok.size();
            while (trail > lead && std::strchr(".,:;!", tok[trail - 1])) --trail;
            const auto [path, suffix] = split_line_suffix(tok.substr(lead, trail - lead));
            const fs::path target = resolve(path, root, cwd);
            if (!target.empty()) {
                out += tok.substr(0, lead) + hyperlink(file_url(target), path + suffix) +
                       tok.substr(trail);
            } else {
                out += tok;
            }
            i = e;
            boundary = true;  // the next character ends the token
            continue;
        }
        out += c;
        ++i;
        boundary = ends_token(c);
    }
    return out;
}

}  // namespace llm::term
