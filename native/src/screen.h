#pragma once
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

// Windows on the desktop: list and find them, capture them, and drive them with the keyboard and the mouse.
// Coordinates are physical pixels. A point in a window is relative to its top-left corner, in the same space as
// its capture, so "click what the screenshot shows" works as is. Backends: Win32 on Windows, X11 on Linux.
namespace llm::screen {

// A window could not be found or acted on. The message says what to do next.
struct error : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct window {
    uint64_t id = 0;  // HWND on Windows, the X window id on Linux
    long pid = 0;
    std::string process;  // program file name, e.g. notepad.exe
    std::string title;
    int x = 0, y = 0, w = 0, h = 0;
    bool minimized = false, foreground = false;
    bool ambiguous = false;  // a title part (not the exact title) matched several windows
    std::vector<std::pair<uint64_t, std::string>> others;  // the other matches: id and title
};

struct monitor {
    int x = 0, y = 0, w = 0, h = 0;
    bool primary = false;
};

struct region {
    int x = 0, y = 0, w = 0, h = 0;
};

struct shot {
    std::filesystem::path path;
    int w = 0, h = 0, x = 0, y = 0;
    bool flat = false;  // one flat color: the window has not drawn yet, or a black swapchain
};

struct control {
    std::string name, type;
    int x = 0, y = 0, w = 0, h = 0;  // relative to the window
    bool enabled = true, focused = false;
};

// Visible, titled top-level windows, front to back.
std::vector<window> list_windows(bool include_minimized = true);

// One window by "#<id>", "pid:<n>", "exe:<name>" or a part of its title (letter case ignored). The exact title
// wins, then the front-most. Title and exe queries skip this program's own windows (its terminal and the
// processes that started it, and an "llm tui" terminal).
window find_window(const std::string & query);

// find_window, retried until a match appears or timeout_s passes.
window wait_window(const std::string & query, double timeout_s = 15.0);

// The current state of a window; throws when it is gone.
window refresh(const window & w);

// Monitors, the primary first. Numbers in the commands start at 1.
std::vector<monitor> monitors();

// Saves a PNG of the window (also when other windows cover it), or a part of it.
shot capture_window(const window & w, const std::filesystem::path & out, std::optional<region> part = {});

// Saves a PNG of the whole desktop, of monitor n (from 1), or of a part in desktop coordinates.
shot capture_screen(const std::filesystem::path & out, int monitor_n = 0, std::optional<region> part = {});

// Window state. focus returns true when the window is in front.
bool focus(const window & w);
window restore(const window & w);
window minimize(const window & w);
window maximize(const window & w);
bool close(const window & w, double wait_s = 2.0);  // asks the window to close, as its X button; never kills
window move(const window & w, int x, int y);
window resize(const window & w, int width, int height);

// Input. Each brings the window to the front first and sends nothing when that fails.
void key(const window & w, const std::string & combo);  // "ctrl+s", "alt+f4", "enter", "f5", "a"
void type_text(const window & w, const std::string & text);  // UTF-8; \n is Enter, \t is Tab
void click(const window & w, int x, int y, const std::string & button = "left", bool twice = false);
void scroll(const window & w, int notches, std::optional<int> x = {}, std::optional<int> y = {});  // + is up

// Named controls through the accessibility interface (UI Automation on Windows).
std::vector<control> controls(const window & w, int max_items = 150);
// Activates the control named `name` (exact, else a part): invoke, toggle, select or expand; else a click on its
// center. Returns what was done.
std::string press(const window & w, const std::string & name, int index = 0);

// Images.
bool looks_flat(const std::vector<uint8_t> & bgra);
// Writes top-down BGRA pixels as an RGB PNG.
void save_png(const std::filesystem::path & path, int w, int h, const std::vector<uint8_t> & bgra);
// Writes "<name>.vision.png" with its longest side at most max_side and returns it with the scale (new / old).
// A small image is returned as is, with scale 1.
std::pair<std::filesystem::path, double> downscale_for_vision(const std::filesystem::path & png, int max_side = 1280);

}  // namespace llm::screen
