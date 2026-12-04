// Win32 backend of screen.h: a port of the Python harness's screen.py.
#if defined(_WIN32)

#include "screen_backend.h"

#include "base64.hpp"
#include "proc.h"
#include "server-common.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dwmapi.h>
#include <tlhelp32.h>

#include <chrono>
#include <map>
#include <thread>

namespace llm::screen::backend {

namespace {

std::wstring widen(const std::string & s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}

std::string narrow(const std::wstring & w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::string lower(std::string s) {
    for (auto & c : s) c = char(std::tolower((unsigned char)c));
    return s;
}

void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// Every coordinate is a physical pixel: per-monitor DPI awareness v2, set once before the first call.
void dpi_aware() {
    static const bool done = [] {
        if (!SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) SetProcessDPIAware();
        return true;
    }();
    (void)done;
}

HWND hwnd_of(uint64_t id) { return reinterpret_cast<HWND>(static_cast<uintptr_t>(id)); }
uint64_t id_of(HWND h) { return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h)); }

std::string title_of(HWND h) {
    const int n = GetWindowTextLengthW(h);
    if (n <= 0) return "";
    std::wstring buf(size_t(n) + 1, L'\0');
    const int got = GetWindowTextW(h, buf.data(), n + 1);
    buf.resize(size_t(std::max(0, got)));
    return narrow(buf);
}

long pid_of(HWND h) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    return long(pid);
}

std::string exe_of(long pid) {
    static std::map<long, std::string> cache;
    if (auto it = cache.find(pid); it != cache.end()) return it->second;
    std::string name;
    if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(pid))) {
        wchar_t buf[1024];
        DWORD size = 1024;
        if (QueryFullProcessImageNameW(p, 0, buf, &size)) {
            std::wstring full(buf, size);
            const size_t slash = full.find_last_of(L"\\/");
            name = narrow(slash == std::wstring::npos ? full : full.substr(slash + 1));
        }
        CloseHandle(p);
    }
    cache[pid] = name;
    return name;
}

bool cloaked(HWND h) {
    DWORD v = 0;
    return DwmGetWindowAttribute(h, DWMWA_CLOAKED, &v, sizeof v) == S_OK && v != 0;
}

RECT rect_of(HWND h) {
    RECT r{};
    if (!GetWindowRect(h, &r))
        throw error("window #" + std::to_string(id_of(h)) + " no longer exists; run: llm win list");
    return r;
}

window info_of(HWND h, HWND fg) {
    const RECT r = rect_of(h);
    window w;
    w.id = id_of(h);
    w.pid = pid_of(h);
    w.process = exe_of(w.pid);
    w.title = title_of(h);
    w.x = r.left;
    w.y = r.top;
    w.w = r.right - r.left;
    w.h = r.bottom - r.top;
    w.minimized = IsIconic(h) != 0;
    w.foreground = h == fg;
    return w;
}

// ------------------------------------------------------------------------------------------------ processes
struct proc_entry {
    long parent;
    std::string exe;
};

std::map<long, proc_entry> process_table() {
    std::map<long, proc_entry> table;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return table;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof e;
    for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e))
        table[long(e.th32ProcessID)] = {long(e.th32ParentProcessID), narrow(e.szExeFile)};
    CloseHandle(snap);
    return table;
}

std::optional<uint64_t> created(long pid) {
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(pid));
    if (!p) return std::nullopt;
    FILETIME c{}, e{}, k{}, u{};
    std::optional<uint64_t> r;
    if (GetProcessTimes(p, &c, &e, &k, &u)) r = (uint64_t(c.dwHighDateTime) << 32) | c.dwLowDateTime;
    CloseHandle(p);
    return r;
}

// Integrity level of a process (0x2000 medium, 0x3000 high); -1 when Windows refuses to tell, -2 when unknown.
constexpr long IL_DENIED = -1, IL_UNKNOWN = -2;

long integrity(long pid) {
    HANDLE p = pid < 0 ? GetCurrentProcess() : OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(pid));
    if (!p) return GetLastError() == ERROR_ACCESS_DENIED ? IL_DENIED : IL_UNKNOWN;
    long level = IL_UNKNOWN;
    HANDLE tok = nullptr;
    if (!OpenProcessToken(p, TOKEN_QUERY, &tok)) {
        level = GetLastError() == ERROR_ACCESS_DENIED ? IL_DENIED : IL_UNKNOWN;
    } else {
        alignas(8) unsigned char buf[256];
        DWORD n = 0;
        if (GetTokenInformation(tok, TokenIntegrityLevel, buf, sizeof buf, &n)) {
            PSID sid = reinterpret_cast<TOKEN_MANDATORY_LABEL *>(buf)->Label.Sid;
            const UCHAR count = *GetSidSubAuthorityCount(sid);
            level = long(*GetSidSubAuthority(sid, DWORD(count - 1)));
        }
        CloseHandle(tok);
    }
    if (pid >= 0) CloseHandle(p);
    return level;
}

