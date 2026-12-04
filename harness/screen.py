"""Screen and window control for the local worker: list/find windows, screenshots, focus, keyboard/mouse input
and UI Automation (named buttons, edits, ...). All coordinates are physical pixels; window-relative points use
the same space as capture_window() output, so "click what you saw in the screenshot" works as-is.

OS-specific code lives in _win_* functions (Windows today); the public API on top of it is OS-neutral.

  list_windows() / find_window("notepad" | "exe:code.exe" | "pid:123" | "#0x1A2B") / wait_window(q)
  capture_window(win, "out.png") / capture_screen("out.png") / downscale_png_for_vision("out.png")
  focus / restore / minimize / maximize / close / move / resize (win)
  click(win, x, y) / type_text(win, "hi\\n") / key(win, "ctrl+s") / scroll(win, -3)
  controls(win) / press(win, "Save")
"""
import base64
import ctypes
import json
import operator
import os
import struct
import subprocess
import time
import zlib
from ctypes import wintypes
from itertools import repeat

_WIN = os.name == "nt"


class WindowError(Exception):
    """A window could not be found or acted on; the message says what to do next."""


# =============================================================================================== Win32 setup
if _WIN:
    _u32 = ctypes.WinDLL("user32", use_last_error=True)
    _gdi = ctypes.WinDLL("gdi32", use_last_error=True)
    _k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    _dwm = ctypes.WinDLL("dwmapi")

    HWND, HDC, HANDLE, HMONITOR = wintypes.HWND, wintypes.HDC, wintypes.HANDLE, wintypes.HMONITOR
    BOOL, UINT, DWORD, LONG, INT = wintypes.BOOL, wintypes.UINT, wintypes.DWORD, wintypes.LONG, ctypes.c_int
    LPARAM, WPARAM = wintypes.LPARAM, wintypes.WPARAM

    class RECT(ctypes.Structure):
        _fields_ = [("left", LONG), ("top", LONG), ("right", LONG), ("bottom", LONG)]

    class POINT(ctypes.Structure):
        _fields_ = [("x", LONG), ("y", LONG)]

    class MONITORINFO(ctypes.Structure):
        _fields_ = [("cbSize", DWORD), ("rcMonitor", RECT), ("rcWork", RECT), ("dwFlags", DWORD)]

    class BITMAPINFOHEADER(ctypes.Structure):
        _fields_ = [("biSize", DWORD), ("biWidth", LONG), ("biHeight", LONG), ("biPlanes", wintypes.WORD),
                    ("biBitCount", wintypes.WORD), ("biCompression", DWORD), ("biSizeImage", DWORD),
                    ("biXPelsPerMeter", LONG), ("biYPelsPerMeter", LONG), ("biClrUsed", DWORD),
                    ("biClrImportant", DWORD)]

    class MOUSEINPUT(ctypes.Structure):
        _fields_ = [("dx", LONG), ("dy", LONG), ("mouseData", DWORD), ("dwFlags", DWORD), ("time", DWORD),
                    ("dwExtraInfo", ctypes.c_size_t)]

    class KEYBDINPUT(ctypes.Structure):
        _fields_ = [("wVk", wintypes.WORD), ("wScan", wintypes.WORD), ("dwFlags", DWORD), ("time", DWORD),
                    ("dwExtraInfo", ctypes.c_size_t)]

    class HARDWAREINPUT(ctypes.Structure):
        _fields_ = [("uMsg", DWORD), ("wParamL", wintypes.WORD), ("wParamH", wintypes.WORD)]

    class _INPUTUNION(ctypes.Union):
        _fields_ = [("mi", MOUSEINPUT), ("ki", KEYBDINPUT), ("hi", HARDWAREINPUT)]

    class INPUT(ctypes.Structure):
        _fields_ = [("type", DWORD), ("u", _INPUTUNION)]

    WNDENUMPROC = ctypes.WINFUNCTYPE(BOOL, HWND, LPARAM)
    MONITORENUMPROC = ctypes.WINFUNCTYPE(BOOL, HMONITOR, HDC, ctypes.POINTER(RECT), LPARAM)

    def _fn(dll, name, restype, *argtypes):
        f = getattr(dll, name)
        f.restype, f.argtypes = restype, list(argtypes)
        return f

    SetProcessDpiAwarenessContext = _fn(_u32, "SetProcessDpiAwarenessContext", BOOL, ctypes.c_void_p)
    EnumWindows = _fn(_u32, "EnumWindows", BOOL, WNDENUMPROC, LPARAM)
    IsWindow = _fn(_u32, "IsWindow", BOOL, HWND)
    IsWindowVisible = _fn(_u32, "IsWindowVisible", BOOL, HWND)
    IsIconic = _fn(_u32, "IsIconic", BOOL, HWND)
    IsZoomed = _fn(_u32, "IsZoomed", BOOL, HWND)
    GetWindowTextLengthW = _fn(_u32, "GetWindowTextLengthW", INT, HWND)
    GetWindowTextW = _fn(_u32, "GetWindowTextW", INT, HWND, wintypes.LPWSTR, INT)
    GetWindowRect = _fn(_u32, "GetWindowRect", BOOL, HWND, ctypes.POINTER(RECT))
    GetWindowLongPtrW = _fn(_u32, "GetWindowLongPtrW", ctypes.c_ssize_t, HWND, INT)
    GetWindowThreadProcessId = _fn(_u32, "GetWindowThreadProcessId", DWORD, HWND, ctypes.POINTER(DWORD))
    GetForegroundWindow = _fn(_u32, "GetForegroundWindow", HWND)
    SetForegroundWindow = _fn(_u32, "SetForegroundWindow", BOOL, HWND)
    BringWindowToTop = _fn(_u32, "BringWindowToTop", BOOL, HWND)
    SwitchToThisWindow = _fn(_u32, "SwitchToThisWindow", None, HWND, BOOL)
    AttachThreadInput = _fn(_u32, "AttachThreadInput", BOOL, DWORD, DWORD, BOOL)
    ShowWindow = _fn(_u32, "ShowWindow", BOOL, HWND, INT)
    SetWindowPos = _fn(_u32, "SetWindowPos", BOOL, HWND, HWND, INT, INT, INT, INT, UINT)
    PostMessageW = _fn(_u32, "PostMessageW", BOOL, HWND, UINT, WPARAM, LPARAM)
    GetAncestor = _fn(_u32, "GetAncestor", HWND, HWND, UINT)
    WindowFromPoint = _fn(_u32, "WindowFromPoint", HWND, POINT)
    GetSystemMetrics = _fn(_u32, "GetSystemMetrics", INT, INT)
    EnumDisplayMonitors = _fn(_u32, "EnumDisplayMonitors", BOOL, HDC, ctypes.POINTER(RECT), MONITORENUMPROC,
                              LPARAM)
    GetMonitorInfoW = _fn(_u32, "GetMonitorInfoW", BOOL, HMONITOR, ctypes.POINTER(MONITORINFO))
    SendInput = _fn(_u32, "SendInput", UINT, UINT, ctypes.POINTER(INPUT), INT)
    MapVirtualKeyW = _fn(_u32, "MapVirtualKeyW", UINT, UINT, UINT)
    VkKeyScanW = _fn(_u32, "VkKeyScanW", ctypes.c_short, wintypes.WCHAR)
    GetDC = _fn(_u32, "GetDC", HDC, HWND)
    GetWindowDC = _fn(_u32, "GetWindowDC", HDC, HWND)
    ReleaseDC = _fn(_u32, "ReleaseDC", INT, HWND, HDC)
    PrintWindow = _fn(_u32, "PrintWindow", BOOL, HWND, HDC, UINT)
    CreateCompatibleDC = _fn(_gdi, "CreateCompatibleDC", HDC, HDC)
    CreateCompatibleBitmap = _fn(_gdi, "CreateCompatibleBitmap", wintypes.HBITMAP, HDC, INT, INT)
    SelectObject = _fn(_gdi, "SelectObject", wintypes.HGDIOBJ, HDC, wintypes.HGDIOBJ)
    DeleteObject = _fn(_gdi, "DeleteObject", BOOL, wintypes.HGDIOBJ)
    DeleteDC = _fn(_gdi, "DeleteDC", BOOL, HDC)
    BitBlt = _fn(_gdi, "BitBlt", BOOL, HDC, INT, INT, INT, INT, HDC, INT, INT, DWORD)
    GetDIBits = _fn(_gdi, "GetDIBits", INT, HDC, wintypes.HBITMAP, UINT, UINT, ctypes.c_void_p,
                    ctypes.POINTER(BITMAPINFOHEADER), UINT)
    OpenProcess = _fn(_k32, "OpenProcess", HANDLE, DWORD, BOOL, DWORD)
    CloseHandle = _fn(_k32, "CloseHandle", BOOL, HANDLE)
    QueryFullProcessImageNameW = _fn(_k32, "QueryFullProcessImageNameW", BOOL, HANDLE, DWORD, wintypes.LPWSTR,
                                     ctypes.POINTER(DWORD))
    GetCurrentThreadId = _fn(_k32, "GetCurrentThreadId", DWORD)
    GetConsoleWindow = _fn(_k32, "GetConsoleWindow", HWND)
    DwmGetWindowAttribute = _fn(_dwm, "DwmGetWindowAttribute", LONG, HWND, DWORD, ctypes.c_void_p, DWORD)
    GetAsyncKeyState = _fn(_u32, "GetAsyncKeyState", ctypes.c_short, INT)

    class PROCESSENTRY32W(ctypes.Structure):
        _fields_ = [("dwSize", DWORD), ("cntUsage", DWORD), ("th32ProcessID", DWORD),
                    ("th32DefaultHeapID", ctypes.c_size_t), ("th32ModuleID", DWORD), ("cntThreads", DWORD),
                    ("th32ParentProcessID", DWORD), ("pcPriClassBase", LONG), ("dwFlags", DWORD),
                    ("szExeFile", wintypes.WCHAR * 260)]

    _adv = ctypes.WinDLL("advapi32", use_last_error=True)
    CreateToolhelp32Snapshot = _fn(_k32, "CreateToolhelp32Snapshot", HANDLE, DWORD, DWORD)
    Process32FirstW = _fn(_k32, "Process32FirstW", BOOL, HANDLE, ctypes.POINTER(PROCESSENTRY32W))
    Process32NextW = _fn(_k32, "Process32NextW", BOOL, HANDLE, ctypes.POINTER(PROCESSENTRY32W))
    GetProcessTimes = _fn(_k32, "GetProcessTimes", BOOL, HANDLE, *([ctypes.POINTER(ctypes.c_uint64)] * 4))
    GetCurrentProcess = _fn(_k32, "GetCurrentProcess", HANDLE)
    OpenProcessToken = _fn(_adv, "OpenProcessToken", BOOL, HANDLE, DWORD, ctypes.POINTER(HANDLE))
    GetTokenInformation = _fn(_adv, "GetTokenInformation", BOOL, HANDLE, INT, ctypes.c_void_p, DWORD,
                              ctypes.POINTER(DWORD))
    GetSidSubAuthorityCount = _fn(_adv, "GetSidSubAuthorityCount", ctypes.POINTER(ctypes.c_ubyte), ctypes.c_void_p)
    GetSidSubAuthority = _fn(_adv, "GetSidSubAuthority", ctypes.POINTER(DWORD), ctypes.c_void_p, DWORD)

    try:  # per-monitor v2: every coordinate below is a physical pixel
        if not SetProcessDpiAwarenessContext(ctypes.c_void_p(-4)):
            _u32.SetProcessDPIAware()
    except (AttributeError, OSError):
        pass

