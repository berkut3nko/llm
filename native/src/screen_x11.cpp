// X11 backend of screen.h (Linux). Window list and state through the EWMH properties that window managers such as
// fluxbox, openbox and xfwm set; input through the XTest extension; monitors through XRandR. A window that other
// windows cover is captured correctly only when a compositor (picom) runs: without one, X keeps no hidden pixels.
#if !defined(_WIN32)

#include "screen_backend.h"

#if defined(LLM_HAVE_X11)

#include <X11/XKBlib.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XTest.h>
#include <X11/keysym.h>
#if defined(LLM_HAVE_XRANDR)
#include <X11/extensions/Xrandr.h>
#endif

#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>

namespace llm::screen::backend {

namespace {

int g_x_error = 0;

int on_x_error(Display *, XErrorEvent * e) {
    g_x_error = e->error_code;
    return 0;
}

Display * dpy() {
    static Display * d = [] {
        Display * x = XOpenDisplay(nullptr);
        if (x) XSetErrorHandler(on_x_error);
        return x;
    }();
    if (!d) {
        const char * name = std::getenv("DISPLAY");
        throw error(name && *name ? std::string("cannot open the X display ") + name
                                  : std::string("no X display: DISPLAY is not set (window control needs X11 or XWayland)"));
    }
    return d;
}

Window root() { return DefaultRootWindow(dpy()); }

Atom atom(const char * name) {
    static std::map<std::string, Atom> cache;
    auto it = cache.find(name);
    if (it != cache.end()) return it->second;
    return cache[name] = XInternAtom(dpy(), name, False);
}

// Runs f with X errors caught; returns false when the server reported one.
template <class F> bool trapped(F && f) {
    XSync(dpy(), False);
    g_x_error = 0;
    f();
    XSync(dpy(), False);
    return g_x_error == 0;
}

void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

std::vector<unsigned long> prop_longs(Window w, Atom prop, Atom type) {
    std::vector<unsigned long> out;
    Atom actual = 0;
    int format = 0;
    unsigned long n = 0, after = 0;
    unsigned char * data = nullptr;
    g_x_error = 0;
    if (XGetWindowProperty(dpy(), w, prop, 0, 1 << 16, False, type, &actual, &format, &n, &after, &data) == Success &&
        data && format == 32) {
        const auto * v = reinterpret_cast<unsigned long *>(data);
        out.assign(v, v + n);
    }
    if (data) XFree(data);
    return out;
}

std::string prop_string(Window w, Atom prop, Atom type) {
    Atom actual = 0;
    int format = 0;
    unsigned long n = 0, after = 0;
    unsigned char * data = nullptr;
    std::string s;
    if (XGetWindowProperty(dpy(), w, prop, 0, 1 << 16, False, type, &actual, &format, &n, &after, &data) == Success &&
        data && format == 8)
        s.assign(reinterpret_cast<char *>(data), n);
    if (data) XFree(data);
    return s;
}

std::string title_of(Window w) {
    std::string t = prop_string(w, atom("_NET_WM_NAME"), atom("UTF8_STRING"));
    if (t.empty()) t = prop_string(w, XA_WM_NAME, AnyPropertyType);
    return t;
}

long pid_of(Window w) {
    const auto v = prop_longs(w, atom("_NET_WM_PID"), XA_CARDINAL);
    return v.empty() ? 0 : long(v[0]);
}

std::string exe_of(long pid) {
    if (pid <= 0) return "";
    char buf[4096];
    const std::string link = "/proc/" + std::to_string(pid) + "/exe";
    const ssize_t n = readlink(link.c_str(), buf, sizeof buf - 1);
    if (n > 0) {
        std::string full(buf, size_t(n));
        const size_t slash = full.rfind('/');
        return slash == std::string::npos ? full : full.substr(slash + 1);
    }
    std::ifstream f("/proc/" + std::to_string(pid) + "/comm");
    std::string comm;
    std::getline(f, comm);
    return comm;
}

bool has_state(Window w, const char * state) {
    const Atom want = atom(state);
    for (unsigned long a : prop_longs(w, atom("_NET_WM_STATE"), XA_ATOM))
        if (Atom(a) == want) return true;
    return false;
}

Window active_window() {
    const auto v = prop_longs(root(), atom("_NET_ACTIVE_WINDOW"), XA_WINDOW);
    if (!v.empty()) return Window(v[0]);
    Window f = 0;
    int revert = 0;
    XGetInputFocus(dpy(), &f, &revert);
    return f;
}

// The child of the root that holds w: its frame when the window manager reparents, else w itself.
Window top_of(Window w) {
    Window cur = w;
    for (int i = 0; i < 64; ++i) {
        Window r = 0, parent = 0, * kids = nullptr;
        unsigned int n = 0;
        if (!XQueryTree(dpy(), cur, &r, &parent, &kids, &n)) return cur;
        if (kids) XFree(kids);
        if (!parent || parent == r) return cur;
        cur = parent;
    }
    return cur;
}

bool is_minimized(Window w) {
    if (has_state(w, "_NET_WM_STATE_HIDDEN")) return true;
    const auto st = prop_longs(w, atom("WM_STATE"), atom("WM_STATE"));
    if (!st.empty() && st[0] == IconicState) return true;
    XWindowAttributes a{};
    return XGetWindowAttributes(dpy(), w, &a) && a.map_state != IsViewable;
}

window info_of(Window w, Window active) {
    XWindowAttributes a{};
    bool ok = false;
    trapped([&] { ok = XGetWindowAttributes(dpy(), w, &a) != 0; });
    if (!ok) throw error("window #" + std::to_string(w) + " no longer exists; run: llm win list");
    int x = 0, y = 0;
    Window child = 0;
    XTranslateCoordinates(dpy(), w, root(), 0, 0, &x, &y, &child);
    window out;
    out.id = w;
    out.pid = pid_of(w);
    out.process = exe_of(out.pid);
    out.title = title_of(w);
    out.x = x;
    out.y = y;
    out.w = a.width;
    out.h = a.height;
    out.minimized = is_minimized(w);
    out.foreground = w == active;
    return out;
}

std::vector<Window> children_of(Window w) {
    std::vector<Window> out;
    Window r = 0, parent = 0, * kids = nullptr;
    unsigned int n = 0;
    if (XQueryTree(dpy(), w, &r, &parent, &kids, &n) && kids) {
        out.assign(kids, kids + n);
        XFree(kids);
    }
    return out;
}

// The program's own window in a frame: the window manager marks it with WM_STATE (ICCCM).
Window client_in(Window w, int depth) {
    Atom type = 0;
    int format = 0;
    unsigned long n = 0, after = 0;
    unsigned char * data = nullptr;
    const bool marked = XGetWindowProperty(dpy(), w, atom("WM_STATE"), 0, 0, False, AnyPropertyType, &type, &format, &n,
                                           &after, &data) == Success && type != None;
    if (data) XFree(data);
    if (marked) return w;
    if (depth <= 0) return 0;
    for (Window c : children_of(w))
        if (Window found = client_in(c, depth - 1)) return found;
    return 0;
}

// Client windows front to back: the window manager's stacking list, else the clients in the root's children
// (window managers without EWMH lists, such as Weston's XWayland manager under WSLg).
std::vector<Window> clients() {
    std::vector<Window> out;
    auto stack = prop_longs(root(), atom("_NET_CLIENT_LIST_STACKING"), XA_WINDOW);
    if (stack.empty()) stack = prop_longs(root(), atom("_NET_CLIENT_LIST"), XA_WINDOW);
    if (!stack.empty()) {
        for (auto it = stack.rbegin(); it != stack.rend(); ++it) out.push_back(Window(*it));
        return out;
    }
    const auto check = prop_longs(root(), atom("_NET_SUPPORTING_WM_CHECK"), XA_WINDOW);
    const auto kids = children_of(root());
    for (auto it = kids.rbegin(); it != kids.rend(); ++it) {
        if (!check.empty() && *it == Window(check[0])) continue;  // the window manager's own marker window
        if (Window c = client_in(*it, 2)) out.push_back(c);
    }
    return out;
}

void client_message(Window w, const char * type, long a0, long a1 = 0, long a2 = 0, long a3 = 0) {
    XEvent e{};
    e.xclient.type = ClientMessage;
    e.xclient.window = w;
    e.xclient.message_type = atom(type);
    e.xclient.format = 32;
    e.xclient.data.l[0] = a0;
    e.xclient.data.l[1] = a1;
    e.xclient.data.l[2] = a2;
    e.xclient.data.l[3] = a3;
    XSendEvent(dpy(), root(), False, SubstructureRedirectMask | SubstructureNotifyMask, &e);
    XFlush(dpy());
}

// XImage to top-down BGRA. The common 24- and 32-bit TrueColor layout is copied row by row.
std::vector<uint8_t> to_bgra(XImage * img) {
    const int w = img->width, h = img->height;
    std::vector<uint8_t> out(size_t(w) * h * 4);
    if (img->bits_per_pixel == 32 && img->red_mask == 0xff0000 && img->green_mask == 0xff00 && img->blue_mask == 0xff &&
        img->byte_order == LSBFirst) {
        for (int y = 0; y < h; ++y) std::memcpy(&out[size_t(y) * w * 4], img->data + size_t(y) * img->bytes_per_line, size_t(w) * 4);
        for (size_t i = 3; i < out.size(); i += 4) out[i] = 255;
        return out;
    }
    auto shift_of = [](unsigned long m) { int s = 0; while (m && !(m & 1)) { m >>= 1; ++s; } return s; };
    auto bits_of = [](unsigned long m) { int b = 0; while (m) { b += int(m & 1); m >>= 1; } return b; };
    const int rs = shift_of(img->red_mask), gs = shift_of(img->green_mask), bs = shift_of(img->blue_mask);
    const int rb = bits_of(img->red_mask), gb = bits_of(img->green_mask), bb = bits_of(img->blue_mask);
    auto scale = [](unsigned long v, int bits) { return bits >= 8 ? uint8_t(v >> (bits - 8)) : uint8_t(v * 255 / ((1u << bits) - 1)); };
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const unsigned long p = XGetPixel(img, x, y);
            uint8_t * o = &out[(size_t(y) * w + x) * 4];
            o[0] = scale((p & img->blue_mask) >> bs, bb);
            o[1] = scale((p & img->green_mask) >> gs, gb);
            o[2] = scale((p & img->red_mask) >> rs, rb);
            o[3] = 255;
        }
    return out;
}

image get_image(Window d, int x, int y, int w, int h) {
    XImage * img = nullptr;
    trapped([&] { img = XGetImage(dpy(), d, x, y, unsigned(w), unsigned(h), AllPlanes, ZPixmap); });
    if (!img) return {};
    image out{w, h, to_bgra(img)};
    XDestroyImage(img);
    return out;
}

std::string name_of(const window & w) { return w.title.empty() ? "#" + std::to_string(w.id) : w.title; }

// ------------------------------------------------------------------------------------------------ keys
const char * KEY_HELP = "use names like ctrl+s, alt+f4, enter, tab, esc, f5, up, pgdn, del, backspace, space, super, a, 1";

const std::map<std::string, KeySym> & mod_keys() {
    static const std::map<std::string, KeySym> m = {{"ctrl", XK_Control_L}, {"control", XK_Control_L},
                                                    {"shift", XK_Shift_L},  {"alt", XK_Alt_L},
                                                    {"win", XK_Super_L},    {"cmd", XK_Super_L}, {"super", XK_Super_L}};
    return m;
}

const std::map<std::string, KeySym> & named_keys() {
    static const std::map<std::string, KeySym> m = [] {
        std::map<std::string, KeySym> k = {
            {"enter", XK_Return},  {"return", XK_Return},    {"tab", XK_Tab},          {"esc", XK_Escape},
            {"escape", XK_Escape}, {"space", XK_space},      {"backspace", XK_BackSpace}, {"bksp", XK_BackSpace},
            {"del", XK_Delete},    {"delete", XK_Delete},    {"ins", XK_Insert},       {"insert", XK_Insert},
            {"home", XK_Home},     {"end", XK_End},          {"pgup", XK_Prior},       {"pageup", XK_Prior},
            {"pgdn", XK_Next},     {"pagedown", XK_Next},    {"up", XK_Up},            {"down", XK_Down},
            {"left", XK_Left},     {"right", XK_Right},      {"capslock", XK_Caps_Lock}, {"printscreen", XK_Print},
            {"prtsc", XK_Print},   {"apps", XK_Menu},        {"menu", XK_Menu},        {"pause", XK_Pause},
            {"plus", XK_plus},     {"minus", XK_minus}};
        for (int i = 1; i <= 24; ++i) k["f" + std::to_string(i)] = KeySym(XK_F1 + i - 1);
        return k;
    }();
    return m;
}

// The keycode for a keysym and whether Shift is needed; keycode 0 when the keyboard map has no key for it.
std::pair<KeyCode, bool> code_for(KeySym sym) {
    const KeyCode kc = XKeysymToKeycode(dpy(), sym);
    if (!kc) return {0, false};
    if (XkbKeycodeToKeysym(dpy(), kc, 0, 0) == sym) return {kc, false};
    if (XkbKeycodeToKeysym(dpy(), kc, 0, 1) == sym) return {kc, true};
    return {kc, false};
}

// A keycode with no symbols, used to type characters that the keyboard map does not have (as xdotool does).
KeyCode spare_keycode() {
    int lo = 0, hi = 0, per = 0;
    XDisplayKeycodes(dpy(), &lo, &hi);
    KeySym * map = XGetKeyboardMapping(dpy(), KeyCode(lo), hi - lo + 1, &per);
    KeyCode found = 0;
    for (int kc = hi; kc >= lo && !found; --kc) {
        bool empty = true;
        for (int i = 0; i < per; ++i) empty = empty && map[(kc - lo) * per + i] == NoSymbol;
        if (empty) found = KeyCode(kc);
    }
    XFree(map);
    return found;
}

void tap(KeyCode kc, bool shift) {
    const KeyCode sh = XKeysymToKeycode(dpy(), XK_Shift_L);
    if (shift) XTestFakeKeyEvent(dpy(), sh, True, 0);
    XTestFakeKeyEvent(dpy(), kc, True, 0);
    XTestFakeKeyEvent(dpy(), kc, False, 0);
    if (shift) XTestFakeKeyEvent(dpy(), sh, False, 0);
    XFlush(dpy());
}

void wait_modifiers_up() {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    std::vector<KeyCode> mods;
    for (KeySym s : {XK_Shift_L, XK_Shift_R, XK_Control_L, XK_Control_R, XK_Alt_L, XK_Alt_R, XK_Super_L, XK_Super_R})
        if (KeyCode kc = XKeysymToKeycode(dpy(), s)) mods.push_back(kc);
    for (;;) {
        char keys[32];
        XQueryKeymap(dpy(), keys);
        bool held = false;
        for (KeyCode kc : mods) held = held || (keys[kc / 8] & (1 << (kc % 8)));
        if (!held) return;
        if (std::chrono::steady_clock::now() >= end)
            throw error("a modifier key is held down (Ctrl/Alt/Shift/Super); no input was sent - retry");
        sleep_ms(50);
    }
}

bool focused(Window w) {
    const Window a = active_window();
    if (a == w) return true;
    // Without EWMH the input focus may sit on a child of the window.
    for (Window cur = a; cur && cur != root();) {
        if (cur == w) return true;
        Window r = 0, parent = 0, * kids = nullptr;
        unsigned int n = 0;
        if (!XQueryTree(dpy(), cur, &r, &parent, &kids, &n)) break;
        if (kids) XFree(kids);
        cur = parent;
    }
    return false;
}

void prepare_input(const window & w) {
    if (!backend::focus(w.id)) throw error("could not bring '" + name_of(w) + "' to the front; no input was sent");
    // focus() raises the window, and the X server applies that after the window manager already reports the focus:
    // without a pause the first key event is lost (measured under XWayland, also when the window was in front).
    XSync(dpy(), False);
    sleep_ms(150);
    wait_modifiers_up();
}

std::vector<uint32_t> codepoints(const std::string & s) {
    std::vector<uint32_t> out;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = (unsigned char)s[i];
        uint32_t cp = c;
        int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        if (extra) cp = c & (0x3F >> extra);
        ++i;
        for (; extra > 0 && i < s.size(); --extra, ++i) cp = (cp << 6) | ((unsigned char)s[i] & 0x3F);
        out.push_back(cp);
    }
    return out;
}