// ------------------------------------------------------------------------------------------------ bitmaps
std::vector<uint8_t> bitmap_bytes(HDC src, int w, int h, const std::function<bool(HDC)> & copy, bool & copied) {
    HDC mem = CreateCompatibleDC(src);
    HBITMAP bmp = CreateCompatibleBitmap(src, w, h);
    if (!mem || !bmp) {
        if (bmp) DeleteObject(bmp);
        if (mem) DeleteDC(mem);
        throw error("could not allocate a " + std::to_string(w) + "x" + std::to_string(h) +
                    " bitmap (out of GDI memory?); try a smaller region");
    }
    HGDIOBJ old = SelectObject(mem, bmp);
    copied = copy(mem);
    SelectObject(mem, old);
    BITMAPINFOHEADER bi{};
    bi.biSize = sizeof bi;
    bi.biWidth = w;
    bi.biHeight = -h;
    bi.biPlanes = 1;
    bi.biBitCount = 32;
    bi.biCompression = BI_RGB;
    std::vector<uint8_t> buf(size_t(w) * h * 4);
    const int rows = GetDIBits(mem, bmp, 0, UINT(h), buf.data(), reinterpret_cast<BITMAPINFO *>(&bi), DIB_RGB_COLORS);
    DeleteObject(bmp);
    DeleteDC(mem);
    if (rows != h) throw error("GetDIBits failed while reading the screenshot; try again");
    return buf;
}