# Win32 constants
_GWL_EXSTYLE, _WS_EX_TOOLWINDOW, _DWMWA_CLOAKED = -20, 0x80, 14
_SW_MAXIMIZE, _SW_MINIMIZE, _SW_RESTORE = 3, 6, 9
_SWP_NOSIZE, _SWP_NOMOVE, _SWP_NOZORDER, _SWP_NOACTIVATE = 0x1, 0x2, 0x4, 0x10
_WM_CLOSE, _GA_ROOT = 0x0010, 2
_INPUT_MOUSE, _INPUT_KEYBOARD = 0, 1
_KEYEVENTF_EXTENDEDKEY, _KEYEVENTF_KEYUP, _KEYEVENTF_UNICODE = 0x1, 0x2, 0x4
_MOUSE_MOVE, _MOUSE_WHEEL, _MOUSE_VIRTUALDESK, _MOUSE_ABSOLUTE = 0x1, 0x800, 0x4000, 0x8000
_MOUSE_BUTTONS = {"left": (0x2, 0x4), "right": (0x8, 0x10), "middle": (0x20, 0x40)}
_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)

# When the plain and AttachThreadInput focus paths fail, tap an unassigned virtual key (0xE8) so Windows
# counts us as the last input source (the "ALT tap" trick without the ALT side effects: no menu activation).
# That keystroke goes to whatever window is in front, so tests that must not touch other apps turn it off.
FOCUS_KEY_TAP = True
_TAP_VK = 0xE8


def _need_backend():
    if not _WIN:
        raise WindowError("screen control is only implemented on Windows so far")


def _hwnd(win) -> int:
    if isinstance(win, int):
        return win
    try:
        return int(win["hwnd"])
    except (TypeError, KeyError, ValueError):
        raise WindowError("expected a window dict from find_window(); got " + repr(win)[:80]) from None


def _name(win) -> str:
    return (win.get("title") if isinstance(win, dict) else "") or f"#{_hwnd(win)}"


# =============================================================================================== Win32 backend
def _win_rect(hwnd: int) -> tuple:
    r = RECT()
    if not GetWindowRect(hwnd, ctypes.byref(r)):
        raise WindowError(f"window #{hwnd} no longer exists; run: dx win list")
    return r.left, r.top, r.right - r.left, r.bottom - r.top


def _win_title(hwnd: int) -> str:
    n = GetWindowTextLengthW(hwnd)
    if n <= 0:
        return ""
    buf = ctypes.create_unicode_buffer(n + 1)
    GetWindowTextW(hwnd, buf, n + 1)
    return buf.value


def _win_pid(hwnd: int) -> int:
    pid = DWORD()
    GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
    return pid.value


_EXE_CACHE: dict = {}


def _win_exe(pid: int) -> str:
    if pid in _EXE_CACHE:
        return _EXE_CACHE[pid]
    name = ""
    h = OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
    if h:
        try:
            buf, size = ctypes.create_unicode_buffer(1024), DWORD(1024)
            if QueryFullProcessImageNameW(h, 0, buf, ctypes.byref(size)):
                name = os.path.basename(buf.value)
        finally:
            CloseHandle(h)
    _EXE_CACHE[pid] = name
    return name