std::pair<int, int> abs_point(const window & w, int x, int y) {
    const window now = info_of(Window(w.id), active_window());
    const int ax = now.x + x, ay = now.y + y;
    int dx = 0, dy = 0;
    Window child = 0;
    XTranslateCoordinates(dpy(), root(), root(), ax, ay, &dx, &dy, &child);
    if (child && child != top_of(Window(w.id))) {
        // The top-level window under the point; its client may sit inside a frame.
        std::string other = title_of(child);
        if (other.empty()) {
            Window r = 0, parent = 0, * kids = nullptr;
            unsigned int n = 0;
            if (XQueryTree(dpy(), child, &r, &parent, &kids, &n) && kids) {
                for (unsigned int i = 0; i < n && other.empty(); ++i) other = title_of(kids[i]);
                XFree(kids);
            }
        }
        throw error("point (" + std::to_string(x) + ", " + std::to_string(y) + ") of '" + name_of(w) +
                    "' is covered by '" + (other.empty() ? "another window" : other) +
                    "'; move or minimize that window first; no input was sent");
    }
    return {ax, ay};
}

}  // namespace

// ------------------------------------------------------------------------------------------------ windows
std::vector<window> list(bool include_minimized) {
    const Window active = active_window();
    const Atom type_prop = atom("_NET_WM_WINDOW_TYPE");
    const Atom skip[] = {atom("_NET_WM_WINDOW_TYPE_DOCK"), atom("_NET_WM_WINDOW_TYPE_DESKTOP"),
                         atom("_NET_WM_WINDOW_TYPE_TOOLBAR"), atom("_NET_WM_WINDOW_TYPE_SPLASH")};
    std::vector<window> out;
    for (Window w : clients()) {
        bool keep = true;
        for (unsigned long t : prop_longs(w, type_prop, XA_ATOM))
            for (Atom s : skip) keep = keep && Atom(t) != s;
        if (!keep || has_state(w, "_NET_WM_STATE_SKIP_TASKBAR")) continue;
        try {
            window info = info_of(w, active);
            if (info.title.empty() || info.w <= 1 || info.h <= 1) continue;
            if (!include_minimized && info.minimized) continue;
            out.push_back(std::move(info));
        } catch (const error &) {
            // closed while listing
        }
    }
    return out;
}