// ------------------------------------------------------------------------------------------------ input
INPUT key_input(WORD vk, bool up, WORD scan = 0, bool unicode = false) {
    static const std::set<WORD> extended = {0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x2C,
                                            0x2D, 0x2E, 0x5B, 0x5C, 0x5D, 0x6F, 0x90, 0xA3, 0xA5};
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    DWORD flags = up ? KEYEVENTF_KEYUP : 0;
    if (unicode) {
        in.ki.wScan = scan;
        in.ki.dwFlags = flags | KEYEVENTF_UNICODE;
        return in;
    }
    if (extended.count(vk)) flags |= KEYEVENTF_EXTENDEDKEY;
    in.ki.wVk = vk;
    in.ki.wScan = WORD(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    in.ki.dwFlags = flags;
    return in;
}

INPUT mouse_input(DWORD flags, LONG dx = 0, LONG dy = 0, DWORD data = 0) {
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dx = dx;
    in.mi.dy = dy;
    in.mi.mouseData = data;
    in.mi.dwFlags = flags;
    return in;
}

void send(std::vector<INPUT> seq) {
    const UINT sent = SendInput(UINT(seq.size()), seq.data(), sizeof(INPUT));
    if (sent != seq.size())
        throw error("Windows blocked the input (" + std::to_string(sent) + "/" + std::to_string(seq.size()) +
                    " events sent); the target program may run as administrator - use press instead");
}

// When the plain and the AttachThreadInput focus paths fail, tap an unassigned key (0xE8) so Windows counts this
// program as the last input source: the ALT-tap trick without a menu opening. The tap goes to the front window.
void force_foreground(HWND h, int attempt) {
    if (attempt >= 2) send({key_input(0xE8, false), key_input(0xE8, true)});
    HWND fg = GetForegroundWindow();
    const DWORD cur = GetCurrentThreadId();
    const DWORD fg_tid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    const bool attached = fg_tid && fg_tid != cur && AttachThreadInput(cur, fg_tid, TRUE);
    BringWindowToTop(h);
    SetForegroundWindow(h);
    if (attempt == 1) SwitchToThisWindow(h, TRUE);
    if (attached) AttachThreadInput(cur, fg_tid, FALSE);
}

bool in_front(HWND h) {
    if (GetForegroundWindow() != h) return false;
    // The foreground window is not always on top: a window that a detached process opens can have the keyboard
    // focus and still lie under other windows, so clicks would land on those.
    SetWindowPos(h, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    return true;
}

std::string name_of(const window & w) { return w.title.empty() ? "#" + std::to_string(w.id) : w.title; }

void wait_modifiers_up() {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    for (;;) {
        bool held = false;
        for (int vk : {0x10, 0x11, 0x12, 0x5B, 0x5C}) held = held || (GetAsyncKeyState(vk) & 0x8000);
        if (!held) return;
        if (std::chrono::steady_clock::now() >= end)
            throw error("a modifier key is held down (Ctrl/Alt/Shift/Win); no input was sent - retry");
        sleep_ms(50);
    }
}

void front_or_raise(const window & w, HWND h) {
    wait_modifiers_up();
    if (!IsWindow(h) || GetForegroundWindow() != h)
        throw error("could not bring '" + name_of(w) + "' to the front; no input was sent");
}

HWND prepare_input(const window & w) {
    HWND h = hwnd_of(w.id);
    if (IsWindow(h)) {
        const long target = integrity(pid_of(h)), own = integrity(-1);
        const bool blocked = target == IL_DENIED || (target >= 0 && own >= 0 && target > own);
        if (blocked)
            throw error("'" + name_of(w) + "' runs as administrator; Windows blocks input to it from this agent - "
                        "ask the user");
    }
    if (!IsWindow(h) || !backend::focus(w.id))
        throw error("could not bring '" + name_of(w) + "' to the front; no input was sent");
    return h;
}

const std::map<std::string, WORD> & mod_keys() {
    static const std::map<std::string, WORD> m = {{"ctrl", 0x11}, {"control", 0x11}, {"shift", 0x10}, {"alt", 0x12},
                                                  {"win", 0x5B},  {"cmd", 0x5B},     {"super", 0x5B}};
    return m;
}

const std::map<std::string, WORD> & named_keys() {
    static const std::map<std::string, WORD> m = [] {
        std::map<std::string, WORD> k = {
            {"enter", 0x0D},     {"return", 0x0D},     {"tab", 0x09},      {"esc", 0x1B},      {"escape", 0x1B},
            {"space", 0x20},     {"backspace", 0x08},  {"bksp", 0x08},     {"del", 0x2E},      {"delete", 0x2E},
            {"ins", 0x2D},       {"insert", 0x2D},     {"home", 0x24},     {"end", 0x23},      {"pgup", 0x21},
            {"pageup", 0x21},    {"pgdn", 0x22},       {"pagedown", 0x22}, {"up", 0x26},       {"down", 0x28},
            {"left", 0x25},      {"right", 0x27},      {"capslock", 0x14}, {"printscreen", 0x2C},
            {"prtsc", 0x2C},     {"apps", 0x5D},       {"menu", 0x5D},     {"pause", 0x13},    {"plus", 0xBB},
            {"minus", 0xBD}};
        for (int i = 1; i <= 24; ++i) k["f" + std::to_string(i)] = WORD(0x6F + i);
        return k;
    }();
    return m;
}

const char * KEY_HELP = "use names like ctrl+s, alt+f4, enter, tab, esc, f5, up, pgdn, del, backspace, space, win, a, 1";

// "ctrl+shift+esc" -> modifiers and the key; a modifier alone is the key itself.
std::pair<std::vector<WORD>, WORD> parse_combo(const std::string & combo) {
    std::string s;
    for (char c : lower(combo))
        if (c != ' ') s += c;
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
    std::vector<WORD> mods;
    std::vector<std::string> keys;
    for (const auto & p : parts) {
        if (auto it = mod_keys().find(p); it != mod_keys().end()) mods.push_back(it->second);
        else keys.push_back(p);
    }
    if (keys.size() > 1) throw error("'" + combo + "' has more than one non-modifier key; send them one at a time");
    if (keys.empty()) {
        const WORD k = mods.back();
        mods.pop_back();
        return {mods, k};
    }
    const std::string & k = keys[0];
    if (auto it = named_keys().find(k); it != named_keys().end()) return {mods, it->second};
    if (k.size() == 1) {
        const char c = k[0];
        if (std::isalnum((unsigned char)c)) return {mods, WORD(std::toupper((unsigned char)c))};
        const SHORT r = VkKeyScanW(wchar_t((unsigned char)c));
        if (r != -1) {
            const int shift = (r >> 8) & 0xFF;
            for (auto [bit, vk] : {std::pair<int, WORD>{1, 0x10}, {2, 0x11}, {4, 0x12}})
                if ((shift & bit) && std::find(mods.begin(), mods.end(), vk) == mods.end()) mods.push_back(vk);
            return {mods, WORD(r & 0xFF)};
        }
    }
    throw error("unknown key '" + k + "' in '" + combo + "'; " + KEY_HELP);
}

std::pair<int, int> abs_point(const window & w, HWND h, int x, int y) {
    const RECT r = rect_of(h);
    const int ax = r.left + x, ay = r.top + y;
    HWND at = WindowFromPoint(POINT{ax, ay});
    HWND root = at ? GetAncestor(at, GA_ROOT) : nullptr;
    if (root != h) {
        const std::string other = root ? title_of(root) : "nothing";
        throw error("point (" + std::to_string(x) + ", " + std::to_string(y) + ") of '" + name_of(w) +
                    "' is covered by '" + other + "'; move or minimize that window first; no input was sent");
    }
    return {ax, ay};
}

std::pair<LONG, LONG> norm(int ax, int ay) {
    const region d = desktop();
    const int64_t nx = std::clamp<int64_t>((int64_t(ax - d.x) * 65536 + d.w - 1) / d.w, 0, 65535);
    const int64_t ny = std::clamp<int64_t>((int64_t(ay - d.y) * 65536 + d.h - 1) / d.h, 0, 65535);
    return {LONG(nx), LONG(ny)};
}

// ------------------------------------------------------------------------------------------------ UI Automation
const char * UIA_HEAD = R"ps(
$ErrorActionPreference = 'Stop'; $ProgressPreference = 'SilentlyContinue'
[Console]::OutputEncoding = [Text.Encoding]::UTF8
try {
  Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes
  $AE = [System.Windows.Automation.AutomationElement]; $CT = [System.Windows.Automation.ControlType]
  $root = $AE::FromHandle([IntPtr]::new([long]__HWND__))
  $wr = $root.Current.BoundingRectangle
  $types = @($CT::Button, $CT::MenuItem, $CT::Edit, $CT::CheckBox, $CT::RadioButton, $CT::TabItem, $CT::ListItem,
             $CT::Hyperlink, $CT::ComboBox, $CT::TreeItem, $CT::SplitButton, $CT::Document, $CT::Pane)
  $native = @('Button', 'Edit', 'ComboBox', 'ListBox', 'SysLink', 'SysListView32', 'SysTreeView32',
              'SysTabControl32', 'msctls_trackbar32', 'RichEdit20W', 'RICHEDIT50W')
  $conds = [System.Windows.Automation.Condition[]]@($types | ForEach-Object {
    New-Object System.Windows.Automation.PropertyCondition($AE::ControlTypeProperty, $_) })
  $typed = New-Object System.Windows.Automation.OrCondition(,$conds)
  $cr = New-Object System.Windows.Automation.CacheRequest
  foreach ($p in @($AE::NameProperty, $AE::ControlTypeProperty, $AE::BoundingRectangleProperty,
                   $AE::IsEnabledProperty, $AE::IsOffscreenProperty, $AE::ClassNameProperty,
                   $AE::NativeWindowHandleProperty, $AE::HasKeyboardFocusProperty)) { $cr.Add($p) }
  $null = $cr.Activate()
  function Info($e) {
    $r = $e.Cached.BoundingRectangle
    if ($r.IsEmpty) { $r = [System.Windows.Rect]::new(0, 0, 0, 0) }
    [ordered]@{ name = [string]$e.Cached.Name; type = ($e.Cached.ControlType.ProgrammaticName -replace '^ControlType\.', '');
                x = [int]$r.X; y = [int]$r.Y; w = [int]$r.Width; h = [int]$r.Height;
                enabled = [bool]$e.Cached.IsEnabled; offscreen = [bool]$e.Cached.IsOffscreen;
                cls = [string]$e.Cached.ClassName; hwnd = [long]$e.Cached.NativeWindowHandle;
                focused = [bool]$e.Cached.HasKeyboardFocus }
  }
)ps";

const char * UIA_CONTROLS = R"ps(
  $items = New-Object System.Collections.ArrayList
  $all = $root.FindAll([System.Windows.Automation.TreeScope]::Descendants, $typed)
  foreach ($e in $all) {
    if ($items.Count -ge __MAX__) { break }
    $i = Info $e
    if ($i.offscreen -or $i.w -le 0) { continue }
    if ($i.type -eq 'Pane') {
      if (-not $i.focused -and -not ($i.hwnd -and ($native -contains $i.cls -or
          $null -eq [System.Windows.Automation.TreeWalker]::RawViewWalker.GetFirstChild($e)))) { continue }
    } elseif (-not $i.name -and -not $i.focused -and @('Edit', 'ComboBox', 'Document') -notcontains $i.type) { continue }
    $null = $items.Add($i)
  }
  @{ win = @($wr.X, $wr.Y, $wr.Width, $wr.Height); total = $all.Count; items = $items.ToArray() } |
    ConvertTo-Json -Depth 4 -Compress
} catch { @{ error = $_.Exception.Message } | ConvertTo-Json -Compress }
)ps";