def _win_cloaked(hwnd: int) -> bool:
    v = DWORD()
    return DwmGetWindowAttribute(hwnd, _DWMWA_CLOAKED, ctypes.byref(v), ctypes.sizeof(v)) == 0 and v.value != 0


def _win_info(hwnd: int, fg: int | None = None) -> dict:
    x, y, w, h = _win_rect(hwnd)
    pid = _win_pid(hwnd)
    if fg is None:
        fg = GetForegroundWindow() or 0
    return {"hwnd": hwnd, "pid": pid, "process": _win_exe(pid), "title": _win_title(hwnd), "x": x, "y": y,
            "w": w, "h": h, "minimized": bool(IsIconic(hwnd)), "foreground": hwnd == fg}


def _win_list_windows(include_minimized: bool) -> list:
    hwnds = []
    cb = WNDENUMPROC(lambda h, _l: hwnds.append(h or 0) or True)
    EnumWindows(cb, 0)
    fg, out = GetForegroundWindow() or 0, []
    for h in hwnds:
        if not h or not IsWindowVisible(h) or GetWindowTextLengthW(h) <= 0:
            continue
        if GetWindowLongPtrW(h, _GWL_EXSTYLE) & _WS_EX_TOOLWINDOW or _win_cloaked(h):
            continue
        if not include_minimized and IsIconic(h):
            continue
        try:
            info = _win_info(h, fg)
        except WindowError:
            continue  # closed while we were listing
        if info["title"]:
            out.append(info)
    return out


def _win_bitmap_bytes(src_dc, w: int, h: int, copy) -> bytes:
    """Create a w x h bitmap, let copy(mem_dc) draw into it, return top-down BGRA bytes."""
    mem = CreateCompatibleDC(src_dc)
    bmp = CreateCompatibleBitmap(src_dc, w, h)
    if not mem or not bmp:
        if bmp:
            DeleteObject(bmp)
        if mem:
            DeleteDC(mem)
        raise WindowError(f"could not allocate a {w}x{h} bitmap (out of GDI memory?); try a smaller region")
    old = SelectObject(mem, bmp)
    try:
        copy(mem)
        bi = BITMAPINFOHEADER(biSize=ctypes.sizeof(BITMAPINFOHEADER), biWidth=w, biHeight=-h, biPlanes=1,
                              biBitCount=32, biCompression=0)
        buf = ctypes.create_string_buffer(w * h * 4)
        SelectObject(mem, old)
        old = None
        if GetDIBits(mem, bmp, 0, h, buf, ctypes.byref(bi), 0) != h:
            raise WindowError("GetDIBits failed while reading the screenshot; try again")
        return buf.raw
    finally:
        if old:
            SelectObject(mem, old)
        DeleteObject(bmp)
        DeleteDC(mem)


def _win_capture_window(hwnd: int) -> tuple:
    _, _, w, h = _win_rect(hwnd)
    if w <= 0 or h <= 0:
        raise WindowError(f"window #{hwnd} has no size ({w}x{h}); run: dx win '<title>' restore")
    dc = GetWindowDC(hwnd)
    if not dc:
        raise WindowError(f"could not get a drawing context for window #{hwnd}; it may have just closed")
    try:
        ok = []
        data = _win_bitmap_bytes(dc, w, h, lambda mem: ok.append(PrintWindow(hwnd, mem, 2) or
                                                                 PrintWindow(hwnd, mem, 0)))
    finally:
        ReleaseDC(hwnd, dc)
    if not ok[0]:
        raise WindowError(f"PrintWindow failed for window #{hwnd}; try capture_screen with its region instead")
    return w, h, data


def _win_capture_screen(x: int, y: int, w: int, h: int) -> bytes:
    dc = GetDC(None)
    try:
        return _win_bitmap_bytes(dc, w, h, lambda mem: BitBlt(mem, 0, 0, w, h, dc, x, y, 0x00CC0020 | 0x40000000))
    finally:
        ReleaseDC(None, dc)


def _win_virtual_screen() -> tuple:
    return GetSystemMetrics(76), GetSystemMetrics(77), GetSystemMetrics(78), GetSystemMetrics(79)


def _win_monitors() -> list:
    mons = []

    def cb(hmon, _hdc, _rect, _l):
        mi = MONITORINFO(cbSize=ctypes.sizeof(MONITORINFO))
        if GetMonitorInfoW(hmon, ctypes.byref(mi)):
            r = mi.rcMonitor
            mons.append({"x": r.left, "y": r.top, "w": r.right - r.left, "h": r.bottom - r.top,
                         "primary": bool(mi.dwFlags & 1)})
        return True

    EnumDisplayMonitors(None, None, MONITORENUMPROC(cb), 0)
    return sorted(mons, key=lambda m: not m["primary"])  # stable: primary first, then enumeration order


def _win_foreground() -> int:
    return GetForegroundWindow() or 0


def _win_force_foreground(hwnd: int, attempt: int):
    """One escalating attempt to get past the foreground lock."""
    if attempt >= 2 and FOCUS_KEY_TAP:
        _win_send_input([_key_input(_TAP_VK, False), _key_input(_TAP_VK, True)])
    fg = GetForegroundWindow() or 0
    cur = GetCurrentThreadId()
    fg_tid = GetWindowThreadProcessId(fg, None) if fg else 0
    attached = bool(fg_tid and fg_tid != cur and AttachThreadInput(cur, fg_tid, True))
    try:
        BringWindowToTop(hwnd)
        SetForegroundWindow(hwnd)
        if attempt == 1:
            SwitchToThisWindow(hwnd, True)
    finally:
        if attached:
            AttachThreadInput(cur, fg_tid, False)


def _win_send_input(inputs: list) -> int:
    """The single place that injects input (tests patch it)."""
    arr = (INPUT * len(inputs))(*inputs)
    sent = SendInput(len(inputs), arr, ctypes.sizeof(INPUT))
    if sent != len(inputs):
        raise WindowError(f"Windows blocked the input ({sent}/{len(inputs)} events sent); the target app may "
                          "run as administrator - run dx elevated or use press() instead")
    return sent


def _key_input(vk: int, up: bool, scan: int | None = None, unicode: bool = False) -> "INPUT":
    flags = _KEYEVENTF_KEYUP if up else 0
    if unicode:
        return INPUT(type=_INPUT_KEYBOARD, u=_INPUTUNION(ki=KEYBDINPUT(0, scan, flags | _KEYEVENTF_UNICODE, 0, 0)))
    if vk in _EXTENDED_VK:
        flags |= _KEYEVENTF_EXTENDEDKEY
    sc = MapVirtualKeyW(vk, 0) if scan is None else scan
    return INPUT(type=_INPUT_KEYBOARD, u=_INPUTUNION(ki=KEYBDINPUT(vk, sc, flags, 0, 0)))


def _mouse_input(flags: int, dx: int = 0, dy: int = 0, data: int = 0) -> "INPUT":
    return INPUT(type=_INPUT_MOUSE, u=_INPUTUNION(mi=MOUSEINPUT(dx, dy, data & 0xFFFFFFFF, flags, 0, 0)))


def _win_root_at(ax: int, ay: int) -> int:
    h = WindowFromPoint(POINT(ax, ay))
    return (GetAncestor(h, _GA_ROOT) or 0) if h else 0