bool exists(uint64_t id) {
    XWindowAttributes a{};
    bool ok = false;
    trapped([&] { ok = XGetWindowAttributes(dpy(), Window(id), &a) != 0; });
    return ok;
}

window info(uint64_t id) { return info_of(Window(id), active_window()); }

std::vector<monitor> monitors() {
    std::vector<monitor> out;
#if defined(LLM_HAVE_XRANDR)
    int n = 0;
    if (XRRMonitorInfo * m = XRRGetMonitors(dpy(), root(), True, &n)) {
        for (int i = 0; i < n; ++i) out.push_back({m[i].x, m[i].y, m[i].width, m[i].height, m[i].primary != 0});
        XRRFreeMonitors(m);
    }
#endif
    if (out.empty()) {
        const region d = desktop();
        out.push_back({d.x, d.y, d.w, d.h, true});
    }
    std::stable_sort(out.begin(), out.end(), [](const monitor & a, const monitor & b) { return a.primary > b.primary; });
    return out;
}

region desktop() {
    XWindowAttributes a{};
    XGetWindowAttributes(dpy(), root(), &a);
    return {0, 0, a.width, a.height};
}

image grab_window(uint64_t id) {
    const window w = info(id);
    if (w.w <= 0 || w.h <= 0) throw error("window #" + std::to_string(id) + " has no size; run: llm win '<title>' restore");
    image img = get_image(Window(id), 0, 0, w.w, w.h);
    if (!img.bgra.empty()) return img;
    // A window partly off the screen cannot be read whole without a compositor: read the visible part.
    const region d = desktop();
    const int x0 = std::max(w.x, d.x), y0 = std::max(w.y, d.y);
    const int x1 = std::min(w.x + w.w, d.x + d.w), y1 = std::min(w.y + w.h, d.y + d.h);
    if (x1 <= x0 || y1 <= y0) throw error("'" + name_of(w) + "' is off the screen; move it first: llm win '" + w.title + "' move 0 0");
    const image part = get_image(root(), x0, y0, x1 - x0, y1 - y0);
    if (part.bgra.empty()) throw error("X refused to read the pixels of '" + name_of(w) + "'");
    image whole{w.w, w.h, std::vector<uint8_t>(size_t(w.w) * w.h * 4, 0)};
    for (int row = 0; row < part.h; ++row)
        std::memcpy(&whole.bgra[(size_t(y0 - w.y + row) * w.w + (x0 - w.x)) * 4], &part.bgra[size_t(row) * part.w * 4],
                    size_t(part.w) * 4);
    return whole;
}