const char * UIA_PRESS = R"ps(
  $name = $env:LLM_UIA_NAME
  $exact = New-Object System.Windows.Automation.PropertyCondition($AE::NameProperty, $name,
            [System.Windows.Automation.PropertyConditionFlags]::IgnoreCase)
  $m = @($root.FindAll([System.Windows.Automation.TreeScope]::Descendants, $exact))
  if ($m.Count -eq 0) {
    $low = $name.ToLowerInvariant()
    $m = @($root.FindAll([System.Windows.Automation.TreeScope]::Descendants, $typed) |
           Where-Object { ([string]$_.Cached.Name).ToLowerInvariant().Contains($low) })
  }
  $names = @($m | Select-Object -First 10 | ForEach-Object { [string]$_.Cached.Name })
  if (__INDEX__ -ge $m.Count) {
    @{ error = 'nomatch'; count = $m.Count; names = $names } | ConvertTo-Json -Compress; exit
  }
  $e = $m[__INDEX__]; $p = $null; $act = 'click'
  if ($e.TryGetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern, [ref]$p)) { $p.Invoke(); $act = 'invoke' }
  elseif ($e.TryGetCurrentPattern([System.Windows.Automation.TogglePattern]::Pattern, [ref]$p)) { $p.Toggle(); $act = 'toggle' }
  elseif ($e.TryGetCurrentPattern([System.Windows.Automation.SelectionItemPattern]::Pattern, [ref]$p)) { $p.Select(); $act = 'select' }
  elseif ($e.TryGetCurrentPattern([System.Windows.Automation.ExpandCollapsePattern]::Pattern, [ref]$p)) {
    if ($p.Current.ExpandCollapseState -eq 'Collapsed') { $p.Expand(); $act = 'expand' } else { $p.Collapse(); $act = 'collapse' }
  }
  @{ win = @($wr.X, $wr.Y, $wr.Width, $wr.Height); count = $m.Count; names = $names; action = $act; item = (Info $e) } |
    ConvertTo-Json -Depth 4 -Compress
} catch { @{ error = $_.Exception.Message } | ConvertTo-Json -Compress }
)ps";

