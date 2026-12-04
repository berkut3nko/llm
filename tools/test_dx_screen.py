"""End-to-end test of `dx shot`, `dx win` and `dx docx` through the real CLI, against a throwaway Tk window.

  python -I tools/test_dx_screen.py

Only the test's own window ever receives input; it is closed at the end.
"""
import os
import subprocess
import sys
import tempfile
import time
import uuid
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DX = [sys.executable, "-I", os.path.join(ROOT, "harness", "dx.py")]
FAILS = []

APP = r'''
import sys, tkinter as tk
title, out = sys.argv[1], sys.argv[2]
r = tk.Tk(); r.title(title); r.geometry("420x220+120+120")
e = tk.Entry(r, width=30); e.pack(pady=10)
lab = tk.Label(r, text="idle"); lab.pack()
def pressed():
    lab.config(text="pressed")
    open(out, "w", encoding="utf-8").write(e.get())
b = tk.Button(r, text="Save it", command=pressed); b.pack(pady=10)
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


def dx(*args):
    r = subprocess.run([*DX, *args], capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=60)
    return r.returncode, (r.stdout + r.stderr).strip()


def main():
    tmp = tempfile.mkdtemp(prefix="dxscreen_")
    title = f"dx-cli-test {uuid.uuid4().hex[:6]}"
    out = os.path.join(tmp, "entry.txt")
    app = os.path.join(tmp, "app.py")
    open(app, "w", encoding="utf-8").write(APP)
    p = subprocess.Popen([sys.executable, "-I", app, title, out])
    try:
        rc, txt = dx("win", title, "wait", "--timeout", "10")
        check("wait finds the window", rc, 0)
        rc, txt = dx("shot", "--list")
        check("list shows it", title in txt, True)
        png = os.path.join(tmp, "shot.png")
        rc, txt = dx("shot", title, "--out", png)
        check("shot saves a PNG", (rc, os.path.isfile(png)), (0, True))
        rc, txt = dx("win", title, "type", "hello from dx")
        check("type", rc, 0)
        rc, txt = dx("win", title, "controls")
        check("controls lists the button", "Save it" in txt, True)
        rc, txt = dx("win", title, "press", "Save it")
        time.sleep(0.5)
        check("press by name runs the button", (rc, open(out, encoding="utf-8").read() if os.path.exists(out) else ""),
              (0, "hello from dx"))
        rc, txt = dx("win", title, "key", "ctrl+a", "backspace")
        check("key combos", rc, 0)
        doc = os.path.join(tmp, "report.docx")
        rc, txt = dx("docx", doc, "--heading", "Test window", "--text", "Typed text, then pressed Save.",
                     "--image", png, "--caption", "Figure 1: the test window", "--width-cm", "10")
        check("docx created with heading, text, image, caption", (rc, os.path.isfile(doc)), (0, True))
        with zipfile.ZipFile(doc) as z:
            body = z.read("word/document.xml").decode("utf-8")
            media = [n for n in z.namelist() if n.startswith("word/media/")]
        check("docx contains the text, caption and one image",
              ("Typed text" in body, "Figure 1" in body, len(media)), (True, True, 1))
        rc, txt = dx("docx", doc, "--markers")
        check("markers on a doc without markers", (rc, "no {{" in txt), (0, True))
        rc, txt = dx("docx", doc, "--at", "{{NOPE}}", "--text", "x")
        check("missing marker is a clear error", (rc != 0, "not found" in txt), (True, True))
        rc, txt = dx("win", "exe:surely-not-running-xyz.exe", "type", "x")
        check("unknown window: error, nothing typed", (rc != 0, "no window" in txt), (True, True))
        rc, txt = dx("win", title, "close")
        p.wait(timeout=10)
        check("close ends the app", p.poll() is not None, True)
    finally:
        if p.poll() is None:
            p.kill()
        import shutil
        shutil.rmtree(tmp, ignore_errors=True)
    print(f"\n{len(FAILS)} failure(s)" + (": " + ", ".join(FAILS) if FAILS else ""))
    sys.exit(1 if FAILS else 0)


if __name__ == "__main__":
    main()
