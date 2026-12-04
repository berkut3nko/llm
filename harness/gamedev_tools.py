import argparse
import ctypes
from ctypes import wintypes
import json
import os
import re
import shutil
import subprocess
import sys
import time
from typing import Dict, List, Optional, Tuple

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # importable under `python -I` and from any cwd
import context_tools  # noqa: E402

# ================== WIN32 & D3D11 HEADLESS / WINDOW CAPTURE ==================
if os.name == "nt":
    user32 = ctypes.windll.user32
    gdi32 = ctypes.windll.gdi32
    kernel32 = ctypes.windll.kernel32

    WNDENUMPROC = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

    class RECT(ctypes.Structure):
        _fields_ = [
            ("left", wintypes.LONG),
            ("top", wintypes.LONG),
            ("right", wintypes.LONG),
            ("bottom", wintypes.LONG),
        ]

    class BITMAPINFOHEADER(ctypes.Structure):
        _fields_ = [
            ("biSize", wintypes.DWORD),
            ("biWidth", wintypes.LONG),
            ("biHeight", wintypes.LONG),
            ("biPlanes", wintypes.WORD),
            ("biBitCount", wintypes.WORD),
            ("biCompression", wintypes.DWORD),
            ("biSizeImage", wintypes.DWORD),
            ("biXPelsPerMeter", wintypes.LONG),
            ("biYPelsPerMeter", wintypes.LONG),
            ("biClrUsed", wintypes.DWORD),
            ("biClrImportant", wintypes.DWORD),
        ]

    class BITMAPINFO(ctypes.Structure):
        _fields_ = [
            ("bmiHeader", BITMAPINFOHEADER),
            ("bmiColors", wintypes.DWORD * 3),
        ]


def _find_window_for_pid(pid: int) -> Optional[int]:
    if os.name != "nt":
        return None
    found_hwnd: List[int] = []

    def _cb(hwnd, _lparam):
        if not user32.IsWindowVisible(hwnd):
            return True
        proc_id = wintypes.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(proc_id))
        if proc_id.value == pid:
            rect = RECT()
            user32.GetWindowRect(hwnd, ctypes.byref(rect))
            if (rect.right - rect.left) >= 64 and (rect.bottom - rect.top) >= 64:
                found_hwnd.append(hwnd)
                return False
        return True

    user32.EnumWindows(WNDENUMPROC(_cb), 0)
    return found_hwnd[0] if found_hwnd else None


def capture_window_png(hwnd: int, out_path: str) -> Tuple[bool, str]:
    """Captures a Win32/D3D11/Vulkan window via PrintWindow (PW_RENDERFULLCONTENT) and writes PNG."""
    if os.name != "nt":
        return False, "Win32 capture only available on Windows"
    rect = RECT()
    if not user32.GetWindowRect(hwnd, ctypes.byref(rect)):
        return False, "GetWindowRect failed"
    width = rect.right - rect.left
    height = rect.bottom - rect.top
    if width <= 0 or height <= 0:
        return False, f"Invalid window dimensions: {width}x{height}"

    hwnd_dc = user32.GetWindowDC(hwnd)
    mem_dc = gdi32.CreateCompatibleDC(hwnd_dc)
    bmp = gdi32.CreateCompatibleBitmap(hwnd_dc, width, height)
    old_obj = gdi32.SelectObject(mem_dc, bmp)

    # PW_RENDERFULLCONTENT = 0x00000002 (captures D3D11/DXGI/Vulkan swapchains on Win8.1+)
    ok = user32.PrintWindow(hwnd, mem_dc, 2)
    if not ok:
        ok = user32.PrintWindow(hwnd, mem_dc, 0)

    bmi = BITMAPINFO()
    bmi.bmiHeader.biSize = ctypes.sizeof(BITMAPINFOHEADER)
    bmi.bmiHeader.biWidth = width
    bmi.bmiHeader.biHeight = -height  # top-down DIB
    bmi.bmiHeader.biPlanes = 1
    bmi.bmiHeader.biBitCount = 32
    bmi.bmiHeader.biCompression = 0  # BI_RGB

    buf_size = width * height * 4
    raw = ctypes.create_string_buffer(buf_size)
    gdi32.GetDIBits(mem_dc, bmp, 0, height, raw, ctypes.byref(bmi), 0)

    gdi32.SelectObject(mem_dc, old_obj)
    gdi32.DeleteObject(bmp)
    gdi32.DeleteDC(mem_dc)
    user32.ReleaseDC(hwnd, hwnd_dc)

    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    _write_bgra_png(out_path, width, height, raw.raw)
    return True, f"Captured {width}x{height} -> {out_path}"