void replace_all(std::string & s, const std::string & from, const std::string & to) {
    for (size_t p = s.find(from); p != std::string::npos; p = s.find(from, p + to.size())) s.replace(p, from.size(), to);
}

json run_uia(const std::string & script, int timeout_s = 30) {
    const std::wstring w = widen(script);
    const std::string utf16(reinterpret_cast<const char *>(w.data()), w.size() * 2);
    const std::vector<std::string> argv = {"powershell.exe", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
                                           "-EncodedCommand", base64::encode(utf16)};
    const proc::result r = proc::run(argv, std::filesystem::current_path(), timeout_s * 1000);
    if (r.exit_code == -1 && !r.timed_out)
        throw error("powershell.exe did not start, so UI Automation is unavailable; use a capture and click X Y");
    if (r.timed_out)
        throw error("UI Automation timed out after " + std::to_string(timeout_s) +
                    "s (huge or hung UI); capture the window and click by coordinates instead");
    std::string line;
    size_t end = r.output.size();
    while (end > 0) {
        const size_t start = r.output.rfind('\n', end - 1);
        const size_t from = start == std::string::npos ? 0 : start + 1;
        std::string l = r.output.substr(from, end - from);
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
        if (!l.empty() && l[0] == '{') { line = l; break; }
        if (start == std::string::npos) break;
        end = start;
    }
    json data = json::parse_no_throw(line);
    if (line.empty() || data.is_discarded() || !data.is_object()) {
        std::string tail = r.output.size() > 300 ? r.output.substr(r.output.size() - 300) : r.output;
        throw error("UI Automation failed (" + (tail.empty() ? std::string("no output") : tail) +
                    "); capture the window and click by coordinates");
    }
    const std::string err = data.value("error", std::string());
    if (!err.empty() && err != "nomatch")
        throw error("UI Automation failed: " + err.substr(0, 200) + "; capture the window and click instead");
    return data;
}

// A rectangle from UI Automation, in window pixels. UIA may report DPI-virtualized numbers: scale by the window.
region uia_rel(const json & data, HWND h, const json & item) {
    const RECT r = rect_of(h);
    const double ww = r.right - r.left, wh = r.bottom - r.top;
    double ux = r.left, uy = r.top, uw = ww, uh = wh;
    if (data.contains("win") && data.at("win").is_array() && data.at("win").size() == 4) {
        ux = data.at("win").at(0).get<double>();
        uy = data.at("win").at(1).get<double>();
        uw = data.at("win").at(2).get<double>();
        uh = data.at("win").at(3).get<double>();
    }
    const double sx = uw > 0 ? ww / uw : 1.0, sy = uh > 0 ? wh / uh : 1.0;
    return {int(std::nearbyint((item.value("x", 0.0) - ux) * sx)), int(std::nearbyint((item.value("y", 0.0) - uy) * sy)),
            int(std::nearbyint(item.value("w", 0.0) * sx)), int(std::nearbyint(item.value("h", 0.0) * sy))};
}