def _win_process_table() -> dict:
    """pid -> (parent pid, exe name) for every running process."""
    snap = CreateToolhelp32Snapshot(0x2, 0)  # TH32CS_SNAPPROCESS
    if not snap or snap == HANDLE(-1).value:
        return {}
    table = {}
    try:
        e = PROCESSENTRY32W(dwSize=ctypes.sizeof(PROCESSENTRY32W))
        ok = Process32FirstW(snap, ctypes.byref(e))
        while ok:
            table[e.th32ProcessID] = (e.th32ParentProcessID, e.szExeFile)
            ok = Process32NextW(snap, ctypes.byref(e))
    finally:
        CloseHandle(snap)
    return table


def _win_created(pid: int) -> int | None:
    h = OpenProcess(0x1000, False, pid)
    if not h:
        return None
    try:
        t = [ctypes.c_uint64() for _ in range(4)]
        return t[0].value if GetProcessTimes(h, *map(ctypes.byref, t)) else None
    finally:
        CloseHandle(h)


# the walk up from dx stops here: these own the desktop / other apps, not the agent
_CHAIN_STOP = {"explorer.exe", "services.exe", "wininit.exe", "winlogon.exe", "svchost.exe", "smss.exe",
               "userinit.exe", "sihost.exe"}


def _win_ancestor_pids() -> set:
    """pids of this process and its parents (python -> shell -> terminal / Claude / worker), up to explorer."""
    table, pids = _win_process_table(), set()
    pid, born = os.getpid(), _win_created(os.getpid())
    while pid and pid not in pids and pid in table and table[pid][1].lower() not in _CHAIN_STOP:
        pids.add(pid)
        parent = table[pid][0]
        pborn = _win_created(parent)
        if born is not None and pborn is not None and pborn > born:
            break  # the parent died and its pid was reused by a younger, unrelated process
        pid, born = parent, pborn
    return pids


_IL_DENIED = "denied"


def _win_integrity(pid: int | None):
    """Mandatory integrity level of a process (0x2000 medium, 0x3000 high/admin, ...); this process if pid is
    None; _IL_DENIED when Windows refuses to tell (elevated or protected process); None when unknown."""
    if pid is None:
        ph, own = GetCurrentProcess(), False
    else:
        ph, own = OpenProcess(0x1000, False, pid), True
        if not ph:
            return _IL_DENIED if ctypes.get_last_error() == 5 else None
    try:
        tok = HANDLE()
        if not OpenProcessToken(ph, 0x8, ctypes.byref(tok)):  # TOKEN_QUERY
            return _IL_DENIED if ctypes.get_last_error() == 5 else None
        try:
            buf, n = ctypes.create_string_buffer(256), DWORD()
            if not GetTokenInformation(tok, 25, buf, 256, ctypes.byref(n)):  # TokenIntegrityLevel
                return None
            sid = ctypes.c_void_p.from_buffer(buf).value  # TOKEN_MANDATORY_LABEL.Label.Sid
            count = GetSidSubAuthorityCount(sid).contents.value
            return GetSidSubAuthority(sid, count - 1).contents.value
        finally:
            CloseHandle(tok)
    finally:
        if own:
            CloseHandle(ph)


def _input_blocked(target, own) -> bool:
    """True when Windows (UIPI) would silently drop our input to a process at integrity `target`."""
    if target == _IL_DENIED:
        return True
    if target is None or own is None or own == _IL_DENIED:
        return False
    return target > own


# =============================================================================================== windows
def list_windows(include_minimized: bool = True) -> list:
    """Visible, titled, uncloaked top-level windows in z-order (topmost first)."""
    _need_backend()
    return _win_list_windows(include_minimized)


def refresh(win) -> dict:
    """Current info for a window dict (position, title, state); WindowError if it is gone."""
    _need_backend()
    h = _hwnd(win)
    if not IsWindow(h):
        raise WindowError(f"window '{_name(win)}' no longer exists; run: dx win list")
    return _win_info(h)


_ANCESTORS: set | None = None


def _is_own(w: dict) -> bool:
    """The agent's own console / terminal / Claude / worker window: never a target for a title or exe query.
    The `llm tui` window counts too: it is a terminal tab, not a parent process, and its title has the repo name."""
    global _ANCESTORS
    if _ANCESTORS is None:
        try:
            _ANCESTORS = _win_ancestor_pids()
        except OSError:
            _ANCESTORS = {os.getpid()}
    return (w["hwnd"] == (GetConsoleWindow() or 0) or w["pid"] in _ANCESTORS
            or w["title"].lower().startswith("llm tui"))


def find_window(query: str) -> dict:
    """Find one window by '#<hwnd>', 'pid:<n>', 'exe:<name>' or a title substring (case-insensitive).
    Best match first (exact title > z-order); other matches are in result['others']. Title and exe: queries
    skip the agent's own windows (its console and the processes that started it). result['ambiguous'] is True
    when a title substring (not an exact title) matched several windows."""
    _need_backend()
    q = (query or "").strip()
    if not q:
        raise WindowError("empty window query; use a title part, exe:<name>, pid:<n> or #<hwnd>")
    low = q.lower()
    if q.startswith("#"):
        try:
            h = int(q[1:], 0)
        except ValueError:
            raise WindowError(f"bad window handle '{q}'; use #123456 or #0x1e240") from None
        if not IsWindow(h):
            raise WindowError(f"no window with handle {q}; run: dx win list")
        return dict(_win_info(h), ambiguous=False)
    wins = list_windows(True)
    if low.startswith("pid:"):
        try:
            pid = int(q[4:].strip())
        except ValueError:
            raise WindowError(f"bad pid in '{q}'; use pid:1234") from None
        hits = [w for w in wins if w["pid"] == pid]
        what = f"process id {pid}"
    elif low.startswith("exe:"):
        exe = low[4:].strip()
        exe = exe if exe.endswith(".exe") else exe + ".exe"
        hits = [w for w in wins if w["process"].lower() == exe]
        what = f"program {exe}"
    else:
        hits = [w for w in wins if low in w["title"].lower()]
        what = f"title containing '{q}'"
    by_title = not low.startswith(("pid:", "exe:"))
    if not low.startswith("pid:"):
        mine = [w for w in hits if _is_own(w)]
        hits = [w for w in hits if not _is_own(w)]
        if mine and not hits:
            raise WindowError(f"'{q}' only matches the agent's own window ('{mine[0]['title'][:40]}'); "
                              "use a more specific title or #hwnd from: dx win list")
    if not hits:
        sample = ", ".join(f"'{w['title'][:40]}'" for w in wins[:8] if not _is_own(w))
        raise WindowError(f"no window with {what}; open windows: {sample or 'none'}; run: dx win list")
    order = {w["hwnd"]: i for i, w in enumerate(hits)}
    hits.sort(key=lambda w: (w["title"].lower() != low, order[w["hwnd"]]))  # never prefer the foreground
    best = dict(hits[0])
    best["ambiguous"] = by_title and len(hits) > 1 and best["title"].lower() != low
    if len(hits) > 1:
        best["others"] = [{"title": w["title"], "hwnd": w["hwnd"]} for w in hits[1:11]]
    return best


def wait_window(query: str, timeout: float = 15.0) -> dict:
    """Poll find_window until a match appears."""
    end = time.monotonic() + timeout
    while True:
        try:
            return find_window(query)
        except WindowError:
            if time.monotonic() >= end:
                raise WindowError(f"no window matching '{query}' appeared within {timeout:g}s; check that the "
                                  "program started (dx win list), or wait longer") from None
            time.sleep(0.25)


