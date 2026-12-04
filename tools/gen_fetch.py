"""Download the generator toolchain (ComfyUI Intel portable + models) listed in tools/gen_models.json.

  python -I tools/gen_fetch.py [--root C:/AI] [--only trellis2,flux3-klein] [--skip-comfyui]

Resumable (HTTP Range), checks sizes, skips finished files, uses the Hugging Face token from `hf auth login` for gated
repos. Layout: <root>/ComfyUI_windows_portable/ComfyUI/models/<dest> for ComfyUI models, <root>/tts/<name> for TTS.
"""
import argparse
import json
import os
import subprocess
import sys
import time
import urllib.error
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))


def hf_token() -> str | None:
    for p in (os.environ.get("HF_TOKEN_PATH"), os.path.join(os.path.expanduser("~"), ".cache", "huggingface", "token")):
        if p and os.path.isfile(p):
            return open(p, encoding="utf-8").read().strip() or None
    return os.environ.get("HF_TOKEN")


SEGMENTS = 4           # parallel ranges per large file (CDNs throttle each connection)
SEGMENT_MIN = 256 << 20


def _range_fetch(url: str, path: str, start: int, end: int, token: str | None) -> bool:
    """Downloads bytes [start, end) into path, resuming from what path already holds."""
    for attempt in range(1, 8):
        have = os.path.getsize(path) if os.path.exists(path) else 0
        if have >= end - start:
            return True
        req = urllib.request.Request(url, headers={"User-Agent": "gen-fetch/1.0",
                                                   "Range": f"bytes={start + have}-{end - 1}"})
        if token and "huggingface.co" in url:
            req.add_header("Authorization", f"Bearer {token}")
        try:
            with urllib.request.urlopen(req, timeout=60) as r:
                if r.status != 206:
                    raise OSError(f"server ignored Range (HTTP {r.status})")
                with open(path, "ab") as f:
                    while True:
                        chunk = r.read(4 << 20)
                        if not chunk:
                            break
                        f.write(chunk)
        except urllib.error.HTTPError as ex:
            if ex.code in (401, 403):
                return False
            time.sleep(3 * attempt)
        except (urllib.error.URLError, OSError, TimeoutError):
            time.sleep(3 * attempt)
    return (os.path.getsize(path) if os.path.exists(path) else 0) >= end - start