// The type of a Win32 control that UIA reports as a plain Pane (Tk, owner-drawn, subclassed).
std::string native_type(const std::string & cls, uint64_t hwnd) {
    const std::string c = lower(cls);
    if (c != "button") {
        static const std::map<std::string, std::string> m = {
            {"edit", "Edit"},      {"richedit20w", "Edit"},     {"richedit50w", "Edit"},     {"combobox", "ComboBox"},
            {"listbox", "List"},   {"syslistview32", "List"},   {"systreeview32", "Tree"},   {"systabcontrol32", "Tab"},
            {"syslink", "Hyperlink"}, {"msctls_trackbar32", "Slider"}, {"static", "Text"}};
        auto it = m.find(c);
        return it == m.end() ? "Pane" : it->second;
    }
    const LONG_PTR style = hwnd ? (GetWindowLongPtrW(hwnd_of(hwnd), GWL_STYLE) & 0xF) : 0;
    switch (style) {
        case 2: case 3: case 5: case 6: return "CheckBox";
        case 4: case 9: return "RadioButton";
        case 7: return "Group";
        default: return "Button";
    }
}

std::vector<json> items_of(const json & v) {
    std::vector<json> out;
    if (v.is_array())
        for (size_t i = 0; i < v.size(); ++i) out.push_back(v.at(i));
    else if (v.is_object())
        out.push_back(v);
    return out;
}

}  // namespace

// ------------------------------------------------------------------------------------------------ windows
std::vector<window> list(bool include_minimized) {
    dpi_aware();
    std::vector<HWND> hwnds;
    EnumWindows([](HWND h, LPARAM l) -> BOOL {
        reinterpret_cast<std::vector<HWND> *>(l)->push_back(h);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&hwnds));
    HWND fg = GetForegroundWindow();
    std::vector<window> out;
    for (HWND h : hwnds) {
        if (!h || !IsWindowVisible(h) || GetWindowTextLengthW(h) <= 0) continue;
        if ((GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) || cloaked(h)) continue;
        if (!include_minimized && IsIconic(h)) continue;
        try {
            window w = info_of(h, fg);
            if (!w.title.empty()) out.push_back(std::move(w));
        } catch (const error &) {
            // closed while listing
        }
    }
    return out;
}

bool exists(uint64_t id) { return IsWindow(hwnd_of(id)) != 0; }

window info(uint64_t id) {
    dpi_aware();
    return info_of(hwnd_of(id), GetForegroundWindow());
}

std::vector<monitor> monitors() {
    dpi_aware();
    std::vector<monitor> mons;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hm, HDC, LPRECT, LPARAM l) -> BOOL {
        MONITORINFO mi{};
        mi.cbSize = sizeof mi;
        if (GetMonitorInfoW(hm, &mi)) {
            const RECT r = mi.rcMonitor;
            reinterpret_cast<std::vector<monitor> *>(l)->push_back(
                {int(r.left), int(r.top), int(r.right - r.left), int(r.bottom - r.top), (mi.dwFlags & MONITORINFOF_PRIMARY) != 0});
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&mons));
    std::stable_sort(mons.begin(), mons.end(), [](const monitor & a, const monitor & b) { return a.primary > b.primary; });
    return mons;
}

region desktop() {
    dpi_aware();
    return {GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN), GetSystemMetrics(SM_CXVIRTUALSCREEN),
            GetSystemMetrics(SM_CYVIRTUALSCREEN)};
}

image grab_window(uint64_t id) {
    dpi_aware();
    HWND h = hwnd_of(id);
    const RECT r = rect_of(h);
    const int w = r.right - r.left, ht = r.bottom - r.top;
    if (w <= 0 || ht <= 0)
        throw error("window #" + std::to_string(id) + " has no size; run: llm win '<title>' restore");
    HDC dc = GetWindowDC(h);
    if (!dc) throw error("could not get a drawing context for window #" + std::to_string(id) + "; it may have just closed");
    bool ok = false;
    std::vector<uint8_t> data;
    try {
        // PW_RENDERFULLCONTENT (2) also captures DirectX and Vulkan content; plain PrintWindow is the fallback.
        data = bitmap_bytes(dc, w, ht, [&](HDC mem) { return PrintWindow(h, mem, 2) || PrintWindow(h, mem, 0); }, ok);
    } catch (...) {
        ReleaseDC(h, dc);
        throw;
    }
    ReleaseDC(h, dc);
    if (!ok)
        throw error("PrintWindow failed for window #" + std::to_string(id) + "; capture the screen area instead");
    return {w, ht, std::move(data)};
}