# =============================================================================================== capture
def _clip(region, W: int, H: int, what: str) -> tuple:
    try:
        x, y, w, h = (int(v) for v in region)
    except (TypeError, ValueError):
        raise WindowError(f"region must be (x, y, w, h); got {region!r}") from None
    x0, y0, x1, y1 = max(0, x), max(0, y), min(W, x + w), min(H, y + h)
    if x1 <= x0 or y1 <= y0:
        raise WindowError(f"region {tuple(region)} is outside the {what} ({W}x{H}); pick x, y inside it")
    return x0, y0, x1 - x0, y1 - y0


def _crop(bgra: bytes, W: int, x: int, y: int, w: int, h: int) -> bytes:
    if x == 0 and w == W:
        return bgra[y * W * 4:(y + h) * W * 4]
    return b"".join(bgra[((y + r) * W + x) * 4:((y + r) * W + x + w) * 4] for r in range(h))


def looks_flat(bgra: bytes, samples: int = 4096) -> bool:
    """True when a capture is one flat color (a window that has not drawn yet, or a black swapchain)."""
    n = len(bgra) // 4
    if not n:
        return True
    step = max(1, n // samples)
    colors = {bgra[i * 4:i * 4 + 3] for i in range(0, n, step)}
    return len(colors) <= 2


def capture_window(win, out_path: str, region: tuple | None = None) -> dict:
    """Screenshot a window (works when partly covered); region = (x, y, w, h) relative to its top-left.
    result['flat'] is True when the capture is one flat color."""
    _need_backend()
    info = refresh(win)
    if info["minimized"]:
        raise WindowError(f"'{_name(info)}' is minimized; run: dx win '{info['title']}' restore")
    W, H, data = _win_capture_window(info["hwnd"])
    x, y, w, h = _clip(region, W, H, "window") if region else (0, 0, W, H)
    if (w, h) != (W, H):
        data = _crop(data, W, x, y, w, h)
    save_png(out_path, w, h, data)
    return {"path": out_path, "w": w, "h": h, "flat": looks_flat(data)}


def list_monitors() -> list:
    """Monitors as dicts (x, y, w, h, primary), primary first; capture_screen(monitor=N) is 1-based."""
    _need_backend()
    return _win_monitors()


def capture_screen(out_path: str, monitor: int | None = None, region: tuple | None = None) -> dict:
    """Screenshot the whole virtual screen, monitor N (1-based, primary first), or a region in screen coords."""
    _need_backend()
    if monitor:
        mons = _win_monitors()
        if not 1 <= monitor <= len(mons):
            raise WindowError(f"no monitor {monitor}; this desktop has {len(mons)} (1 = primary)")
        m = mons[monitor - 1]
        bx, by, bw, bh = m["x"], m["y"], m["w"], m["h"]
    else:
        bx, by, bw, bh = _win_virtual_screen()
    if region:
        rx, ry, w, h = _clip((region[0] - bx, region[1] - by, region[2], region[3]), bw, bh, "screen area")
        x, y = bx + rx, by + ry
    else:
        x, y, w, h = bx, by, bw, bh
    save_png(out_path, w, h, _win_capture_screen(x, y, w, h))
    return {"path": out_path, "w": w, "h": h, "x": x, "y": y}


# =============================================================================================== PNG
def _png_chunk(tag: bytes, data: bytes) -> bytes:
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)


def _save_rgb_png(path: str, w: int, h: int, rgb: bytes):
    stride = w * 3
    raw = b"".join(b"\x00" + rgb[i:i + stride] for i in range(0, w * h * 3, stride))
    d = os.path.dirname(os.path.abspath(path))
    os.makedirs(d, exist_ok=True)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + _png_chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
                + _png_chunk(b"IDAT", zlib.compress(raw, 6)) + _png_chunk(b"IEND", b""))


def save_png(path: str, w: int, h: int, bgra_bytes: bytes):
    """Write top-down BGRA pixels (Windows DIB order) as an RGB PNG; pure Python."""
    n = w * h
    if len(bgra_bytes) < n * 4:
        raise ValueError(f"save_png: need {n * 4} bytes for {w}x{h}, got {len(bgra_bytes)}")
    src = bytes(bgra_bytes[:n * 4])
    rgb = bytearray(n * 3)
    rgb[0::3], rgb[1::3], rgb[2::3] = src[2::4], src[1::4], src[0::4]
    _save_rgb_png(path, w, h, rgb)


def _unfilter(data: bytes, w: int, h: int, bpp: int) -> bytearray:
    stride = w * bpp
    out = bytearray(stride * h)
    prev = bytearray(stride)
    pos = 0
    for y in range(h):
        ft, line = data[pos], bytearray(data[pos + 1:pos + 1 + stride])
        pos += 1 + stride
        if ft == 1:
            for i in range(bpp, stride):
                line[i] = (line[i] + line[i - bpp]) & 255
        elif ft == 2:
            line = bytearray(map(lambda a, b: (a + b) & 255, line, prev))
        elif ft == 3:
            for i in range(stride):
                left = line[i - bpp] if i >= bpp else 0
                line[i] = (line[i] + ((left + prev[i]) >> 1)) & 255
        elif ft == 4:
            for i in range(stride):
                a = line[i - bpp] if i >= bpp else 0
                b, c = prev[i], prev[i - bpp] if i >= bpp else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        out[y * stride:(y + 1) * stride] = line
        prev = line
    return out


def read_png(path: str) -> tuple:
    """Decode an 8-bit RGB/RGBA non-interlaced PNG -> (w, h, rgb bytes)."""
    with open(path, "rb") as f:
        blob = f.read()
    if blob[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"{path} is not a PNG file")
    pos, idat, w = 8, [], 0
    while pos + 8 <= len(blob):
        n, tag = struct.unpack(">I4s", blob[pos:pos + 8])
        body = blob[pos + 8:pos + 8 + n]
        if tag == b"IHDR":
            w, h, depth, ctype, _, _, inter = struct.unpack(">IIBBBBB", body)
            if depth != 8 or ctype not in (2, 6) or inter:
                raise ValueError(f"{path}: only 8-bit RGB/RGBA non-interlaced PNGs are supported")
        elif tag == b"IDAT":
            idat.append(body)
        elif tag == b"IEND":
            break
        pos += 12 + n
    if not w:
        raise ValueError(f"{path}: PNG has no IHDR chunk")
    bpp = 3 if ctype == 2 else 4
    data = zlib.decompress(b"".join(idat))
    stride = w * bpp
    if len(data) < (stride + 1) * h:
        raise ValueError(f"{path}: truncated PNG data")
    if all(data[i] == 0 for i in range(0, (stride + 1) * h, stride + 1)):
        px = b"".join(data[i + 1:i + 1 + stride] for i in range(0, (stride + 1) * h, stride + 1))
    else:
        px = bytes(_unfilter(data, w, h, bpp))
    if bpp == 4:
        rgb = bytearray(w * h * 3)
        rgb[0::3], rgb[1::3], rgb[2::3] = px[0::4], px[1::4], px[2::4]
        px = bytes(rgb)
    return w, h, px


