"""End-to-end test of the native `llm shot`, `win`, `launch`, `perf` and `x` against a throwaway Tk window.

  python -I tools/test_native_screen.py

Only the test's own windows receive input; they are closed at the end. The native captures are compared pixel by
pixel with the Python harness's captures of the same window.
"""
import os
import subprocess
import sys
import tempfile
import time
import uuid

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "harness"))
import screen  # noqa: E402  (the Python harness: the reference)

LLM = os.path.join(ROOT, "native", "build", "dev", "llm.exe" if os.name == "nt" else "llm")
DX = [sys.executable, "-I", os.path.join(ROOT, "harness", "dx.py")]
FAILS = []

APP = r'''
import ctypes, sys, tkinter as tk
ctypes.windll.user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))  # no bitmap scaling: pixels as captured
title, out = sys.argv[1], sys.argv[2]
r = tk.Tk(); r.title(title); r.geometry("420x260+160+160")
e = tk.Entry(r, width=30, insertofftime=0); e.pack(pady=10)  # a caret that does not blink: captures stay equal
lab = tk.Label(r, text="idle"); lab.pack()
def pressed():
    lab.config(text="pressed")
    open(out, "w", encoding="utf-8").write(e.get())
b = tk.Button(r, text="Save it", command=pressed); b.pack(pady=10)
c = tk.Canvas(r, width=200, height=60, bg="#204080"); c.pack()
c.create_rectangle(10, 10, 90, 50, fill="#e0a020")
def clicked(ev):
    open(out + ".click", "w").write(f"{ev.x},{ev.y}")
c.bind("<Button-1>", clicked)
r.update()
import ctypes
ctypes.windll.user32.SetWindowTextW(int(b.winfo_id()), "Save it")
e.focus_set()
r.mainloop()
'''


def check(name, got, want):
    if got != want:
        FAILS.append(name)
        print(f"FAIL {name}: got {got!r}, want {want!r}")
    else:
        print(f"ok   {name}")


def llm(*args, timeout=60):
    r = subprocess.run([LLM, *args], capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=timeout)
    return r.returncode, (r.stdout + r.stderr).strip()


def dx(*args):
    r = subprocess.run([*DX, *args], capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=60)
    return r.returncode, (r.stdout + r.stderr).strip()