def fetch_segmented(url: str, dest: str, size: int, token: str | None) -> bool:
    """Large files: the remaining bytes after any existing .part are split into SEGMENTS ranges fetched at once."""
    from concurrent.futures import ThreadPoolExecutor
    part = dest + ".part"
    have = os.path.getsize(part) if os.path.exists(part) else 0
    rest = size - have
    n = max(1, min(SEGMENTS, rest // SEGMENT_MIN))
    bounds = [have + rest * i // n for i in range(n + 1)]
    segs = [(f"{dest}.seg{i}", bounds[i], bounds[i + 1]) for i in range(n)]
    stop = [False]

    def progress():
        t0, first = time.time(), sum(os.path.getsize(s[0]) for s in segs if os.path.exists(s[0]))
        while not stop[0]:
            time.sleep(15)
            got = sum(os.path.getsize(s[0]) for s in segs if os.path.exists(s[0]))
            print(f"  {os.path.basename(dest)}: {(have + got) / 1e9:.2f}/{size / 1e9:.2f} GB  "
                  f"{(got - first) / max(1, time.time() - t0) / 1e6:.1f} MB/s ({n} streams)", flush=True)

    import threading
    threading.Thread(target=progress, daemon=True).start()
    with ThreadPoolExecutor(max_workers=n) as pool:
        oks = list(pool.map(lambda s: _range_fetch(url, s[0], s[1], s[2], token), segs))
    stop[0] = True
    if not all(oks):
        print(f"FAILED {dest} (a segment did not finish; rerun to resume)", flush=True)
        return False
    with open(part, "ab") as out:
        for path, _, _ in segs:
            with open(path, "rb") as f:
                while True:
                    b = f.read(16 << 20)
                    if not b:
                        break
                    out.write(b)
    for path, _, _ in segs:
        os.remove(path)
    if os.path.getsize(part) != size:
        print(f"FAILED {dest}: size {os.path.getsize(part)} != {size}", flush=True)
        return False
    os.replace(part, dest)
    print(f"ok  {dest}  ({size / 1e9:.2f} GB)", flush=True)
    return True


def fetch(url: str, dest: str, size: int, token: str | None = None) -> bool:
    os.makedirs(os.path.dirname(dest), exist_ok=True)
    if os.path.isfile(dest) and os.path.getsize(dest) == size:
        print(f"ok (already there)  {dest}", flush=True)
        return True
    part = dest + ".part"
    if size - (os.path.getsize(part) if os.path.exists(part) else 0) >= 2 * SEGMENT_MIN:
        # Gated repos answer 401/403 on the first range; check access with a tiny request first.
        req = urllib.request.Request(url, headers={"User-Agent": "gen-fetch/1.0", "Range": "bytes=0-0"})
        if token and "huggingface.co" in url:
            req.add_header("Authorization", f"Bearer {token}")
        try:
            urllib.request.urlopen(req, timeout=60).close()
        except urllib.error.HTTPError as ex:
            if ex.code in (401, 403):
                print(f"DENIED {dest}: HTTP {ex.code} - log in (`hf auth login`) and accept the license on the model page",
                      flush=True)
                return False
        except (urllib.error.URLError, OSError, TimeoutError):
            pass
        return fetch_segmented(url, dest, size, token)
    for attempt in range(1, 6):
        have = os.path.getsize(part) if os.path.exists(part) else 0
        req = urllib.request.Request(url, headers={"User-Agent": "gen-fetch/1.0"})
        if have:
            req.add_header("Range", f"bytes={have}-")
        if token and "huggingface.co" in url:
            req.add_header("Authorization", f"Bearer {token}")
        try:
            with urllib.request.urlopen(req, timeout=60) as r:
                if have and r.status != 206:
                    have = 0  # server ignored Range: start over
                t0, done, last = time.time(), have, 0.0
                with open(part, "ab" if have else "wb") as f:
                    while True:
                        chunk = r.read(4 << 20)
                        if not chunk:
                            break
                        f.write(chunk)
                        done += len(chunk)
                        if time.time() - last > 15:
                            last = time.time()
                            mbps = (done - have) / max(0.1, last - t0) / 1e6
                            print(f"  {os.path.basename(dest)}: {done / 1e9:.2f}/{size / 1e9:.2f} GB  {mbps:.1f} MB/s",
                                  flush=True)
        except urllib.error.HTTPError as ex:
            if ex.code in (401, 403):
                print(f"DENIED {dest}: HTTP {ex.code} - log in (`hf auth login`) and accept the license on the model page",
                      flush=True)
                return False
            print(f"  retry {attempt}: HTTP {ex.code}", flush=True)
            time.sleep(5 * attempt)
            continue
        except (urllib.error.URLError, OSError, TimeoutError) as ex:
            print(f"  retry {attempt}: {ex}", flush=True)
            time.sleep(5 * attempt)
            continue
        got = os.path.getsize(part)
        if got == size:
            os.replace(part, dest)
            print(f"ok  {dest}  ({size / 1e9:.2f} GB)", flush=True)
            return True
        print(f"  size mismatch {got} != {size}, retrying", flush=True)
    print(f"FAILED {dest}", flush=True)
    return False


def fetch_repo(repo: str, dest: str, token: str | None) -> bool:
    """Whole Hugging Face repo snapshot via the hf CLI (resumable)."""
    if os.path.isfile(os.path.join(dest, "model.safetensors")) and os.path.isfile(
            os.path.join(dest, "speech_tokenizer", "model.safetensors")):
        print(f"ok (already there)  {dest}", flush=True)
        return True
    r = subprocess.run(["hf", "download", repo, "--local-dir", dest], text=True)
    ok = r.returncode == 0
    print(("ok  " if ok else "FAILED ") + dest, flush=True)
    return ok


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", default="C:/AI")
    ap.add_argument("--only", default="")
    ap.add_argument("--skip-comfyui", action="store_true")
    ap.add_argument("--jobs", type=int, default=4, help="files downloaded at the same time")
    a = ap.parse_args(argv)
    man = json.load(open(os.path.join(HERE, "gen_models.json"), encoding="utf-8"))
    token = hf_token()
    root = os.path.abspath(a.root)
    comfy = os.path.join(root, "ComfyUI_windows_portable")
    models = os.path.join(comfy, "ComfyUI", "models")
    results = []

    def comfyui_job():
        c = man["comfyui"]
        archive = os.path.join(root, c["file"])
        # The models folder alone does not count: model downloads create ComfyUI/models before the app is there.
        if os.path.isfile(os.path.join(comfy, "python_embeded", "python.exe")):
            print(f"ok (already there)  {comfy}", flush=True)
            return "comfyui", True
        if not fetch(c["url"], archive, c["size"]):
            return "comfyui", False
        print("extracting ComfyUI (143k files, a few minutes) ...", flush=True)
        tar = os.path.join(os.environ.get("SystemRoot", r"C:\Windows"), "System32", "tar.exe")
        r = subprocess.run([tar, "-xf", archive, "-C", root])
        print("extracted ComfyUI" if r.returncode == 0 else f"EXTRACT FAILED ({r.returncode}) - extract {archive} "
              "with 7-Zip or Explorer", flush=True)
        return "comfyui", r.returncode == 0

    def file_job(group, f):
        if "hf_repo" in f:
            return group, fetch_repo(f["hf_repo"], os.path.join(root, f["root"], f["dest"]), token)
        if f.get("gated") and not token:
            print(f"SKIPPED {f['dest']}: gated - run `hf auth login` and accept the license first", flush=True)
            return group, False
        return group, fetch(f["url"], os.path.join(models, f["dest"]), f["size"], token)

    jobs = []
    if not a.skip_comfyui and os.name == "nt":
        jobs.append(comfyui_job)
    only = {x.strip() for x in a.only.split(",") if x.strip()}
    for group, files in man["models"].items():
        if not only or group in only:
            jobs.extend((lambda g=group, f=f: file_job(g, f)) for f in files)
    # Several files at once: one connection to the CDN is often throttled to a few MB/s.
    from concurrent.futures import ThreadPoolExecutor
    with ThreadPoolExecutor(max_workers=max(1, a.jobs)) as pool:
        results = list(pool.map(lambda j: j(), jobs))
    bad = sorted({g for g, ok in results if not ok})
    print("\nALL DONE" if not bad else f"\nINCOMPLETE: {', '.join(bad)} (rerun the same command to resume)", flush=True)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