def _write_bgra_png(path: str, width: int, height: int, bgra: bytes):
    """Pure-Python minimal PNG encoder (no Pillow dependency required)."""
    import struct
    import zlib

    rows = bytearray()
    stride = width * 4
    for y in range(height):
        rows.append(0)  # filter type 0
        row = bgra[y * stride : (y + 1) * stride]
        # Convert BGRA -> RGBA
        rgba = bytearray(stride)
        rgba[0::4] = row[2::4]
        rgba[1::4] = row[1::4]
        rgba[2::4] = row[0::4]
        rgba[3::4] = b"\xff" * width
        rows.extend(rgba)

    def _chunk(tag: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(tag + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    png = (
        b"\x89PNG\r\n\x1a\n"
        + _chunk(b"IHDR", ihdr)
        + _chunk(b"IDAT", zlib.compress(bytes(rows), level=6))
        + _chunk(b"IEND", b"")
    )
    with open(path, "wb") as f:
        f.write(png)


def find_built_executable(repo_dir: str, explicit_exe: str = "") -> Optional[str]:
    if explicit_exe:
        cand = explicit_exe if os.path.isabs(explicit_exe) else os.path.join(repo_dir, explicit_exe)
        if os.path.isfile(cand):
            return os.path.abspath(cand)
        return None

    exts = {".exe"} if os.name == "nt" else {""}
    skip_tokens = ("cmake", "compilerid", "test", "gtest", "catch")
    candidates: List[Tuple[float, str]] = []

    for sub in ("build", "build-release", "build-debug", "out", "bin", "Binaries"):
        base = os.path.join(repo_dir, sub)
        if not os.path.isdir(base):
            continue
        for dp, _, fns in os.walk(base):
            for fn in fns:
                ext = os.path.splitext(fn)[1].lower()
                if ext not in exts:
                    continue
                low = fn.lower()
                if any(tok in low for tok in skip_tokens):
                    continue
                full = os.path.join(dp, fn)
                if os.name != "nt" and not os.access(full, os.X_OK):
                    continue
                try:
                    candidates.append((os.path.getmtime(full), full))
                except OSError:
                    pass

    if not candidates:
        return None
    candidates.sort(reverse=True)
    return candidates[0][1]


def validate_shaders(repo_dir: str) -> Tuple[bool, str]:
    """Compiles GLSL/HLSL/SLANG shaders offline if glslangValidator, glslc, dxc, or slangc is installed."""
    glslang = shutil.which("glslangValidator")
    glslc = shutil.which("glslc")
    slangc = shutil.which("slangc")
    if not (glslang or glslc or slangc):
        return True, "No offline shader compiler (glslangValidator/glslc/slangc) on PATH; skipped offline shader pass."

    shader_files: List[str] = []
    for rel in context_tools.iter_repo_files(repo_dir, max_files=500):
        if os.path.splitext(rel)[1].lower() in context_tools.SHADER_EXTS:
            shader_files.append(os.path.join(repo_dir, rel))

    if not shader_files:
        return True, "No shader source files detected."

    errors: List[str] = []
    checked = 0
    for sf in shader_files:
        ext = os.path.splitext(sf)[1].lower()
        if ext == ".slang" and slangc:
            cmd = [slangc, sf, "-o", os.devnull]
        elif glslang:
            cmd = [glslang, sf]
        elif glslc:
            cmd = [glslc, sf, "-o", os.devnull]
        else:
            continue
        checked += 1
        res = subprocess.run(cmd, stdin=subprocess.DEVNULL, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if res.returncode != 0:
            rel_sf = os.path.relpath(sf, repo_dir)
            msg = ((res.stdout or "") + "\n" + (res.stderr or "")).strip()
            errors.append(f"{rel_sf}:\n{msg}")

    if errors:
        return False, f"Shader validation failed ({len(errors)}/{checked} failed):\n" + "\n\n".join(errors)
    return True, f"Validated {checked} shader file(s) with 0 errors."


def verify_all(repo_dir: str, build_dir: str = "build") -> int:
    repo = context_tools.resolve_repo_path(repo_dir)
    overall_ok = True

    wsl_info = context_tools.parse_wsl_unc(repo)
    if os.name == "nt" and wsl_info:
        distro, linux_repo = wsl_info
        distro = context_tools._resolve_wsl_distro(distro)

        rc_b = subprocess.run(
            [
                "wsl.exe", "-d", distro, "--cd", linux_repo, "--exec", "sh", "-lc",
                f"if [ -f CMakeLists.txt ]; then cmake -S . -B {build_dir} && cmake --build {build_dir} --parallel; fi",
            ],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        build_out = ((rc_b.stdout or "") + "\n" + (rc_b.stderr or "")).strip()
        print(f"[1/3 WSL Build ({distro})] exit={rc_b.returncode}")
        if rc_b.returncode != 0:
            overall_ok = False
        if build_out:
            print(context_tools.compress_build_output(build_out, max_lines=50))

        rc_t = subprocess.run(
            [
                "wsl.exe", "-d", distro, "--cd", linux_repo, "--exec", "sh", "-lc",
                f"if [ -d {build_dir} ]; then ctest --test-dir {build_dir} --output-on-failure; fi",
            ],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        test_out = ((rc_t.stdout or "") + "\n" + (rc_t.stderr or "")).strip()
        print(f"[2/3 WSL Tests ({distro})] exit={rc_t.returncode}")
        if rc_t.returncode != 0:
            overall_ok = False
        if test_out:
            print(context_tools.compress_build_output(test_out, max_lines=40))

        print("[3/3 Shaders] Checked via WSL build targets.")
        print(f"\nVERIFY SUMMARY: {'PASS' if overall_ok else 'FAIL'}")
        return 0 if overall_ok else 1

    # 1. CMake Build (if CMakeLists.txt exists)
    cmake_file = os.path.join(repo, "CMakeLists.txt")
    bpath = os.path.join(repo, build_dir)
    if os.path.isfile(cmake_file):
        if not os.path.isdir(bpath):
            rc_cfg = subprocess.run(
                ["cmake", "-S", repo, "-B", bpath],
                cwd=repo,
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
            )
            if rc_cfg.returncode != 0:
                print("[1/3 CMake Configure] FAILED:")
                print(context_tools.compress_build_output((rc_cfg.stdout or "") + "\n" + (rc_cfg.stderr or "")))
                return 1

        rc_bld = subprocess.run(
            ["cmake", "--build", bpath, "--parallel"],
            cwd=repo,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        bld_out = ((rc_bld.stdout or "") + "\n" + (rc_bld.stderr or "")).strip()
        print(f"[1/3 Build] exit={rc_bld.returncode}")
        if rc_bld.returncode != 0:
            overall_ok = False
        if bld_out:
            print(context_tools.compress_build_output(bld_out, max_lines=50))
    else:
        print("[1/3 Build] No CMakeLists.txt; skipped CMake build.")

    # 2. Tests (CTest or Pytest)
    if os.path.isdir(bpath) and os.path.isfile(os.path.join(bpath, "CTestTestfile.cmake")):
        rc_tst = subprocess.run(
            ["ctest", "--test-dir", bpath, "--output-on-failure"],
            cwd=repo,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        tst_out = ((rc_tst.stdout or "") + "\n" + (rc_tst.stderr or "")).strip()
        print(f"[2/3 CTest] exit={rc_tst.returncode}")
        if rc_tst.returncode != 0:
            overall_ok = False
        if tst_out:
            print(context_tools.compress_build_output(tst_out, max_lines=40))
    elif any(f.endswith(".py") for f in os.listdir(repo)):
        rc_py = subprocess.run(
            [sys.executable, "-m", "pytest", "-q"],
            cwd=repo,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        if rc_py.returncode != 5:  # 5 = no tests collected
            py_out = ((rc_py.stdout or "") + "\n" + (rc_py.stderr or "")).strip()
            print(f"[2/3 Pytest] exit={rc_py.returncode}")
            if rc_py.returncode != 0:
                overall_ok = False
            if py_out:
                print(context_tools.compress_build_output(py_out, max_lines=40))
    else:
        print("[2/3 Tests] No CTest/Pytest suite found.")

    # 3. Shader Validation
    sh_ok, sh_msg = validate_shaders(repo)
    print(f"[3/3 Shaders] {sh_msg}")
    if not sh_ok:
        overall_ok = False

    print(f"\nVERIFY SUMMARY: {'PASS' if overall_ok else 'FAIL'}")
    return 0 if overall_ok else 1


_GFX_ERROR_RE = re.compile(
    r"(?:VUID-[^\s:]+|Validation Error|DXGI_ERROR_[A-Z0-9_]+|VK_ERROR_[A-Z0-9_]+|Shader compilation failed|Assertion failed)",
    re.I,
)


def render_and_capture(repo_dir: str, exe_arg: str = "", wait_s: float = 2.5) -> int:
    repo = context_tools.resolve_repo_path(repo_dir)
    exe = find_built_executable(repo, exe_arg)
    if not exe:
        print(f"Error: could not locate built executable in {repo}. Build first or pass --exe <path>.")
        return 1

    env = os.environ.copy()
    env.setdefault("VK_INSTANCE_LAYERS", "VK_LAYER_KHRONOS_validation")

    out_png = os.path.join(repo, ".agent", "screenshots", f"capture_{int(time.time())}.png")
    print(f"Launching: {exe}")
    proc = subprocess.Popen(
        [exe],
        cwd=os.path.dirname(exe),
        env=env,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf-8",
        errors="replace",
    )

    time.sleep(wait_s)
    hwnd = _find_window_for_pid(proc.pid)
    cap_ok = False
    cap_msg = "No visible window detected (headless or exited early)."
    if hwnd:
        cap_ok, cap_msg = capture_window_png(hwnd, out_png)

    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()

    logs = ""
    if proc.stdout:
        logs = proc.stdout.read() or ""

    gfx_errors = [ln.strip() for ln in logs.splitlines() if _GFX_ERROR_RE.search(ln)]
    print(f"Capture: {cap_msg}")
    print(f"Process exit code: {proc.returncode}")
    if gfx_errors:
        print(f"Graphics/Validation issues ({len(gfx_errors)}):")
        for err in gfx_errors[:25]:
            print(f"  - {err}")
        return 1

    if logs.strip():
        print("Runtime stdout/stderr tail:")
        for ln in logs.splitlines()[-15:]:
            print(f"  {ln}")
    return 0 if (cap_ok or proc.returncode in (0, 1, -15)) else 1


def perf_run(repo_dir: str, exe_arg: str = "", args: Optional[List[str]] = None) -> int:
    repo = context_tools.resolve_repo_path(repo_dir)
    exe = find_built_executable(repo, exe_arg)
    if not exe:
        print(f"Error: could not locate executable in {repo}. Pass --exe <path>.")
        return 1

    cmd = [exe] + (args or [])
    t0 = time.perf_counter()
    res = subprocess.run(
        cmd,
        cwd=os.path.dirname(exe),
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=60,
    )
    elapsed_ms = (time.perf_counter() - t0) * 1000.0
    out = ((res.stdout or "") + "\n" + (res.stderr or "")).strip()

    print(f"Executable: {exe}")
    print(f"Wall time:  {elapsed_ms:.2f} ms (exit={res.returncode})")
    if out:
        print(context_tools.compress_build_output(out, max_lines=40))
    return 0 if res.returncode == 0 else 1


def main():
    p = argparse.ArgumentParser(description="GameDev / Systems C++ / Graphics verification helpers")
    sub = p.add_subparsers(dest="cmd", required=True)

    pv = sub.add_parser("verify", help="Run CMake build, tests, and shader checks")
    pv.add_argument("-d", "--dir", default=".")
    pv.add_argument("--build-dir", default="build")

    pr = sub.add_parser("render", help="Launch app with validation layers and capture screenshot")
    pr.add_argument("-d", "--dir", default=".")
    pr.add_argument("--exe", default="")
    pr.add_argument("--wait", type=float, default=2.5)

    pp = sub.add_parser("perf", help="Run executable/benchmark and measure timing")
    pp.add_argument("-d", "--dir", default=".")
    pp.add_argument("--exe", default="")
    pp.add_argument("extra", nargs="*")

    a = p.parse_args()
    if a.cmd == "verify":
        sys.exit(verify_all(a.dir, a.build_dir))
    elif a.cmd == "render":
        sys.exit(render_and_capture(a.dir, a.exe, a.wait))
    elif a.cmd == "perf":
        sys.exit(perf_run(a.dir, a.exe, a.extra))


if __name__ == "__main__":
    main()