def wait_file(path, timeout=5.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if os.path.exists(path) and os.path.getsize(path):
            time.sleep(0.1)
            return open(path, encoding="utf-8").read()
        time.sleep(0.1)
    return ""


def main():
    if not os.path.isfile(LLM):
        sys.exit(f"build native llm first: {LLM}")
    tmp = tempfile.mkdtemp(prefix="llmscreen_")
    title = f"llm-native-test {uuid.uuid4().hex[:6]}"
    out = os.path.join(tmp, "entry.txt")
    app = os.path.join(tmp, "app.py")
    open(app, "w", encoding="utf-8").write(APP)
    p = subprocess.Popen([sys.executable, "-I", app, title, out])
    launched = None
    try:
        rc, txt = llm("win", title, "wait", "--timeout", "10")
        check("wait finds the window", (rc, "found #" in txt), (0, True))
        rc, txt = llm("win", "list")
        check("list shows it", title in txt, True)
        rc, txt = llm("win", "llm-native-test-no-such-window", "focus")
        check("an unknown title fails with the window list", (rc, "no window with title" in txt), (1, True))

        # The window is moved and resized first, so both captures see the same still window.
        rc, _ = llm("win", title, "move", "200", "180")
        check("move", rc, 0)
        rc, _ = llm("win", title, "resize", "440", "280")
        check("resize", rc, 0)
        info = screen.find_window(title)
        check("move and resize took effect", (info["x"], info["y"], info["w"], info["h"]), (200, 180, 440, 280))

        png, ref = os.path.join(tmp, "native.png"), os.path.join(tmp, "python.png")
        rc, txt = llm("shot", title, "--out", png)
        check("shot saves a PNG", (rc, os.path.isfile(png), "(440x280)" in txt), (0, True, True))
        dx("shot", title, "--out", ref)
        w1, h1, px1 = screen.read_png(png)
        w2, h2, px2 = screen.read_png(ref)
        same = sum(a == b for a, b in zip(px1, px2)) / max(1, len(px2))
        check("native capture equals the Python capture", ((w1, h1), (w2, h2), same > 0.999), ((440, 280), (440, 280), True))

        part = os.path.join(tmp, "part.png")
        rc, txt = llm("shot", title, "--region", "10,20,100,50", "--out", part)
        check("region capture", (rc, screen.read_png(part)[:2] if rc == 0 else None), (0, (100, 50)))
        rc, txt = llm("shot", title, "--region", "900,900,10,10", "--out", part)
        check("a region outside the window fails", (rc, "outside" in txt), (1, True))

        # A covering window does not change the capture: PrintWindow reads the window itself.
        cover = subprocess.Popen([sys.executable, "-I", "-c",
                                  "import tkinter as tk; r=tk.Tk(); r.title('cover " + title + "'); "
                                  "r.geometry('300x300+220+200'); r.attributes('-topmost', True); r.mainloop()"])
        try:
            llm("win", "cover " + title, "wait", "--timeout", "10")
            time.sleep(1)  # the title bar turns inactive when the cover takes the focus
            covered, covered_ref = os.path.join(tmp, "covered.png"), os.path.join(tmp, "covered-python.png")
            rc, _ = llm("shot", title, "--out", covered)
            dx("shot", title, "--out", covered_ref)
            _, _, px3 = screen.read_png(covered)
            _, _, px4 = screen.read_png(covered_ref)
            same = sum(a == b for a, b in zip(px3, px4)) / max(1, len(px4))
            # The cover sits on the canvas: its blue and the orange rectangle must still be in the capture.
            colors = {tuple(px3[i:i + 3]) for i in range(0, len(px3), 3)}
            check("a covered window is captured whole, as Python does",
                  (rc, same > 0.999 or f"{same:.4f}", (0x20, 0x40, 0x80) in colors, (0xe0, 0xa0, 0x20) in colors), (0, True, True, True))
        finally:
            cover.terminate()
            cover.wait(5)

        rc, txt = llm("win", title, "type", "hello from native")
        check("type", rc, 0)
        rc, txt = llm("win", title, "controls")
        check("controls lists the button", (rc, "Save it" in txt), (0, True))
        rc, txt = llm("win", title, "press", "Save it")
        check("press by name runs the button", (rc, wait_file(out)), (0, "hello from native"))
        os.remove(out)
        rc, _ = llm("win", title, "key", "ctrl+a", "backspace")
        check("key combos", rc, 0)
        rc, _ = llm("win", title, "type", "--escapes", "a\\tb")
        check("type with --escapes", rc, 0)
        llm("win", title, "press", "Save it")
        check("the typed text reached the entry", wait_file(out), "a")  # the tab moved the focus to the button

        # The rectangle at canvas point 10,10 has a 1-pixel outline, so its first orange pixel is at 11,11.
        orange = next((i // 3 for i in range(0, len(px1), 3) if tuple(px1[i:i + 3]) == (0xe0, 0xa0, 0x20)), None)
        check("the capture shows the canvas rectangle", orange is not None, True)
        if orange is not None:
            ox, oy = orange % w1, orange // w1
            rc, txt = llm("win", title, "click", str(ox + 19), str(oy + 9))
            check("click lands at the window point", (rc, wait_file(out + ".click")), (0, "30,20"))
        rc, txt = llm("win", title, "click", "5000", "5")
        check("a click outside the window fails", (rc, "outside" in txt), (1, True))
        rc, _ = llm("win", title, "scroll", "-2")
        check("scroll", rc, 0)

        rc, _ = llm("win", title, "minimize")
        check("minimize", (rc, screen.find_window(title)["minimized"]), (0, True))
        rc, txt = llm("shot", title, "--out", part)
        check("a minimized window is not captured", (rc, "minimized" in txt), (1, True))
        rc, _ = llm("win", title, "restore")
        check("restore", (rc, screen.find_window(title)["minimized"]), (0, False))

        # launch: detached, found by pid, moved to the second monitor when there is one.
        pyw = os.path.join(os.path.dirname(sys.executable), "pythonw.exe")
        title2 = title + " launched"
        rc, txt = llm("launch", pyw, "-d", tmp, "--wait", "15", "--shot", "launched.png", "--settle", "1",
                      "--", "-I", app, title2, out + ".2", timeout=60)
        check("launch finds the window and saves a shot",
              (rc, "started " in txt, "window #" in txt, os.path.isfile(os.path.join(tmp, "launched.png"))), (0, True, True, True))
        launched = title2
        if len(screen.list_monitors()) > 1:
            m = screen.list_monitors()[1]
            w = screen.find_window(title2)
            check("launch puts the window on monitor 2", m["x"] <= w["x"] < m["x"] + m["w"], True)
        rc, txt = llm("launch", "no-such-program.exe", "-d", tmp)
        check("launch of a missing program fails", (rc, "no program" in txt), (1, True))
        rc, txt = llm("win", title2, "close")
        check("close the launched window", (rc, "close:" in txt), (0, True))
        launched = None

        rc, txt = llm("x", "-d", tmp, "--", "echo", "hello-x")
        check("x runs a command in the repo", (rc, "hello-x" in txt, tmp in txt), (0, True, True))
        rc, txt = llm("x", "-d", tmp, "--", "cmd", "/c", "exit 3")
        check("x returns the command's exit code", rc, 3)
        rc, txt = llm("perf", "--exe", sys.executable, "-d", tmp, "--", "-c", "print('perf-ok')")
        check("perf runs and times the program", (rc, "Wall time:" in txt, "perf-ok" in txt), (0, True, True))

        rc, txt = llm("shot", "--monitor", "1", "--region", "0,0,64,32", "--out", part)
        check("screen region capture", (rc, screen.read_png(part)[:2] if rc == 0 else None), (0, (64, 32)))
        rc, txt = llm("shot", "--monitor", "9")
        check("a missing monitor fails", (rc, "no monitor 9" in txt), (1, True))

        rc, txt = llm("win", title, "close")
        check("close", rc, 0)
        try:
            p.wait(5)
            check("the window's program ended", p.returncode is not None, True)
        except subprocess.TimeoutExpired:
            check("the window's program ended", False, True)
    finally:
        if launched:
            try:
                screen.close(screen.find_window(launched))
            except screen.WindowError:
                pass
        if p.poll() is None:
            p.terminate()
    print(f"\n{'FAILED: ' + ', '.join(FAILS) if FAILS else 'all passed'}")
    sys.exit(1 if FAILS else 0)


if __name__ == "__main__":
    main()