image grab_screen(int x, int y, int w, int h) {
    dpi_aware();
    HDC dc = GetDC(nullptr);
    bool ok = false;
    std::vector<uint8_t> data;
    try {
        data = bitmap_bytes(dc, w, h, [&](HDC mem) { return BitBlt(mem, 0, 0, w, h, dc, x, y, SRCCOPY | CAPTUREBLT) != 0; }, ok);
    } catch (...) {
        ReleaseDC(nullptr, dc);
        throw;
    }
    ReleaseDC(nullptr, dc);
    return {w, h, std::move(data)};
}

std::set<long> own_pids() {
    // The walk up from this process stops at the programs that own the desktop or other apps.
    static const std::set<std::string> stop = {"explorer.exe", "services.exe", "wininit.exe", "winlogon.exe",
                                               "svchost.exe",  "smss.exe",     "userinit.exe", "sihost.exe"};
    const auto table = process_table();
    std::set<long> pids;
    long pid = long(GetCurrentProcessId());
    auto born = created(pid);
    while (pid && !pids.count(pid)) {
        auto it = table.find(pid);
        if (it == table.end() || stop.count(lower(it->second.exe))) break;
        pids.insert(pid);
        const long parent = it->second.parent;
        const auto pborn = created(parent);
        if (born && pborn && *pborn > *born) break;  // the parent is gone and its pid was reused by a younger process
        pid = parent;
        born = pborn;
    }
    return pids;
}

uint64_t own_terminal() { return id_of(GetConsoleWindow()); }

bool focus(uint64_t id) {
    HWND h = hwnd_of(id);
    if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (in_front(h)) return true;
        force_foreground(h, attempt);
        for (int i = 0; i < 8; ++i) {
            if (in_front(h)) return true;
            sleep_ms(30);
        }
    }
    return in_front(h);
}

void show(uint64_t id, const std::string & how) {
    ShowWindow(hwnd_of(id), how == "minimize" ? SW_MINIMIZE : how == "maximize" ? SW_MAXIMIZE : SW_RESTORE);
}

bool close(uint64_t id, double wait_s) {
    HWND h = hwnd_of(id);
    PostMessageW(h, WM_CLOSE, 0, 0);
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(int64_t(wait_s * 1000));
    while (std::chrono::steady_clock::now() < end) {
        if (!IsWindow(h) || !IsWindowVisible(h)) return true;
        sleep_ms(50);
    }
    return !IsWindow(h);
}

static void place(HWND h) {
    if (IsIconic(h) || IsZoomed(h)) {
        ShowWindow(h, SW_RESTORE);
        sleep_ms(150);
    }
}

