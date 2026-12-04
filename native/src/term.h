#pragma once
#include "lineedit.h"

#include <filesystem>
#include <memory>
#include <string>
#include <utility>

// The terminal: raw key input and VT output. Windows: the console input records (works in conhost, Windows Terminal
// and ConPTY hosts). POSIX: a raw-mode tty with escape-sequence decoding and bracketed paste.
namespace llm::term {

// Keys read back-to-back with no idle gap: a person cannot type that fast, a paste does. An Enter inside such a
// burst is a line break, not a submit.
constexpr int PASTE_BURST = 8;

class key_reader {
public:
    virtual ~key_reader() = default;
    // The next key, or no key after timeout_ms. "eof" when the input has closed.
    virtual lineedit::key read(int timeout_ms) = 0;
    // On: focus changes come as the keys "focus-in" and "focus-out" (console focus records on Windows, ESC[I and
    // ESC[O after CSI ?1004h on POSIX). Off (the default): they are dropped.
    void report_focus(bool on) { focus_ = on; }
    // On: a press of the left mouse button comes as the key "click". Windows: console mouse records, with quick edit
    // off. POSIX: SGR mouse reports (CSI ?1000h and ?1006h). While it is on, the terminal does not select text on a
    // plain drag (Shift+drag still selects in Windows Terminal and most Linux terminals), so turn it on only while a
    // click has a use.
    virtual void report_mouse(bool on) { (void)on; }
    // Off: a click does not start a text selection. In a conhost window with quick edit on, a selection (one click
    // is enough) blocks every write to the console until a key is pressed, so a thread that prints stops there.
    // Windows Terminal selects without blocking and ignores this. POSIX terminals do not block: no effect there.
    virtual void allow_selection(bool on) { (void)on; }
    // The row of the cursor, 1-based in the visible window like the row of a click; 0 when unknown.
    virtual int cursor_row() { return 0; }

protected:
    bool focus_ = false;
    bool mouse_ = false;
};

// Focus reporting on and off (CSI ?1004h, ?1004l), for a terminal output only.
constexpr const char * FOCUS_ON = "\x1b[?1004h";
constexpr const char * FOCUS_OFF = "\x1b[?1004l";

// A reader on this process's terminal input; it puts the terminal in raw mode and restores it when destroyed.
// nullptr when the input is not a terminal.
std::unique_ptr<key_reader> open_reader();

// Turns on VT sequence output (Windows console) and UTF-8 output. Returns false when the output is not a terminal.
bool enable_vt_output();

// The terminal's columns and rows; 80 x 24 when unknown.
std::pair<int, int> size();

// Columns a character takes: 2 for East Asian wide characters and most emoji, 0 for combining marks, else 1.
int width(char32_t c);
int width(const std::u32string & s);

// ---- OSC 8 hyperlinks: the text stays on screen, Ctrl+click opens the target (Windows Terminal, VS Code, most Linux
// terminals). Terminals without OSC 8 show the text only.

// file:///C:/x/a%20b.cpp, file:///home/u/x, file://wsl.localhost/distro/x
std::string file_url(const std::filesystem::path & p);

std::string hyperlink(const std::string & url, const std::string & text);

// Makes these parts of text into hyperlinks and keeps all other text and escape sequences as they are:
//  - http:// and https:// URLs, without the punctuation that ends a sentence;
//  - paths of files and folders that exist: absolute, or relative to cwd or else to root. A ":line" or ":line:col"
//    suffix stays in the text;
//  - markdown links [label](target) with a URL or an existing path as the target: the label is shown.
std::string linkify(const std::string & text, const std::filesystem::path & root, const std::filesystem::path & cwd);

}  // namespace llm::term