image grab_screen(int x, int y, int w, int h) {
    image img = get_image(root(), x, y, w, h);
    if (img.bgra.empty())
        throw error("X refused to read the screen area; a rootless XWayland desktop (WSLg, a Wayland session) has no "
                    "screen image - capture a window instead");
    return img;
}

std::set<long> own_pids() {
    // The walk up stops at the programs that own the session, not the agent.
    static const std::set<std::string> stop = {"systemd", "init", "login", "sshd", "xinit", "startx", "Xorg", "Xwayland",
                                               "fluxbox", "openbox", "lightdm", "gdm", "sddm", "sway"};
    std::set<long> pids;
    long pid = long(getpid());
    while (pid > 1 && !pids.count(pid)) {
        std::ifstream f("/proc/" + std::to_string(pid) + "/stat");
        std::string stat((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        const size_t open = stat.find('('), close = stat.rfind(')');
        if (open == std::string::npos || close == std::string::npos) break;
        if (stop.count(stat.substr(open + 1, close - open - 1))) break;
        pids.insert(pid);
        long ppid = 0;
        if (std::sscanf(stat.c_str() + close + 1, " %*c %ld", &ppid) != 1) break;
        pid = ppid;
    }
    return pids;
}

uint64_t own_terminal() {
    const char * id = std::getenv("WINDOWID");
    return id ? std::strtoull(id, nullptr, 10) : 0;
}

bool focus(uint64_t id) {
    const Window w = Window(id);
    if (is_minimized(w)) XMapRaised(dpy(), w);
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (focused(w)) {
            XRaiseWindow(dpy(), top_of(w));
            XFlush(dpy());
            return true;
        }
        client_message(w, "_NET_ACTIVE_WINDOW", 2, CurrentTime);  // 2: a pager asks, so the window manager obeys
        if (attempt >= 1) {
            XRaiseWindow(dpy(), top_of(w));
            trapped([&] { XSetInputFocus(dpy(), w, RevertToParent, CurrentTime); });
        }
        for (int i = 0; i < 10; ++i) {
            sleep_ms(30);
            if (focused(w)) {
                XRaiseWindow(dpy(), top_of(w));
                XFlush(dpy());
                return true;
            }
        }
    }
    return focused(w);
}

void show(uint64_t id, const std::string & how) {
    const Window w = Window(id);
    if (how == "minimize") {
        XIconifyWindow(dpy(), w, DefaultScreen(dpy()));
    } else if (how == "maximize") {
        client_message(w, "_NET_WM_STATE", 1, long(atom("_NET_WM_STATE_MAXIMIZED_VERT")), long(atom("_NET_WM_STATE_MAXIMIZED_HORZ")), 2);
    } else {
        XMapRaised(dpy(), w);
        client_message(w, "_NET_WM_STATE", 0, long(atom("_NET_WM_STATE_MAXIMIZED_VERT")), long(atom("_NET_WM_STATE_MAXIMIZED_HORZ")), 2);
        client_message(w, "_NET_ACTIVE_WINDOW", 2, CurrentTime);
    }
    XFlush(dpy());
}

bool close(uint64_t id, double wait_s) {
    const Window w = Window(id);
    // WM_DELETE_WINDOW is the X button's request: the program may ask to save first. Never XKillClient.
    XEvent e{};
    e.xclient.type = ClientMessage;
    e.xclient.window = w;
    e.xclient.message_type = atom("WM_PROTOCOLS");
    e.xclient.format = 32;
    e.xclient.data.l[0] = long(atom("WM_DELETE_WINDOW"));
    e.xclient.data.l[1] = CurrentTime;
    trapped([&] { XSendEvent(dpy(), w, False, NoEventMask, &e); });
    client_message(w, "_NET_CLOSE_WINDOW", CurrentTime, 2);
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(int64_t(wait_s * 1000));
    while (std::chrono::steady_clock::now() < end) {
        if (!exists(id)) return true;
        XWindowAttributes a{};
        bool mapped = true;
        trapped([&] { mapped = XGetWindowAttributes(dpy(), w, &a) && a.map_state == IsViewable; });
        if (!mapped) return true;
        sleep_ms(50);
    }
    return !exists(id);
}

void move(uint64_t id, int x, int y) {
    show(id, "restore");
    trapped([&] { XMoveWindow(dpy(), Window(id), x, y); });
}

void resize(uint64_t id, int w, int h) {
    show(id, "restore");
    trapped([&] { XResizeWindow(dpy(), Window(id), unsigned(w), unsigned(h)); });
}

// ------------------------------------------------------------------------------------------------ input
void key(const window & w, const std::string & combo) {
    std::string s;
    for (char c : combo)
        if (c != ' ') s += char(std::tolower((unsigned char)c));
    if (s.empty()) throw error(std::string("empty key combo; ") + KEY_HELP);
    std::vector<std::string> parts;
    size_t start = 0;
    for (size_t i = 0; i <= s.size(); ++i)
        if (i == s.size() || s[i] == '+') {
            parts.push_back(s.substr(start, i - start));
            start = i + 1;
        }
    if (parts.size() > 1 && parts.back().empty()) {  // "ctrl++"
        std::vector<std::string> kept;
        for (auto & p : parts)
            if (!p.empty()) kept.push_back(p);
        kept.push_back("+");
        parts = kept;
    }
    std::vector<KeySym> mods;
    std::vector<std::string> keys;
    for (const auto & p : parts) {
        if (auto it = mod_keys().find(p); it != mod_keys().end()) mods.push_back(it->second);
        else keys.push_back(p);
    }
    if (keys.size() > 1) throw error("'" + combo + "' has more than one non-modifier key; send them one at a time");
    KeySym sym = NoSymbol;
    if (keys.empty()) {
        sym = mods.back();
        mods.pop_back();
    } else if (auto it = named_keys().find(keys[0]); it != named_keys().end()) {
        sym = it->second;
    } else if (keys[0].size() == 1) {
        sym = KeySym((unsigned char)keys[0][0]);
    }
    const auto [kc, shift] = sym == NoSymbol ? std::pair<KeyCode, bool>{0, false} : code_for(sym);
    if (!kc) throw error("unknown key '" + (keys.empty() ? combo : keys[0]) + "' in '" + combo + "'; " + KEY_HELP);
    prepare_input(w);
    std::vector<KeyCode> held;
    for (KeySym m : mods) held.push_back(XKeysymToKeycode(dpy(), m));
    if (shift && std::find(mods.begin(), mods.end(), KeySym(XK_Shift_L)) == mods.end())
        held.push_back(XKeysymToKeycode(dpy(), XK_Shift_L));
    if (!focused(Window(w.id))) throw error("could not bring '" + name_of(w) + "' to the front; no input was sent");
    for (KeyCode m : held) XTestFakeKeyEvent(dpy(), m, True, 0);
    XTestFakeKeyEvent(dpy(), kc, True, 0);
    XTestFakeKeyEvent(dpy(), kc, False, 0);
    for (auto it = held.rbegin(); it != held.rend(); ++it) XTestFakeKeyEvent(dpy(), *it, False, 0);
    XFlush(dpy());
}

void type_text(const window & w, const std::string & text) {
    prepare_input(w);
    KeyCode spare = 0;
    for (uint32_t cp : codepoints(text)) {
        if (cp == '\r') continue;
        if (!focused(Window(w.id))) throw error("'" + name_of(w) + "' lost the focus while typing; the rest was not sent");
        const KeySym sym = cp == '\n' ? XK_Return : cp == '\t' ? XK_Tab : cp < 0x100 ? KeySym(cp) : KeySym(0x01000000 | cp);
        auto [kc, shift] = code_for(sym);
        if (!kc) {
            if (!spare) spare = spare_keycode();
            if (!spare) throw error("the keyboard map has no free key to type U+" + std::to_string(cp));
            KeySym syms[2] = {sym, sym};
            XChangeKeyboardMapping(dpy(), spare, 2, syms, 1);
            XSync(dpy(), False);
            sleep_ms(10);
            kc = spare;
            shift = false;
        }
        tap(kc, shift);
        sleep_ms(2);
    }
    if (spare) {
        KeySym none[2] = {NoSymbol, NoSymbol};
        sleep_ms(20);
        XChangeKeyboardMapping(dpy(), spare, 2, none, 1);
    }
    XSync(dpy(), False);
    sleep_ms(20);
}

void click(const window & w, int x, int y, const std::string & button, bool twice) {
    prepare_input(w);
    const auto [ax, ay] = abs_point(w, x, y);
    const unsigned int b = button == "right" ? 3 : button == "middle" ? 2 : 1;
    XTestFakeMotionEvent(dpy(), -1, ax, ay, 0);
    for (int i = 0; i < (twice ? 2 : 1); ++i) {
        XTestFakeButtonEvent(dpy(), b, True, 0);
        XTestFakeButtonEvent(dpy(), b, False, 0);
    }
    XFlush(dpy());
    sleep_ms(50);
}

void scroll(const window & w, int notches, int x, int y) {
    prepare_input(w);
    const auto [ax, ay] = abs_point(w, x, y);
    XTestFakeMotionEvent(dpy(), -1, ax, ay, 0);
    const unsigned int b = notches > 0 ? 4 : 5;
    for (int i = 0; i < std::abs(notches); ++i) {
        XTestFakeButtonEvent(dpy(), b, True, 0);
        XTestFakeButtonEvent(dpy(), b, False, 0);
    }
    XFlush(dpy());
    sleep_ms(50);
}

std::vector<control> controls(const window &, int) {
    throw error("named controls need UI Automation, which only Windows has; capture the window and click X Y");
}

std::string press(const window &, const std::string &, int) {
    throw error("press needs UI Automation, which only Windows has; capture the window and click X Y");
}

}  // namespace llm::screen::backend

#else  // no X11 in this build

namespace llm::screen::backend {

[[noreturn]] static void none() { throw error("this llm was built without X11, so it cannot see or drive windows"); }

std::vector<window> list(bool) { none(); }
bool exists(uint64_t) { none(); }
window info(uint64_t) { none(); }
std::vector<monitor> monitors() { none(); }
region desktop() { none(); }
image grab_window(uint64_t) { none(); }
image grab_screen(int, int, int, int) { none(); }
std::set<long> own_pids() { return {}; }
uint64_t own_terminal() { return 0; }
bool focus(uint64_t) { none(); }
void show(uint64_t, const std::string &) { none(); }
bool close(uint64_t, double) { none(); }
void move(uint64_t, int, int) { none(); }
void resize(uint64_t, int, int) { none(); }
void key(const window &, const std::string &) { none(); }
void type_text(const window &, const std::string &) { none(); }
void click(const window &, int, int, const std::string &, bool) { none(); }
void scroll(const window &, int, int, int) { none(); }
std::vector<control> controls(const window &, int) { none(); }
std::string press(const window &, const std::string &, int) { none(); }

}  // namespace llm::screen::backend

#endif
#endif