void move(uint64_t id, int x, int y) {
    HWND h = hwnd_of(id);
    place(h);
    SetWindowPos(h, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

void resize(uint64_t id, int w, int ht) {
    HWND h = hwnd_of(id);
    place(h);
    SetWindowPos(h, nullptr, 0, 0, w, ht, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

// ------------------------------------------------------------------------------------------------ input
void key(const window & w, const std::string & combo) {
    const auto [mods, vk] = parse_combo(combo);
    HWND h = prepare_input(w);
    std::vector<INPUT> seq;
    for (WORD m : mods) seq.push_back(key_input(m, false));
    seq.push_back(key_input(vk, false));
    seq.push_back(key_input(vk, true));
    for (auto it = mods.rbegin(); it != mods.rend(); ++it) seq.push_back(key_input(*it, true));
    front_or_raise(w, h);
    send(seq);
}

void type_text(const window & w, const std::string & text) {
    HWND h = prepare_input(w);
    std::string t;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r') {
            t += '\n';
            if (i + 1 < text.size() && text[i + 1] == '\n') ++i;
        } else {
            t += text[i];
        }
    }
    const std::wstring wide = widen(t);
    std::vector<INPUT> batch;
    for (size_t i = 0; i < wide.size(); ++i) {
        std::vector<INPUT> ev;
        const wchar_t c = wide[i];
        if (c == L'\n' || c == L'\t') {
            const WORD vk = c == L'\n' ? 0x0D : 0x09;
            ev = {key_input(vk, false), key_input(vk, true)};
        } else {
            std::vector<WORD> units = {WORD(c)};
            if (c >= 0xD800 && c <= 0xDBFF && i + 1 < wide.size()) units.push_back(WORD(wide[++i]));  // a surrogate pair
            for (WORD u : units) ev.push_back(key_input(0, false, u, true));
            for (WORD u : units) ev.push_back(key_input(0, true, u, true));
        }
        if (batch.size() + ev.size() > 48) {  // the events of one character never straddle two batches
            front_or_raise(w, h);
            send(batch);
            batch.clear();
        }
        batch.insert(batch.end(), ev.begin(), ev.end());
    }
    if (!batch.empty()) {
        front_or_raise(w, h);
        send(batch);
    }
    sleep_ms(20);
}

void click(const window & w, int x, int y, const std::string & button, bool twice) {
    HWND h = prepare_input(w);
    const auto [ax, ay] = abs_point(w, h, x, y);
    const DWORD down = button == "right" ? MOUSEEVENTF_RIGHTDOWN : button == "middle" ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_LEFTDOWN;
    const DWORD up = button == "right" ? MOUSEEVENTF_RIGHTUP : button == "middle" ? MOUSEEVENTF_MIDDLEUP : MOUSEEVENTF_LEFTUP;
    const auto [nx, ny] = norm(ax, ay);
    std::vector<INPUT> seq = {mouse_input(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK, nx, ny)};
    for (int i = 0; i < (twice ? 2 : 1); ++i) {
        seq.push_back(mouse_input(down));
        seq.push_back(mouse_input(up));
    }
    front_or_raise(w, h);
    send(seq);
    sleep_ms(50);
}

void scroll(const window & w, int notches, int x, int y) {
    HWND h = prepare_input(w);
    const auto [ax, ay] = abs_point(w, h, x, y);
    const auto [nx, ny] = norm(ax, ay);
    front_or_raise(w, h);
    send({mouse_input(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK, nx, ny),
          mouse_input(MOUSEEVENTF_WHEEL, 0, 0, DWORD(notches * WHEEL_DELTA))});
    sleep_ms(50);
}

// ------------------------------------------------------------------------------------------------ UI Automation
std::vector<control> controls(const window & w, int max_items) {
    HWND h = hwnd_of(w.id);
    std::string script = std::string(UIA_HEAD) + UIA_CONTROLS;
    replace_all(script, "__HWND__", std::to_string(w.id));
    replace_all(script, "__MAX__", std::to_string(max_items));
    const json data = run_uia(script);
    std::vector<control> out;
    for (const json & it : items_of(data.value("items", json::array()))) {
        std::string type = it.value("type", std::string());
        const int64_t hw = it.value("hwnd", int64_t(0));
        if (type == "Pane" && hw) type = native_type(it.value("cls", std::string()), uint64_t(hw));
        const region r = uia_rel(data, h, it);
        control c;
        c.name = it.value("name", std::string());
        c.type = type;
        c.x = r.x;
        c.y = r.y;
        c.w = r.w;
        c.h = r.h;
        c.enabled = it.value("enabled", true);
        c.focused = it.value("focused", false);
        out.push_back(c);
    }
    return out;
}

std::string press(const window & w, const std::string & name, int index) {
    HWND h = hwnd_of(w.id);
    std::string script = std::string(UIA_HEAD) + UIA_PRESS;
    replace_all(script, "__HWND__", std::to_string(w.id));
    replace_all(script, "__INDEX__", std::to_string(index));
    SetEnvironmentVariableW(L"LLM_UIA_NAME", widen(name).c_str());
    const json data = run_uia(script);
    SetEnvironmentVariableW(L"LLM_UIA_NAME", nullptr);
    std::vector<std::string> names;
    for (const json & n : items_of(data.value("names", json::array())))
        if (n.is_string()) names.push_back(n.get<std::string>());
    if (data.value("error", std::string()) == "nomatch") {
        if (!names.empty()) {
            std::string list;
            for (const auto & n : names) list += (list.empty() ? "" : ", ") + n;
            throw error("only " + std::to_string(data.value("count", 0)) + " control(s) named like '" + name + "' (" +
                        list + "); index " + std::to_string(index) + " is out of range");
        }
        throw error("no control named like '" + name + "' in '" + name_of(w) + "'; run: llm win '" + name_of(w) +
                    "' controls  (or capture it and click by coordinates)");
    }
    json item = data.value("item", json::object());
    const std::string action = data.value("action", std::string("click"));
    if (action == "click") {
        const region r = uia_rel(data, h, item);
        if (r.w <= 0 || r.h <= 0)
            throw error("'" + item.value("name", std::string()) +
                        "' has no area on the screen and no invoke action; scroll it into view first");
        backend::click(w, r.x + r.w / 2, r.y + r.h / 2, "left", false);
    }
    const int count = data.value("count", 1);
    return action + (count > 1 ? " (" + std::to_string(count) + " matches, used " + std::to_string(index) + ")" : "");
}

}  // namespace llm::screen::backend

#endif