def _box_int(rgb: bytes, w: int, h: int, k: int) -> tuple:
    """Average k x k blocks (integer factor), slice-based."""
    ow, oh, stride, add = w // k, h // k, w * 3, operator.add
    div = bytes(v // (k * k) for v in range(255 * k * k + 1))
    used = ow * k * 3
    out = bytearray(ow * oh * 3)
    for oy in range(oh):
        base = oy * k * stride
        acc = rgb[base:base + used]
        for i in range(1, k):
            acc = list(map(add, acc, rgb[base + i * stride:base + i * stride + used]))
        row = bytearray(ow * 3)
        for c in range(3):
            t = acc[c::3 * k]
            for i in range(1, k):
                t = list(map(add, t, acc[i * 3 + c::3 * k]))
            row[c::3] = bytes(map(div.__getitem__, t))
        out[oy * ow * 3:(oy + 1) * ow * 3] = row
    return bytes(out), ow, oh


def _pairs(n: int, nn: int) -> list:
    """For each of nn output samples, the first and last source sample it covers (area resample < 2x)."""
    res = []
    for j in range(nn):
        a = min(n - 1, j * n // nn)
        b = min(n - 1, max(a, -(-(j + 1) * n // nn) - 1))
        res.append((a, b))
    return res


def _pair_resample(rgb: bytes, w: int, h: int, nw: int, nh: int) -> bytes:
    stride, add, rshift = w * 3, operator.add, operator.rshift
    xp = _pairs(w, nw)
    g0 = operator.itemgetter(*[3 * a + c for a, _ in xp for c in range(3)])
    g1 = operator.itemgetter(*[3 * b + c for _, b in xp for c in range(3)])
    out = bytearray(nw * nh * 3)
    for j, (a, b) in enumerate(_pairs(h, nh)):
        ra = rgb[a * stride:(a + 1) * stride]
        if a != b:
            v, sh = list(map(add, ra, rgb[b * stride:(b + 1) * stride])), 2
        else:
            v, sh = ra, 1
        out[j * nw * 3:(j + 1) * nw * 3] = bytes(map(rshift, map(add, g0(v), g1(v)), repeat(sh)))
    return bytes(out)


def downscale_png_for_vision(path: str, max_side: int = 1280) -> tuple:
    """Write '<name>.vision.png' with the longest side <= max_side; returns (path, scale = new/original).
    A small image is returned as-is with scale 1.0. Multiply vision-model coordinates by 1/scale."""
    w, h, rgb = read_png(path)
    if max(w, h) <= max_side:
        return path, 1.0
    s = max_side / max(w, h)
    nw, nh = max(1, round(w * s)), max(1, round(h * s))
    k = min(w // nw, h // nh)
    cw, ch = w, h
    if k >= 2:
        rgb, cw, ch = _box_int(rgb, w, h, k)
    if (cw, ch) != (nw, nh):
        rgb = _pair_resample(rgb, cw, ch, nw, nh)
    out = os.path.splitext(path)[0] + ".vision.png"
    _save_rgb_png(out, nw, nh, rgb)
    return out, nw / w


# =============================================================================================== window actions
def _live(win) -> int:
    _need_backend()
    h = _hwnd(win)
    if not IsWindow(h):
        raise WindowError(f"window '{_name(win)}' no longer exists; run: dx win list")
    return h


def focus(win) -> bool:
    """Bring the window to the front (restoring it if minimized); True when it is the foreground window."""
    h = _live(win)
    if IsIconic(h):
        ShowWindow(h, _SW_RESTORE)

    def front() -> bool:
        if _win_foreground() != h:
            return False
        # Foreground is not on top: a window that a detached or WMI-started process opens can have the
        # keyboard focus and still lie under other windows, so clicks would land on those.
        SetWindowPos(h, None, 0, 0, 0, 0, _SWP_NOMOVE | _SWP_NOSIZE | _SWP_NOACTIVATE)
        return True

    for attempt in range(3):
        if front():
            return True
        _win_force_foreground(h, attempt)
        for _ in range(8):
            if front():
                return True
            time.sleep(0.03)
    return front()


def _settle(h: int, ms: int = 250) -> dict:
    time.sleep(ms / 1000)
    return _win_info(h)


def restore(win) -> dict:
    """Un-minimize / un-maximize; returns the refreshed window dict."""
    h = _live(win)
    ShowWindow(h, _SW_RESTORE)
    return _settle(h)


def minimize(win) -> dict:
    h = _live(win)
    ShowWindow(h, _SW_MINIMIZE)
    return _settle(h)


def maximize(win) -> dict:
    h = _live(win)
    ShowWindow(h, _SW_MAXIMIZE)
    return _settle(h)


def close(win, wait: float = 2.0) -> bool:
    """Ask the window to close (WM_CLOSE, like clicking X; never kills). True if it was gone within `wait` s;
    False usually means the app shows a 'save changes?' dialog - capture it and answer it."""
    h = _live(win)
    PostMessageW(h, _WM_CLOSE, 0, 0)
    end = time.monotonic() + wait
    while time.monotonic() < end:
        if not IsWindow(h) or not IsWindowVisible(h):
            return True
        time.sleep(0.05)
    return not IsWindow(h)


def _place(h: int):
    if IsIconic(h) or IsZoomed(h):
        ShowWindow(h, _SW_RESTORE)
        time.sleep(0.15)


def move(win, x: int, y: int) -> dict:
    """Move the window's top-left to screen point (x, y)."""
    h = _live(win)
    _place(h)
    SetWindowPos(h, None, int(x), int(y), 0, 0, _SWP_NOSIZE | _SWP_NOZORDER | _SWP_NOACTIVATE)
    return _settle(h, 100)


def resize(win, w: int, h: int) -> dict:
    """Set the window's outer size (same box as its screenshot)."""
    hw = _live(win)
    _place(hw)
    SetWindowPos(hw, None, 0, 0, int(w), int(h), _SWP_NOMOVE | _SWP_NOZORDER | _SWP_NOACTIVATE)
    return _settle(hw, 100)


# =============================================================================================== input
_EXTENDED_VK = {0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x2C, 0x2D, 0x2E, 0x5B, 0x5C, 0x5D, 0x6F, 0x90,
                0xA3, 0xA5}
_MODS = {"ctrl": 0x11, "control": 0x11, "shift": 0x10, "alt": 0x12, "win": 0x5B, "cmd": 0x5B, "super": 0x5B}
_KEYS = {"enter": 0x0D, "return": 0x0D, "tab": 0x09, "esc": 0x1B, "escape": 0x1B, "space": 0x20,
         "backspace": 0x08, "bksp": 0x08, "del": 0x2E, "delete": 0x2E, "ins": 0x2D, "insert": 0x2D,
         "home": 0x24, "end": 0x23, "pgup": 0x21, "pageup": 0x21, "pgdn": 0x22, "pagedown": 0x22,
         "up": 0x26, "down": 0x28, "left": 0x25, "right": 0x27, "capslock": 0x14, "printscreen": 0x2C,
         "prtsc": 0x2C, "apps": 0x5D, "menu": 0x5D, "pause": 0x13, "plus": 0xBB, "minus": 0xBD}
_KEYS.update({f"f{i}": 0x6F + i for i in range(1, 25)})
_KEY_HELP = "use names like ctrl+s, alt+f4, enter, tab, esc, f5, up, pgdn, del, backspace, space, win, a, 1"


def _parse_combo(combo: str) -> tuple:
    """'ctrl+shift+esc' -> ([0x11, 0x10], 0x1B); a modifier alone is the key itself."""
    s = (combo or "").strip().lower().replace(" ", "")
    if not s:
        raise WindowError("empty key combo; " + _KEY_HELP)
    parts = s.split("+")
    if parts[-1] == "" and len(parts) > 1:  # "ctrl++"
        parts = [p for p in parts if p] + ["+"]
    mods, keys = [], []
    for p in parts:
        (mods if p in _MODS else keys).append(p)
    if len(keys) > 1:
        raise WindowError(f"'{combo}' has more than one non-modifier key; send them one at a time")
    vks = [_MODS[m] for m in mods]
    if not keys:
        return vks[:-1], vks[-1]
    k = keys[0]
    if k in _KEYS:
        return vks, _KEYS[k]
    if len(k) == 1:
        if k.isascii() and k.isalnum():
            return vks, ord(k.upper())
        r = VkKeyScanW(k)
        if r != -1:
            shift = (r >> 8) & 0xFF
            extra = [v for bit, v in ((1, 0x10), (2, 0x11), (4, 0x12)) if shift & bit and v not in vks]
            return vks + extra, r & 0xFF
    raise WindowError(f"unknown key '{k}' in '{combo}'; " + _KEY_HELP)


_MOD_VKS = (0x10, 0x11, 0x12, 0x5B, 0x5C)  # Shift, Ctrl, Alt, LWin, RWin
MOD_WAIT = 1.5


def _wait_modifiers_up(timeout: float | None = None):
    """Our keys would combine with a modifier the user is physically holding: wait for release, else raise."""
    end = time.monotonic() + (MOD_WAIT if timeout is None else timeout)
    while any(GetAsyncKeyState(vk) & 0x8000 for vk in _MOD_VKS):
        if time.monotonic() >= end:
            raise WindowError("a modifier key is held down (Ctrl/Alt/Shift/Win); no input was sent - retry")
        time.sleep(0.05)


def _front_or_raise(win, h: int):
    """Last checks right before each SendInput batch."""
    _wait_modifiers_up()
    if not IsWindow(h) or _win_foreground() != h:
        raise WindowError(f"could not bring '{_name(win)}' to the front; no input was sent")


def _check_integrity(win, h: int):
    if _input_blocked(_win_integrity(_win_pid(h)), _win_integrity(None)):
        raise WindowError(f"'{_name(win)}' runs as administrator; Windows blocks input to it from this agent "
                          "- ask the user")


def _prepare_input(win) -> int:
    """Focus the target and verify; raise before any input is sent."""
    _need_backend()
    h = _hwnd(win)
    if IsWindow(h):
        _check_integrity(win, h)
    try:
        ok = IsWindow(h) and focus(h)
    except WindowError:
        ok = False
    if not ok:
        raise WindowError(f"could not bring '{_name(win)}' to the front; no input was sent")
    return h


def key(win, combo: str) -> None:
    """Press a key combo in the window: 'ctrl+s', 'alt+f4', 'enter', 'f5', 'shift+tab', 'a', ..."""
    mods, vk = _parse_combo(combo)
    h = _prepare_input(win)
    seq = [_key_input(m, False) for m in mods] + [_key_input(vk, False), _key_input(vk, True)]
    seq += [_key_input(m, True) for m in reversed(mods)]
    _front_or_raise(win, h)
    _win_send_input(seq)


def type_text(win, text: str) -> None:
    """Type text into the focused control of the window (any Unicode; '\\n' = Enter, '\\t' = Tab)."""
    h = _prepare_input(win)
    batch: list = []
    for ch in text.replace("\r\n", "\n").replace("\r", "\n"):
        if ch in "\n\t":
            vk = 0x0D if ch == "\n" else 0x09
            ev = [_key_input(vk, False), _key_input(vk, True)]
        else:
            raw = ch.encode("utf-16-le")
            units = struct.unpack(f"<{len(raw) // 2}H", raw)  # 2 units for a surrogate pair (emoji)
            ev = [_key_input(0, False, u, unicode=True) for u in units]
            ev += [_key_input(0, True, u, unicode=True) for u in units]
        if len(batch) + len(ev) > 48:  # a character's events never straddle two batches
            _front_or_raise(win, h)
            _win_send_input(batch)
            batch = []
        batch += ev
    if batch:
        _front_or_raise(win, h)
        _win_send_input(batch)
    time.sleep(0.02)


def _abs_point(win, h: int, x: int, y: int) -> tuple:
    wx, wy, ww, wh = _win_rect(h)
    if not (0 <= x < ww and 0 <= y < wh):
        raise WindowError(f"point ({x}, {y}) is outside '{_name(win)}' (size {ww}x{wh}); coordinates are "
                          "relative to the window's top-left, as in its screenshot")
    ax, ay = wx + int(x), wy + int(y)
    root = _win_root_at(ax, ay)
    if root != h:
        other = _win_title(root) if root else "nothing"
        raise WindowError(f"point ({x}, {y}) of '{_name(win)}' is covered by '{other}'; move or minimize "
                          "that window first; no input was sent")
    return ax, ay


def _norm(ax: int, ay: int) -> tuple:
    vx, vy, vw, vh = _win_virtual_screen()
    nx = min(65535, max(0, ((ax - vx) * 65536 + vw - 1) // vw))
    ny = min(65535, max(0, ((ay - vy) * 65536 + vh - 1) // vh))
    return nx, ny


def click(win, x: int, y: int, button: str = "left", double: bool = False) -> None:
    """Click at (x, y) relative to the window's top-left (screenshot pixels)."""
    if button not in _MOUSE_BUTTONS:
        raise WindowError(f"unknown mouse button '{button}'; use left, right or middle")
    h = _prepare_input(win)
    ax, ay = _abs_point(win, h, x, y)
    down, up = _MOUSE_BUTTONS[button]
    nx, ny = _norm(ax, ay)
    seq = [_mouse_input(_MOUSE_MOVE | _MOUSE_ABSOLUTE | _MOUSE_VIRTUALDESK, nx, ny)]
    seq += [_mouse_input(down), _mouse_input(up)] * (2 if double else 1)
    _front_or_raise(win, h)
    _win_send_input(seq)
    time.sleep(0.05)


def scroll(win, amount: int, x: int | None = None, y: int | None = None) -> None:
    """Mouse-wheel `amount` notches (positive = up) over (x, y), default the window's center."""
    h = _prepare_input(win)
    _, _, ww, wh = _win_rect(h)
    ax, ay = _abs_point(win, h, ww // 2 if x is None else x, wh // 2 if y is None else y)
    nx, ny = _norm(ax, ay)
    seq = [_mouse_input(_MOUSE_MOVE | _MOUSE_ABSOLUTE | _MOUSE_VIRTUALDESK, nx, ny),
           _mouse_input(_MOUSE_WHEEL, data=int(amount) * 120)]
    _front_or_raise(win, h)
    _win_send_input(seq)
    time.sleep(0.05)


# =============================================================================================== UI Automation
_UIA_HEAD = r"""
$ErrorActionPreference = 'Stop'; $ProgressPreference = 'SilentlyContinue'
[Console]::OutputEncoding = [Text.Encoding]::UTF8
try {
  Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes
  $AE = [System.Windows.Automation.AutomationElement]; $CT = [System.Windows.Automation.ControlType]
  $root = $AE::FromHandle([IntPtr]::new([long]__HWND__))
  $wr = $root.Current.BoundingRectangle
  $types = @($CT::Button, $CT::MenuItem, $CT::Edit, $CT::CheckBox, $CT::RadioButton, $CT::TabItem, $CT::ListItem,
             $CT::Hyperlink, $CT::ComboBox, $CT::TreeItem, $CT::SplitButton, $CT::Document, $CT::Pane)
  # Panes count only when they are native Win32 controls UIA failed to type (Tk, owner-drawn, subclassed)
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
"""

_UIA_CONTROLS = _UIA_HEAD + r"""
  $items = New-Object System.Collections.ArrayList
  $all = $root.FindAll([System.Windows.Automation.TreeScope]::Descendants, $typed)
  foreach ($e in $all) {
    if ($items.Count -ge __MAX__) { break }
    $i = Info $e
    if ($i.offscreen -or $i.w -le 0) { continue }
    if ($i.type -eq 'Pane') {
      # keep: focused; native controls; childless custom child windows (Tk entry, Scintilla, render views)
      if (-not $i.focused -and -not ($i.hwnd -and ($native -contains $i.cls -or
          $null -eq [System.Windows.Automation.TreeWalker]::RawViewWalker.GetFirstChild($e)))) { continue }
    } elseif (-not $i.name -and -not $i.focused -and @('Edit', 'ComboBox', 'Document') -notcontains $i.type) { continue }
    $null = $items.Add($i)
  }
  @{ win = @($wr.X, $wr.Y, $wr.Width, $wr.Height); total = $all.Count; items = $items.ToArray() } |
    ConvertTo-Json -Depth 4 -Compress
} catch { @{ error = $_.Exception.Message } | ConvertTo-Json -Compress }
"""

_UIA_PRESS = _UIA_HEAD + r"""
  $name = $env:DX_UIA_NAME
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
"""


def _win_uia(script: str, env_extra: dict | None = None, timeout: float = 30.0) -> dict:
    enc = base64.b64encode(script.encode("utf-16-le")).decode()
    env = dict(os.environ, **(env_extra or {}))
    try:
        r = subprocess.run(["powershell.exe", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
                            "-EncodedCommand", enc], capture_output=True, timeout=timeout, env=env,
                           stdin=subprocess.DEVNULL, creationflags=_NO_WINDOW)
    except FileNotFoundError:
        raise WindowError("powershell.exe not found, so UI Automation is unavailable; use capture + click") from None
    except subprocess.TimeoutExpired:
        raise WindowError(f"UI Automation timed out after {timeout:g}s (huge or hung UI); use capture_window "
                          "and click by coordinates instead") from None
    out = r.stdout.decode("utf-8", "replace").strip()
    line = next((ln for ln in reversed(out.splitlines()) if ln.startswith("{")), "")
    try:
        data = json.loads(line)
    except ValueError:
        err = (r.stderr.decode("utf-8", "replace").strip() or out or "no output")[-300:]
        raise WindowError(f"UI Automation failed ({err}); use capture_window and click by coordinates") from None
    if data.get("error") and data.get("error") != "nomatch":
        raise WindowError(f"UI Automation failed: {data['error'][:200]}; use capture_window + click instead")
    return data


def _uia_rel(data: dict, h: int, item: dict) -> dict:
    """Screen rect from UIA -> window-relative physical pixels (UIA may be DPI-virtualized; scale by window)."""
    wx, wy, ww, wh = _win_rect(h)
    ux, uy, uw, uh = (float(v) for v in data.get("win") or (wx, wy, ww, wh))
    sx = ww / uw if uw > 0 else 1.0
    sy = wh / uh if uh > 0 else 1.0
    return {"x": round((item["x"] - ux) * sx), "y": round((item["y"] - uy) * sy),
            "w": round(item["w"] * sx), "h": round(item["h"] * sy)}


_NATIVE_TYPES = {"edit": "Edit", "richedit20w": "Edit", "richedit50w": "Edit", "combobox": "ComboBox",
                 "listbox": "List", "syslistview32": "List", "systreeview32": "Tree", "systabcontrol32": "Tab",
                 "syslink": "Hyperlink", "msctls_trackbar32": "Slider", "static": "Text"}


def _native_type(cls: str, hwnd: int) -> str:
    """Control type of a Win32 control that UIA reported as a plain Pane (Tk, owner-drawn, subclassed)."""
    if cls.lower() != "button":
        return _NATIVE_TYPES.get(cls.lower(), "Pane")
    style = (GetWindowLongPtrW(hwnd, -16) & 0xF) if hwnd else 0  # GWL_STYLE, BS_TYPEMASK
    return {2: "CheckBox", 3: "CheckBox", 5: "CheckBox", 6: "CheckBox", 4: "RadioButton", 9: "RadioButton",
            7: "Group"}.get(style, "Button")


def controls(win, max_items: int = 150) -> list:
    """Interactive elements (buttons, menu items, edits, checkboxes, tabs, list items, links...) with
    window-relative rects: [{name, type, x, y, w, h, enabled}]; the element with keyboard focus (where typed
    text goes) is always listed and has focused=True, even when unnamed."""
    _need_backend()
    h = _live(win)
    data = _win_uia(_UIA_CONTROLS.replace("__HWND__", str(h)).replace("__MAX__", str(int(max_items))))
    items = data.get("items") or []
    if isinstance(items, dict):
        items = [items]
    out = []
    for it in items:
        typ = it.get("type") or ""
        if typ == "Pane" and it.get("hwnd"):
            typ = _native_type(it.get("cls") or "", int(it["hwnd"]))
        c = {"name": it.get("name") or "", "type": typ, **_uia_rel(data, h, it), "enabled": bool(it.get("enabled"))}
        if it.get("focused"):
            c["focused"] = True
        out.append(c)
    return out


def press(win, name: str, index: int = 0) -> dict:
    """Activate the element named `name` (exact, else contains; case-insensitive): Invoke, Toggle, Select or
    Expand; else focus + click its center. Returns {name, type, action, matches}."""
    _need_backend()
    h = _live(win)
    if not name:
        raise WindowError("press needs an element name; run controls() to list them")
    data = _win_uia(_UIA_PRESS.replace("__HWND__", str(h)).replace("__INDEX__", str(int(index))),
                    {"DX_UIA_NAME": name})
    names = data.get("names") or []
    names = [names] if isinstance(names, str) else names
    if data.get("error") == "nomatch":
        if names:
            raise WindowError(f"only {data.get('count')} element(s) named like '{name}' ({', '.join(names)}); "
                              f"index {index} is out of range")
        raise WindowError(f"no element named like '{name}' in '{_name(win)}'; run: dx win '{_name(win)}' "
                          "controls  (or capture it and click by coordinates)")
    item = data.get("item") or {}
    if item.get("type") == "Pane" and item.get("hwnd"):
        item["type"] = _native_type(item.get("cls") or "", int(item["hwnd"]))
    if data.get("action") == "click":
        r = _uia_rel(data, h, item)
        if r["w"] <= 0 or r["h"] <= 0:
            raise WindowError(f"'{item.get('name')}' has no on-screen area and no invoke action; scroll it into "
                              "view first")
        click(win, r["x"] + r["w"] // 2, r["y"] + r["h"] // 2)
    return {"name": item.get("name", ""), "type": item.get("type", ""), "action": data.get("action"),
            "matches": int(data.get("count") or 1)}
