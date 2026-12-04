"""dx gen - game assets from local generators through ComfyUI, with closed choices for a small model.

  dx gen recipes                                     recipes, args, memory class, typical time, one example each
  dx gen make RECIPE ID "SUBJECT" [--n 1-8] [--size 512|768|1024] [--seconds S] [--meters F] [--ref ASSET_ID]
              [--seed N] [--repo DIR]                coresident: submits now; exclusive: queued for `dx gen batch`
  dx gen status [JOB] | wait JOB [--timeout S] | cancel JOB
  dx gen pick JOB [A-H] [--replace] [--repo DIR]     copy the chosen variant + provenance to <repo>/assets/gen/<kind>/
  dx gen redo JOB "what to fix"                      same request with a correction, as a new job
  dx gen post JOB                                    re-run the post steps and QA of a finished job
  dx gen batch [--dry-run]                           run queued exclusive jobs: llm stop -> jobs -> llm start
  dx gen credits [--repo DIR]                        write the generated block of <repo>/CREDITS.md from the sidecars
  dx gen start | stop                                start the local ComfyUI, or stop it to free all of its RAM

`make` starts the local ComfyUI when it is down. When its queue becomes empty, dx gen unloads ComfyUI's models
(an idle ComfyUI kept up to 47 GB of RAM); set GEN_KEEP_MODELS=1 to keep them loaded between jobs.

Stdlib only (runs under the harness Python). Steps that need numpy/Pillow run under GEN_PY.
Environment: GEN_API (ComfyUI URL), GEN_HOME (job store), GEN_PY, GEN_COMFY_OUT (ComfyUI output dir), GEN_POLL (s).
"""
import argparse
import contextlib
import difflib
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
import uuid
from pathlib import Path

from . import comfy, graphs

HERE = Path(__file__).resolve().parent
HARNESS = HERE.parent
ROOT = HARNESS.parent
TOOLS = ROOT / "tools"
RECIPES_DIR = HERE / "recipes"
MODELS_JSON = TOOLS / "gen_models.json"
WIN = os.name == "nt"
SLUG = re.compile(r"^[a-z0-9][a-z0-9_-]{1,40}$")
LETTERS = "ABCDEFGH"
SIZES = (512, 768, 1024)
FINAL = ("done", "failed", "cancelled")

# Style comes from the project's style bible, so these are removed from SUBJECT (longest first).
STYLE_WORDS = sorted([
    "pixel art", "pixel-art", "pixelart", "8-bit", "16-bit", "photorealistic", "photo-realistic", "photorealism",
    "hyperrealistic", "hyper-realistic", "ultra realistic", "realistic", "anime", "manga", "cartoon", "cartoonish",
    "chibi", "low poly", "low-poly", "voxel art", "watercolor", "watercolour", "oil painting", "cel shaded",
    "cel-shaded", "8k", "4k", "16k", "uhd", "hdr", "ultra detailed", "ultra-detailed", "highly detailed",
    "hyper detailed", "masterpiece", "best quality", "high quality", "trending on artstation", "artstation",
    "unreal engine", "octane render", "cinematic lighting", "studio ghibli", "ghibli",
], key=len, reverse=True)


class GenError(Exception):
    """A user-facing error; the message says what to do next."""


# ---------------------------------------------------------------- configuration

def api_url() -> str:
    return os.environ.get("GEN_API", "http://127.0.0.1:8188").rstrip("/")


def gen_home() -> Path:
    if os.environ.get("GEN_HOME"):
        return Path(os.environ["GEN_HOME"])
    return Path("C:/AI/gen") if WIN else Path.home() / ".local" / "share" / "gen"


def gen_py() -> str:
    if os.environ.get("GEN_PY"):
        return os.environ["GEN_PY"]
    return "C:/AI/ComfyUI_windows_portable/python_embeded/python.exe" if WIN else sys.executable


def comfy_out() -> Path:
    if os.environ.get("GEN_COMFY_OUT"):
        return Path(os.environ["GEN_COMFY_OUT"])
    return Path("C:/AI/ComfyUI_windows_portable/ComfyUI/output") if WIN else Path.home() / "ComfyUI" / "output"


def poll_s() -> float:
    try:
        return max(0.05, float(os.environ.get("GEN_POLL", "3")))
    except ValueError:
        return 3.0


def jobs_dir() -> Path:
    return gen_home() / "jobs"


# ---------------------------------------------------------------- recipes, style, licenses

def load_recipes() -> dict:
    out = {}
    for p in sorted(RECIPES_DIR.glob("*.json")):
        r = json.loads(p.read_text(encoding="utf-8-sig"))
        out[r["name"]] = r
    return out


def get_recipe(name: str) -> dict:
    rs = load_recipes()
    if name in rs:
        return rs[name]
    low = (name or "").strip().lower()
    if low in rs:
        return rs[low]
    m = difflib.get_close_matches(low, list(rs), n=1, cutoff=0.5)
    hint = f" Did you mean {m[0]!r}?" if m else ""
    raise GenError(f"unknown recipe {name!r}.{hint} Recipes: {', '.join(rs)} (details: dx gen recipes)")


def strip_style(subject: str) -> tuple[str, list[str]]:
    removed, s = [], subject
    for w in STYLE_WORDS:
        pat = re.compile(r"(?<![\w-])" + re.escape(w) + r"(?![\w-])", re.I)
        if pat.search(s):
            removed.append(w)
            s = pat.sub(" ", s)
    s = re.sub(r"\b(in|with)\s+(an?\s+)?(style|look)\b", " ", s, flags=re.I) if removed else s
    s = re.sub(r"\s+", " ", s)
    s = re.sub(r"\s*([,;])\s*(?:[,;]\s*)+", r"\1 ", s)
    s = re.sub(r"\s+([,;.])", r"\1", s)
    s = s.strip(" ,;-")
    return s, removed


def load_style(repo: Path) -> dict:
    p = repo / "assets" / "style" / "style.json"
    if not p.is_file():
        return {}
    try:
        st = json.loads(p.read_text(encoding="utf-8-sig"))
    except (OSError, ValueError) as ex:
        raise GenError(f"{p} is not valid JSON ({ex}). Fix that file (or ask the user to), then run the same command again.")
    if not isinstance(st, dict):
        raise GenError(f"{p} must be a JSON object with prompt_prefix, prompt_suffix, palette, sizes, version.")
    return st


def licenses() -> dict:
    try:
        return json.loads(MODELS_JSON.read_text(encoding="utf-8-sig")).get("licenses", {})
    except (OSError, ValueError):
        return {}


def slug_hint(text: str) -> str:
    s = re.sub(r"[^a-z0-9_-]+", "_", text.lower()).strip("_-")[:41]
    return s if SLUG.match(s) else "my_asset"


def check_slug(asset_id: str, what: str = "ID") -> None:
    if not SLUG.match(asset_id or ""):
        raise GenError(f"{what} {asset_id!r} is not a valid asset id: use 2-41 characters from a-z 0-9 _ - starting "
                       f"with a letter or digit, e.g. {slug_hint(asset_id or 'asset')!r}.")


# ---------------------------------------------------------------- ComfyUI client

def _http(method: str, path: str, body=None, timeout: float = 30, raw: bytes | None = None, ctype: str | None = None):
    url = api_url() + path
    data = raw if raw is not None else (json.dumps(body).encode() if body is not None else None)
    headers = {"Content-Type": ctype or "application/json"} if data is not None else {}
    req = urllib.request.Request(url, data=data, method=method, headers=headers)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            out = r.read()
    except urllib.error.HTTPError as ex:
        msg = ex.read().decode("utf-8", "replace")
        raise ComfyRejected(ex.code, msg, method, path) from None
    except (urllib.error.URLError, OSError) as ex:
        reason = getattr(ex, "reason", ex)
        raise ComfyDown(f"ComfyUI is not reachable at {api_url()} ({reason}). Ask the user to run `dx gen start` "
                       "(or start ComfyUI), then run the same command again; do not retry in a loop.") from None
    if not out.strip():
        return {}
    try:
        return json.loads(out)
    except ValueError:
        return {}


class ComfyDown(GenError):
    """ComfyUI did not answer at all (not an HTTP error)."""


class ComfyRejected(GenError):
    """An HTTP error from ComfyUI. Only POST /prompt means the graph itself was rejected."""

    def __init__(self, code: int, text: str, method: str = "POST", path: str = "/prompt"):
        self.code, self.text, self.method, self.path = code, text, method, path
        try:
            j = json.loads(text)
            err = j.get("error", {})
            detail = err.get("message", "") if isinstance(err, dict) else str(err)
            for nid, ne in (j.get("node_errors") or {}).items():
                for e in ne.get("errors", [])[:2]:
                    detail += f"; node {nid} ({ne.get('class_type')}): {e.get('message')} {e.get('details', '')}".rstrip()
        except (ValueError, AttributeError, TypeError):
            detail = text[:400]
        detail = (detail or text[:400]).strip()
        if method == "POST" and path == "/prompt":
            msg = (f"ComfyUI rejected the graph (HTTP {code}): {detail[:600]}. This is a recipe or model-file "
                   "problem, not your input: report this message to the user and do not retry.")
        else:
            msg = (f"ComfyUI returned HTTP {code} for {method} {path}: {detail[:400] or 'no details'}. Check that "
                   "ComfyUI is healthy (its console shows the cause), then run the same dx gen command once more; "
                   "if it fails again, report this message to the user.")
        super().__init__(msg)


def _queue_ids() -> dict:
    q = _http("GET", "/queue")
    ids = lambda items: [it[1] for it in items or [] if isinstance(it, list) and len(it) > 1]
    return {"running": ids(q.get("queue_running")), "pending": ids(q.get("queue_pending"))}


def _upload_input(path: Path, name: str) -> str:
    """Uploads an image into ComfyUI's input dir (subfolder gen); returns the LoadImage value."""
    try:
        data = path.read_bytes()
    except OSError as ex:
        raise GenError(f"the --ref image {path} is missing or unreadable ({ex.strerror or ex}). Pick it again "
                       "(dx gen pick ...) or run the dx gen make command again with a valid --ref.") from None
    boundary = "----dxgen" + uuid.uuid4().hex
    parts = []
    for k, v in (("subfolder", "gen"), ("type", "input"), ("overwrite", "true")):
        parts.append(f'--{boundary}\r\nContent-Disposition: form-data; name="{k}"\r\n\r\n{v}\r\n'.encode())
    parts.append(f'--{boundary}\r\nContent-Disposition: form-data; name="image"; filename="{name}"\r\n'
                 "Content-Type: image/png\r\n\r\n".encode() + data + b"\r\n")
    parts.append(f"--{boundary}--\r\n".encode())
    res = _http("POST", "/upload/image", raw=b"".join(parts), ctype=f"multipart/form-data; boundary={boundary}", timeout=120)
    sub, nm = res.get("subfolder") or "", res.get("name") or name
    return f"{sub}/{nm}" if sub else nm


# ---------------------------------------------------------------- job store

def job_dir(jid: str) -> Path:
    return jobs_dir() / jid


def save_job(job: dict) -> None:
    d = job_dir(job["id"])
    d.mkdir(parents=True, exist_ok=True)
    tmp = d / f"job.json.{os.getpid()}.tmp"
    tmp.write_text(json.dumps(job, indent=1), encoding="utf-8")
    for i in range(20):
        try:
            os.replace(tmp, d / "job.json")
            return
        except PermissionError:  # a reader holds it open (Windows)
            time.sleep(0.05 * (i + 1))
    os.replace(tmp, d / "job.json")


def load_job(jid: str) -> dict:
    p = job_dir(jid) / "job.json"
    for i in range(5):
        try:
            return json.loads(p.read_text(encoding="utf-8-sig"))
        except (ValueError, PermissionError):
            time.sleep(0.05 * (i + 1))
    return json.loads(p.read_text(encoding="utf-8-sig"))


def find_job(ref: str) -> dict:
    ref = (ref or "").strip()
    if ref and (job_dir(ref) / "job.json").is_file():
        return load_job(ref)
    d = jobs_dir()
    cands = [p.name for p in d.iterdir() if p.name.startswith(ref) and (p / "job.json").is_file()] if d.is_dir() and ref else []
    if len(cands) == 1:
        return load_job(cands[0])
    if len(cands) > 1:
        raise GenError(f"{ref!r} matches several jobs ({', '.join(sorted(cands)[:5])}); give the full job id.")
    raise GenError(f"no job {ref!r}. List jobs with: dx gen status")


def all_jobs() -> list[dict]:
    d = jobs_dir()
    out = []
    if d.is_dir():
        for p in d.iterdir():
            if (p / "job.json").is_file():
                try:
                    out.append(load_job(p.name))
                except (OSError, ValueError):
                    pass
    return sorted(out, key=lambda j: j.get("created", 0))


def pid_alive(pid: int) -> bool:
    """True if a process with this pid exists (portable; errs on the side of 'alive')."""
    if not pid or pid <= 0:
        return False
    if pid == os.getpid():
        return True
    if WIN:
        try:
            import ctypes
            k32 = ctypes.windll.kernel32
            h = k32.OpenProcess(0x1000, False, int(pid))  # PROCESS_QUERY_LIMITED_INFORMATION
            if not h:
                return k32.GetLastError() == 5  # access denied: it exists
            try:
                code = ctypes.c_ulong()
                if not k32.GetExitCodeProcess(h, ctypes.byref(code)):
                    return True
                return code.value == 259  # STILL_ACTIVE
            finally:
                k32.CloseHandle(h)
        except Exception:
            return True
    try:
        os.kill(int(pid), 0)
    except ProcessLookupError:
        return False
    except (PermissionError, OSError):
        return True
    return True


class LockBusy(GenError):
    pass


def _lock_owner(p: Path):
    try:
        return int(p.read_text(encoding="utf-8").strip() or 0)
    except (OSError, ValueError):
        return None


@contextlib.contextmanager
def locked(jid: str, timeout: float = 900, stale_after: float = 900, quiet: bool = False):
    """Cross-process lock around a job's state changes (post steps can take minutes).

    The lock file holds the owner's pid: a lock whose owner is dead (killed dx gen) is taken over at once; one older
    than stale_after is taken over too. Raises LockBusy after `timeout` seconds of waiting."""
    p = job_dir(jid) / ".lock"
    t0, told = time.time(), False
    while True:
        try:
            fd = os.open(p, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
            os.write(fd, str(os.getpid()).encode())
            os.close(fd)
            break
        except FileExistsError:
            owner = _lock_owner(p)
            try:
                age = time.time() - p.stat().st_mtime
            except OSError:
                continue  # released meanwhile
            # owner None = being written right now (give it a moment) or garbage (stale once older than 5 s)
            dead = (owner is not None and not pid_alive(owner)) or (owner is None and age > 5)
            if dead or age > stale_after:
                if _lock_owner(p) == owner:  # not re-taken by another process meanwhile
                    with contextlib.suppress(OSError):
                        p.unlink()
                continue
            if time.time() - t0 >= timeout:
                raise LockBusy(f"job {jid} is busy (locked by dx gen process {owner}, probably running post steps); "
                               "run the command again in a minute.")
            if not told and not quiet and time.time() - t0 > 2:
                print(f"waiting for job {jid}: locked by dx gen process {owner} ...", file=sys.stderr, flush=True)
                told = True
            time.sleep(0.2)
    try:
        yield
    finally:
        with contextlib.suppress(OSError):
            p.unlink()


# ---------------------------------------------------------------- make

def resolve_repo(arg: str | None, fallback: str | None = None) -> Path:
    raw = arg or fallback or os.getcwd()
    try:
        import paths  # harness/paths.py: accepts C:\x, /mnt/c/x, wsl:~/x ...
        raw = paths.resolve(raw)
    except Exception:
        pass
    p = Path(raw)
    if not p.is_dir():
        raise GenError(f"repo folder not found: {raw}. Pass --repo with the project folder (the one that has or will "
                       "have assets/).")
    return p.resolve()


def resolve_ref(ref: str, repo: Path) -> Path:
    p = Path(ref)
    if p.suffix.lower() == ".png" and p.is_file():
        return p.resolve()
    if "/" in ref or "\\" in ref or p.suffix:  # meant as a file path, not an asset id
        if p.suffix.lower() != ".png":
            raise GenError(f"--ref {ref!r}: only .png images are supported. Convert it to PNG, or give the ID of a "
                           "picked image (dx gen pick ...) instead.")
        raise GenError(f"--ref {ref!r}: file not found. Give an existing .png path, or the ID of a picked image.")
    check_slug(ref, "--ref")
    base = repo / "assets" / "gen"
    hits = sorted(base.glob(f"*/{ref}.png")) if base.is_dir() else []
    hits.sort(key=lambda h: (h.parent.name != "concept", str(h)))
    if hits:
        return hits[0]
    have = sorted({h.stem for h in base.glob("*/*.png")})[:20] if base.is_dir() else []
    raise GenError(f"--ref {ref!r}: no picked image {ref}.png under {base}. "
                   + (f"Picked images: {', '.join(have)}. " if have else "Nothing is picked yet. ")
                   + "Make and pick one first: dx gen make concept ID \"SUBJECT\", dx gen wait JOB, dx gen pick JOB A")


def estimate(recipe: dict, job: dict) -> int:
    s = recipe.get("seconds_with_ref", recipe["seconds"]) if job.get("ref") else recipe["seconds"]
    if recipe.get("scale_by_size"):
        s *= (job.get("size") or 1024) ** 2 / 1024 ** 2
    return int(round(s * job["n"]))


def compose_prompt(recipe: dict, subject: str, style: dict, fix: str | None) -> str:
    body = recipe["prompt"].format(subject=subject)
    if fix:
        body += f". Change: {fix}"
    if recipe.get("style") and style:
        pre = str(style.get("prompt_prefix", style.get("prefix", "")) or "").strip().rstrip(",")
        suf = str(style.get("prompt_suffix", style.get("suffix", "")) or "").strip().lstrip(",")
        body = ", ".join(x for x in (pre, body, suf) if x)
    return body


def plan_job(recipe: dict, asset_id: str, subject: str, *, n=None, size=None, seconds=None, meters=None, ref=None,
             seed=None, repo: Path, fix=None, parent=None, notes: list) -> dict:
    name = recipe["name"]
    check_slug(asset_id)
    raw = " ".join(subject.split()) if isinstance(subject, str) else ""
    if not raw:
        raise GenError(f'SUBJECT is empty. Example: {recipe["example"]}')
    if len(raw) > 400:
        raise GenError(f"SUBJECT is {len(raw)} characters; keep it under 400 (describe the thing, not the style).")
    # Image recipes take their look from the style bible; edit instructions and audio prompts are left alone.
    clean, removed = strip_style(raw) if recipe["graph"] not in ("stable_audio", "klein_edit") else (raw, [])
    if removed:
        notes.append(f"removed style words {', '.join(repr(w) for w in removed)} from SUBJECT: the look comes from "
                     "assets/style/style.json")
    if not clean:
        raise GenError(f'SUBJECT only had style words. Describe the thing itself, e.g. {recipe["example"]}')
    args = set(recipe["args"])
    d = recipe["defaults"]
    style = load_style(repo)

    def unused(flag, val):
        if val is not None:
            notes.append(f"{flag} is not used by recipe {name}; ignored")

    if "size" not in args:
        unused("--size", size)
        size = d.get("size")
    elif size is None:
        ss = style.get("sizes", {}) if isinstance(style.get("sizes"), dict) else {}
        size = ss.get(name, ss.get(recipe["kind"], d.get("size", 1024)))
        if size not in SIZES:
            notes.append(f"style.json size {size!r} is not 512, 768 or 1024; using {d.get('size', 1024)}")
            size = d.get("size", 1024)
    elif size not in SIZES:
        raise GenError(f"--size must be 512, 768 or 1024 (got {size}).")
    if "seconds" not in args:
        unused("--seconds", seconds)
        seconds = None
    else:
        seconds = float(d["seconds"] if seconds is None else seconds)  # 5 and 5.0 must hash the same
        if not 1 <= seconds <= 47:
            raise GenError(f"--seconds must be between 1 and 47 for {name} (got {seconds}).")
    if "meters" not in args:
        unused("--meters", meters)
        meters = None
    else:
        meters = float(d["meters"] if meters is None else meters)
        # glb2vox writes one .vox model: at most 256 voxels per axis at the world's 0.125 m voxel -> 32 m
        if not 0.1 <= meters <= 32:
            raise GenError(f"--meters is the prop height in metres, 0.1 to 32 (got {meters}); a .vox model holds at "
                           "most 256 voxels of 0.125 m per axis. Example: --meters 2.5")
    if "ref" not in args:
        unused("--ref", ref)
        ref = None
    elif ref is None and "ref" in recipe.get("required", []):
        raise GenError(f"recipe {name} needs --ref ASSET_ID (a picked image). Example: {recipe['example']}")
    n = d.get("n", 1) if n is None else n
    if not 1 <= n <= 8:
        raise GenError(f"--n must be 1 to 8 (got {n}).")
    ref_path = resolve_ref(ref, repo) if ref else None
    ref_hash = hashlib.sha256(ref_path.read_bytes()).hexdigest()[:12] if ref_path else None
    style_hash = hashlib.sha256(json.dumps(style, sort_keys=True).encode()).hexdigest()[:12] if style and recipe.get("style") else None
    if seed is None:
        seed = int(hashlib.sha256(f"{name}|{asset_id}|{clean}".encode()).hexdigest()[:8], 16) % 2 ** 31
    if not 0 <= seed < 2 ** 48:
        raise GenError("--seed must be a whole number from 0 to 2^48.")
    key = {"recipe": name, "id": asset_id, "subject": clean, "n": n, "size": size, "seconds": seconds, "meters": meters,
           "ref": ref_hash, "seed": seed, "fix": fix, "style": style_hash, "steps": d.get("steps"),
           "repo": os.path.normcase(str(repo))}  # each repo gets its own job (pick writes into job["repo"])
    h = hashlib.sha256(json.dumps(key, sort_keys=True).encode()).hexdigest()[:8]
    prompt = compose_prompt(recipe, clean, style, fix)
    job = {
        "id": f"{name}-{asset_id}-{h}", "recipe": name, "kind": recipe["kind"], "asset_id": asset_id,
        "subject": clean, "subject_raw": raw, "removed_style_words": removed, "fix": fix, "parent": parent,
        "prompt": prompt, "n": n, "size": size, "seconds": seconds, "meters": meters, "steps": d.get("steps"),
        "seed": seed, "ref": ref, "ref_path": str(ref_path) if ref_path else None, "ref_input": None,
        "style_version": style.get("version") if style and recipe.get("style") else None,
        "repo": str(repo), "memory": recipe["memory"], "state": "queued", "created": time.time(),
        "submitted": None, "finished": None, "errors": [], "notes": list(notes), "picked": [],
        "variants": [{"letter": LETTERS[i], "seed": seed + i, "prompt": prompt, "prompt_id": None, "status": "new",
                      "files": {}, "post": {}, "qa": [], "error": None, "seconds": None} for i in range(n)],
    }
    job["expected_s"] = estimate(recipe, job)
    return job


def submit(job: dict) -> dict:
    """Sends every unsent variant to ComfyUI with a client-chosen prompt_id (saved before the POST)."""
    recipe = get_recipe(job["recipe"])
    comfy.ensure_running(out=lambda m: print(m, file=sys.stderr, flush=True))
    if job.get("ref_path") and not job.get("ref_input"):
        job["ref_input"] = _upload_input(Path(job["ref_path"]), f"{job['id']}_ref.png")
    job["state"] = "running"
    job["submitted"] = time.time()
    posted = []
    for v in job["variants"]:
        if v["status"] in ("done",):
            continue
        v.update(prompt_id=str(uuid.uuid4()), status="submitted", error=None, files={}, post={}, qa=[], seconds=None)
        save_job(job)
        try:
            _http("POST", "/prompt", {"prompt": graphs.build(recipe, job, v), "prompt_id": v["prompt_id"],
                                      "client_id": "dx-gen"}, timeout=60)
            posted.append(v)
        except GenError as ex:
            v["status"], v["error"] = "failed", str(ex)
            job["state"] = "failed"
            job["errors"].append(str(ex))
            job["finished"] = time.time()
            # The job is final now, so nothing would track the variants ComfyUI already accepted: take them back.
            _withdraw([w["prompt_id"] for w in posted])
            for w in posted:
                w["status"], w["error"] = "cancelled", f"withdrawn: variant {v['letter']} was rejected"
            for w in job["variants"]:
                if w["status"] == "submitted" and w is not v:  # never posted
                    w.update(status="new", prompt_id=None)
            save_job(job)
            raise
    save_job(job)
    return job


def _withdraw(pids: list) -> None:
    """Best effort: remove these prompts from ComfyUI's queue, or interrupt them if they already run."""
    if not pids:
        return
    with contextlib.suppress(GenError):
        _http("POST", "/queue", {"delete": pids})
    with contextlib.suppress(GenError):
        running = _queue_ids()["running"]
        for pid in pids:
            if pid in running:
                with contextlib.suppress(GenError):
                    _http("POST", "/interrupt", {"prompt_id": pid})


def _copy_ref(job: dict) -> None:
    """Keeps a private copy of the --ref image in the job dir, so a queued job does not depend on a file that can
    change or vanish before `dx gen batch` runs it."""
    src = job.get("ref_path")
    if not src:
        return
    dst = job_dir(job["id"]) / "ref.png"
    if Path(src) != dst:
        dst.parent.mkdir(parents=True, exist_ok=True)
        try:
            shutil.copyfile(src, dst)
        except OSError as ex:
            raise GenError(f"could not copy the --ref image {src} ({ex.strerror or ex}).") from None
        job["ref_path"] = str(dst)


def _reset_for_resubmit(job: dict) -> None:
    job.update(state="queued", errors=[], finished=None, submitted=None)
    for v in job["variants"]:
        v.update(prompt_id=None, status="new", files={}, post={}, qa=[], error=None, seconds=None)


def make(recipe_name: str, asset_id: str, subject: str, repo_arg=None, fix=None, parent=None, **kw) -> int:
    recipe = get_recipe(recipe_name)
    notes: list[str] = []
    repo = resolve_repo(repo_arg)
    job = plan_job(recipe, asset_id, subject, repo=repo, fix=fix, parent=parent, notes=notes, **kw)
    for nt in notes:
        print(f"note: {nt}")
    jid = job["id"]
    if (job_dir(jid) / "job.json").is_file():
        old = load_job(jid)
        resend = old["state"] in ("failed", "cancelled") or (old["state"] == "queued" and old["memory"] != "exclusive")
        if not resend:
            print(f"job {jid} already exists for this identical request (state {old['state']}); not submitted again.")
            print(_next_hint(old))
            return 0
        print(f"job {jid} was {old['state']}; submitting it again.")
        job["created"] = old.get("created", job["created"])
        job["picked"] = old.get("picked", [])
    _copy_ref(job)
    save_job(job)
    if recipe["memory"] == "exclusive":
        print(f"job {jid} queued for the exclusive batch ({recipe['name']} needs the local LLM stopped; "
              f"~{_fmt_s(job['expected_s'])}).")
        print("Do not wait for it. Tell the user: run `dx gen batch` (it stops the LLM, runs the queued jobs, starts "
              "the LLM again). Continue with other work.")
        return 0
    try:
        submit(job)
    except GenError:
        if job["state"] == "running" or job["state"] == "failed":
            save_job(job)
        raise
    print(f"job {jid} submitted: {job['n']} variant(s) of {recipe['name']} {asset_id!r}, ~{_fmt_s(job['expected_s'])} "
          "on ComfyUI.")
    print(f"next: dx gen wait {jid}")
    return 0


# ---------------------------------------------------------------- progress, outputs, post steps, QA

def _history_error(h: dict) -> str:
    for m in h.get("status", {}).get("messages", []) or []:
        if isinstance(m, list) and len(m) > 1:
            if m[0] == "execution_interrupted":
                return "interrupted (cancelled in ComfyUI)"
            if m[0] == "execution_error":
                d = m[1] or {}
                return f"{d.get('node_type', '?')}: {str(d.get('exception_message', '')).strip()[:300]}"
    return "ComfyUI reported an error without details (see the ComfyUI console)"


def _history_seconds(h: dict):
    ts = {}
    for m in h.get("status", {}).get("messages", []) or []:
        if isinstance(m, list) and len(m) > 1 and isinstance(m[1], dict) and "timestamp" in m[1]:
            ts[m[0]] = m[1]["timestamp"]
    if "execution_start" in ts and "execution_success" in ts:
        return round((ts["execution_success"] - ts["execution_start"]) / 1000.0, 1)
    return None


def _collect(job: dict, v: dict, h: dict) -> None:
    out = job_dir(job["id"]) / "out"
    out.mkdir(parents=True, exist_ok=True)
    for node in (h.get("outputs") or {}).values():
        for items in node.values():
            for o in items if isinstance(items, list) else []:
                if not isinstance(o, dict) or "filename" not in o or o.get("type", "output") != "output":
                    continue
                fn, sub = o["filename"], o.get("subfolder", "")
                m = re.match(rf"{v['letter']}_([a-z0-9]+)_", fn)
                role = m.group(1) if m else "file"
                dest = out / f"{v['letter']}_{role}{Path(fn).suffix.lower()}"
                src = comfy_out() / sub / fn
                if src.is_file():
                    shutil.copyfile(src, dest)
                else:  # ComfyUI on another machine: fetch through the API
                    q = urllib.parse.urlencode({"filename": fn, "subfolder": sub, "type": "output"})
                    try:
                        with urllib.request.urlopen(f"{api_url()}/view?{q}", timeout=120) as r:
                            dest.write_bytes(r.read())
                    except (urllib.error.URLError, OSError) as ex:
                        v.setdefault("warnings", []).append(f"could not fetch {sub}/{fn}: {ex}")
                        continue
                v["files"][role] = str(dest.relative_to(job_dir(job["id"]))).replace("\\", "/")


def _run_tool(argv: list[str], timeout: float = 900) -> tuple[int, str, str]:
    py = gen_py()
    if not (Path(py).is_file() or shutil.which(py)):
        return 127, "", (f"GEN_PY interpreter not found at {py}. Set GEN_PY to a Python that has numpy and Pillow "
                         "(ComfyUI's python), then run: dx gen post JOB")
    try:
        r = subprocess.run([py, "-I", *argv], capture_output=True, text=True, encoding="utf-8", errors="replace",
                           stdin=subprocess.DEVNULL, timeout=timeout)
    except subprocess.TimeoutExpired:
        return 124, "", f"timed out after {timeout:.0f} s"
    except OSError as ex:
        return 126, "", str(ex)
    return r.returncode, r.stdout, r.stderr


def _json_line(text: str):
    for line in reversed(text.strip().splitlines()):
        line = line.strip()
        if line.startswith("{"):
            try:
                return json.loads(line)
            except ValueError:
                pass
    try:
        return json.loads(text)
    except ValueError:
        return None


def _post_step(step: str, job: dict, v: dict) -> dict:
    jd = job_dir(job["id"])
    L = v["letter"]
    files = v["files"]

    def tool(rel: str) -> Path | None:
        p = TOOLS / rel
        return p if p.is_file() else None

    if step == "slice_icons":
        if "image" not in files:
            return {"error": "no sheet image to slice"}
        rc, out, err = _run_tool([str(HERE / "slice_icons.py"), str(jd / files["image"]), str(jd / "out"),
                                  "--prefix", L, "--json"])
        res = _json_line(out) if rc == 0 else None
        if not res:
            return {"error": (err or out).strip()[-600:] or f"exit {rc}"}
        files["icons"] = [str(Path(f).resolve().relative_to(jd.resolve())).replace("\\", "/") for f in res["files"]]
        return {"ok": True, "empty": res.get("empty", []), "coverage": res.get("coverage", [])}
    if step == "glb2vox":
        if "mesh" not in files:
            return {"error": "no GLB to voxelize"}
        t = tool("glb2vox.py")
        if not t:
            return {"error": f"post step needs {TOOLS / 'glb2vox.py'}, which is not there yet. The GLB is at "
                             f"{jd / files['mesh']}. Run later: dx gen post {job['id']}"}
        vox = jd / "out" / f"{L}_vox.vox"
        rc, out, err = _run_tool([str(t), str(jd / files["mesh"]), str(vox), "--meters", str(job["meters"]), "--json"])
        res = _json_line(out) if rc == 0 else None
        if not res or not vox.is_file():
            return {"error": f"glb2vox failed (exit {rc}): {(err or out).strip()[-600:]}"}
        files["vox"] = str(vox.relative_to(jd)).replace("\\", "/")
        return {"ok": True, **res}
    if step == "ascii_fit":
        if "image" not in files:
            return {"error": "no portrait image to fit"}
        t = tool("ascii_fit.py")
        if not t:
            return {"error": f"post step needs {TOOLS / 'ascii_fit.py'}, which is not there yet. Run later: "
                             f"dx gen post {job['id']}"}
        rc, out, err = _run_tool([str(t), str(jd / files["image"]), "--name", job["asset_id"], "--json"])
        res = _json_line(out) if rc == 0 else None
        if not res or "lines" not in res:
            return {"error": f"ascii_fit failed (exit {rc}): {(err or out).strip()[-600:]}"}
        txt, cpp = jd / "out" / f"{L}_ascii.txt", jd / "out" / f"{L}_cpp.cpp"
        txt.write_text("\n".join(res["lines"]) + "\n", encoding="utf-8")
        cpp.write_text(str(res.get("cpp", "")) + "\n", encoding="utf-8")
        files["ascii"] = str(txt.relative_to(jd)).replace("\\", "/")
        files["cpp"] = str(cpp.relative_to(jd)).replace("\\", "/")
        return {"ok": True, "score": res.get("score"), "warnings": res.get("warnings", []), "lines": res["lines"]}
    return {"error": f"unknown post step {step!r} (recipe bug)"}


def png_info(p: Path):
    """(width, height, color_type) from the IHDR chunk, or None."""
    try:
        with open(p, "rb") as f:
            head = f.read(26)
    except OSError:
        return None
    if len(head) < 26 or head[:8] != b"\x89PNG\r\n\x1a\n" or head[12:16] != b"IHDR":
        return None
    return int.from_bytes(head[16:20], "big"), int.from_bytes(head[20:24], "big"), head[25]


def _qa(recipe: dict, job: dict, v: dict) -> list[str]:
    jd, files, res = job_dir(job["id"]), v["files"], []
    for check in recipe.get("qa", []):
        if check in ("png", "png_size", "alpha"):
            if "image" not in files:
                res.append(f"FAIL {check}: no image output")
                continue
            info = png_info(jd / files["image"])
            if not info:
                res.append(f"FAIL {check}: output is not a PNG")
            elif check == "png_size" and (info[0], info[1]) != (job["size"], job["size"]):
                res.append(f"FAIL png_size: {info[0]}x{info[1]}, expected {job['size']}x{job['size']}")
            elif check == "alpha" and info[2] not in (4, 6):
                res.append("FAIL alpha: the PNG has no alpha channel")
            else:
                res.append(f"ok {check} {info[0]}x{info[1]}")
        elif check == "audio":
            p = jd / files["audio"] if "audio" in files else None
            size = p.stat().st_size if p and p.is_file() else 0
            res.append(f"ok audio {size // 1024} KB" if size > 1024 else "FAIL audio: missing or almost empty file")
        elif check == "glb":
            p = jd / files["mesh"] if "mesh" in files else None
            ok = bool(p and p.is_file() and p.read_bytes()[:4] == b"glTF")
            res.append("ok glb header" if ok else "FAIL glb: no valid GLB output")
        elif check == "icons16":
            post = v["post"].get("slice_icons", {})
            if "error" in post:
                res.append("FAIL icons16: slicing failed")
            else:
                empty = post.get("empty", [])
                res.append(f"ok icons16 {len(files.get('icons', []))} icons" if not empty else
                           f"WARN icons16: cells {empty} look empty - redo with a clearer subject")
        elif check in ("vox", "ascii"):
            post = v["post"].get("glb2vox" if check == "vox" else "ascii_fit", {})
            if "error" in post:
                res.append(f"FAIL {check}: post step failed")
            else:
                w = post.get("warnings") or []
                extra = f" size {post.get('size')} voxels {post.get('voxels')} colors {post.get('colors')}" if check == "vox" \
                    else f" score {post.get('score')}"
                res.append(f"{'WARN' if w else 'ok'} {check}{extra}" + (f": {'; '.join(map(str, w))[:300]}" if w else ""))
    return res


def finalize(job: dict, rerun_post: bool = False) -> None:
    recipe = get_recipe(job["recipe"])
    for v in job["variants"]:
        if v["status"] != "done":
            continue
        if rerun_post or not v.get("post"):
            for step in recipe.get("post", []):
                v["post"][step] = _post_step(step, job, v)
        v["qa"] = _qa(recipe, job, v)
    ok = [v for v in job["variants"] if v["status"] == "done"]
    job["state"] = "done" if ok else ("cancelled" if job["state"] == "cancelled" else "failed")
    job["finished"] = job.get("finished") or time.time()
    if not ok:
        job["errors"] = sorted({v["error"] for v in job["variants"] if v.get("error")})


def refresh(jid: str, lock_timeout: float = 900, quiet: bool = False) -> dict:
    job = load_job(jid)
    if job["state"] != "running":
        return job
    with locked(jid, timeout=lock_timeout, quiet=quiet):
        job = load_job(jid)
        if job["state"] != "running":
            return job
        try:
            q = _queue_ids()
        except GenError:
            job["_comfy"] = "unreachable"
            return job
        for v in job["variants"]:
            if v["status"] in ("done", "failed") or not v["prompt_id"]:
                continue
            pid = v["prompt_id"]
            h = _http("GET", f"/history/{pid}").get(pid)
            if h is None:
                if pid in q["running"]:
                    v["status"] = "running"
                    continue
                if pid in q["pending"]:
                    v["status"] = f"queued ({q['pending'].index(pid) + 1 + len(q['running'])} in ComfyUI queue)"
                    continue
                h = _http("GET", f"/history/{pid}").get(pid)  # finished between the two calls?
                if h is None:
                    v["status"], v["error"] = "failed", ("ComfyUI no longer knows this prompt (restarted or cleared). "
                                                         "Run the same dx gen make command again to resubmit.")
                    continue
            st = h.get("status", {}) or {}
            if st.get("status_str") == "error":
                v["status"], v["error"] = "failed", _history_error(h)
            elif st.get("completed") or st.get("status_str") == "success":
                v["status"] = "done"
                v["seconds"] = _history_seconds(h)
                _collect(job, v, h)
        if all(v["status"] in ("done", "failed") for v in job["variants"]):
            job["finished"] = time.time()
            finalize(job)
            _free_if_idle()
        save_job(job)
    return job


def _free_if_idle() -> None:
    """Unloads ComfyUI's models once nothing is queued: loaded models keep tens of GB of RAM between jobs."""
    if os.environ.get("GEN_KEEP_MODELS") == "1" or not comfy.managed():
        return
    if comfy.queue_empty():
        comfy.free()


# ---------------------------------------------------------------- reporting

def _fmt_s(s) -> str:
    s = int(s or 0)
    return f"{s} s" if s < 120 else f"{s // 60} min {s % 60:02d} s"


def _next_hint(job: dict) -> str:
    jid = job["id"]
    if job["state"] == "queued" and job["memory"] == "exclusive":
        return "next: queued for `dx gen batch` (the user runs it; it stops the LLM). Do not wait for it."
    if job["state"] in ("queued", "running"):
        return f"next: dx gen wait {jid}"
    if job["state"] == "done":
        ok = [v["letter"] for v in job["variants"] if v["status"] == "done"]
        if len(ok) == 1:
            return f"next: look at the output, then dx gen pick {jid} {ok[0]}   (or dx gen redo {jid} \"what to fix\")"
        return (f"next: look at the variants {', '.join(ok)}, then dx gen pick {jid} LETTER   "
                f"(or dx gen redo {jid} \"what to fix\")")
    if job["state"] == "cancelled":
        return "cancelled. To run it again, repeat the same dx gen make command."
    return "failed. Read the error above; if it is not about your input, report it to the user instead of retrying."


def describe(job: dict) -> str:
    jd = job_dir(job["id"])
    age = time.time() - (job.get("submitted") or job.get("created") or time.time())
    lines = [f"job {job['id']}  recipe {job['recipe']}  asset {job['asset_id']}  state {job['state']}"
             + (f"  ({_fmt_s(age)} since submit, ~{_fmt_s(job.get('expected_s'))} expected)" if job["state"] == "running" else "")
             + ("  [ComfyUI unreachable]" if job.get("_comfy") == "unreachable" else "")]
    for v in job["variants"]:
        s = f"  {v['letter']}  {v['status']}"
        if v.get("seconds"):
            s += f" in {_fmt_s(v['seconds'])}"
        for role, rel in v.get("files", {}).items():
            if isinstance(rel, list):
                s += f"\n       {role}: {len(rel)} files in {jd / 'out'}"
            else:
                s += f"\n       {role}: {jd / rel}"
        for step, res in v.get("post", {}).items():
            if "error" in res:
                s += f"\n       post {step} FAILED: {res['error']}"
        for q in v.get("qa", []):
            s += f"\n       qa {q}"
        if v.get("error"):
            s += f"\n       error: {v['error']}"
        lines.append(s)
    for nt in job.get("errors", []):
        if not any(nt == v.get("error") for v in job["variants"]):
            lines.append(f"  error: {nt}")
    lines.append(_next_hint(job))
    return "\n".join(lines)


# ---------------------------------------------------------------- commands

def cmd_recipes(a) -> int:
    rs = load_recipes()
    print(f"{'recipe':8} {'memory':11} {'~time':>11}  {'args':34} what")
    for r in rs.values():
        args = " ".join(f"--{x}" for x in r["args"])
        t = _fmt_s(r["seconds"]) + ("*" if "not measured" in r.get("seconds_note", "") else "")
        print(f"{r['name']:8} {r['memory']:11} {t:>11}  {args:34} {r['description']}")
        print(f"{'':8} e.g. {r['example']}")
    print("time is per variant (* = estimate, not measured). coresident: runs next to the LLM, make returns at once -> "
          "dx gen wait JOB.\nexclusive: only queued; the user runs `dx gen batch` (stops the LLM). ID: a-z 0-9 _ -. "
          "SUBJECT: what it is, not the style.")
    return 0


def cmd_make(a) -> int:
    return make(a.recipe, a.id, " ".join(a.subject), repo_arg=a.repo, n=a.n, size=a.size, seconds=a.seconds,
                meters=a.meters, ref=a.ref, seed=a.seed)


def cmd_status(a) -> int:
    if a.job:
        job = find_job(a.job)
        try:
            job = refresh(job["id"], lock_timeout=3, quiet=True)
        except LockBusy as ex:  # another dx gen is collecting/post-processing it: show the last saved state
            job = load_job(job["id"])
            print(f"note: {ex}")
        print(describe(job))
        return 0
    jobs = all_jobs()
    if not jobs:
        print("no jobs yet. Start one: dx gen make RECIPE ID \"SUBJECT\" (recipes: dx gen recipes)")
        return 0
    for j in jobs[-25:]:
        if j["state"] == "running":
            with contextlib.suppress(GenError):
                j = refresh(j["id"], lock_timeout=0.5, quiet=True)
        extra = " (waits for dx gen batch)" if j["state"] == "queued" and j["memory"] == "exclusive" else ""
        print(f"{j['id']:48} {j['state']:9} {j['n']} variant(s){extra}")
    print("details: dx gen status JOB")
    return 0


def cmd_wait(a) -> int:
    job = find_job(a.job)
    jid = job["id"]
    if job["state"] == "queued" and job["memory"] == "exclusive":
        print(describe(job))
        return 0
    if job["state"] == "queued":
        raise GenError(f"job {jid} was never sent to ComfyUI (it was down?). Resubmit with the same dx gen make command.")
    timeout = a.timeout if a.timeout is not None else max(600, 3 * job.get("expected_s", 200))
    t0 = time.time()
    while True:
        job = refresh(jid)
        if job["state"] in FINAL:
            print(describe(job))
            return 0 if job["state"] == "done" else 1
        if time.time() - t0 > timeout:
            print(describe(job))
            print(f"still {job['state']} after {_fmt_s(timeout)}. Run `dx gen wait {jid}` again (or do other work and "
                  "check `dx gen status` later).")
            return 3
        time.sleep(poll_s())


def cancel_job(job: dict) -> dict:
    jid = job["id"]
    with locked(jid):
        job = load_job(jid)
        if job["state"] in FINAL:
            return job
        if job["state"] == "running":
            q = _queue_ids()
            pending = [v["prompt_id"] for v in job["variants"] if v["prompt_id"] in q["pending"]]
            if pending:
                _http("POST", "/queue", {"delete": pending})
            for v in job["variants"]:
                if v["prompt_id"] in q["running"]:
                    _http("POST", "/interrupt", {"prompt_id": v["prompt_id"]})
        for v in job["variants"]:
            if v["status"] not in ("done", "failed"):
                v["status"] = "cancelled"
        job["state"], job["finished"] = "cancelled", time.time()
        save_job(job)
    return job


def cmd_cancel(a) -> int:
    job = find_job(a.job)
    if job["state"] in FINAL:
        print(f"job {job['id']} is already {job['state']}; nothing to cancel.")
        return 0
    job = cancel_job(job)
    print(f"job {job['id']} cancelled.")
    return 0


def _targets(recipe: dict, job: dict, v: dict, dest: Path) -> list[tuple[Path, Path]]:
    jd, out = job_dir(job["id"]), []
    for role, pattern in recipe["pick"].items():
        rel = v["files"].get(role)
        if not rel:
            continue
        rels = rel if isinstance(rel, list) else [rel]
        for i, r in enumerate(rels, 1):
            src = jd / r
            name = pattern.format(id=job["asset_id"], nn=f"{i:02d}", ext=src.suffix.lower())
            out.append((src, dest / name))
    return out


def pick(jid_ref: str, letter: str | None, replace: bool, repo_arg: str | None) -> dict:
    job = find_job(jid_ref)
    job = refresh(job["id"])
    jid = job["id"]
    if job["state"] != "done":
        raise GenError(f"job {jid} is {job['state']}, not done. " + _next_hint(job))
    ok = [v for v in job["variants"] if v["status"] == "done"]
    if letter is None:
        if len(ok) != 1:
            raise GenError(f"job {jid} has {len(ok)} finished variants ({', '.join(v['letter'] for v in ok)}): look at "
                           f"them (dx gen status {jid}) and pick one, e.g. dx gen pick {jid} {ok[0]['letter']}")
        v = ok[0]
    else:
        letter = letter.strip().upper()
        v = next((x for x in job["variants"] if x["letter"] == letter), None)
        if v is None or v["status"] != "done":
            raise GenError(f"variant {letter!r} is not a finished variant of {jid}; choose one of "
                           f"{', '.join(x['letter'] for x in ok)}.")
    recipe = get_recipe(job["recipe"])
    repo = resolve_repo(repo_arg, job.get("repo"))
    dest = repo / "assets" / "gen" / recipe["kind"]
    pairs = _targets(recipe, job, v, dest)
    if not pairs:
        raise GenError(f"variant {v['letter']} of {jid} has no output files; run dx gen status {jid}.")
    aid = job["asset_id"]
    sidecar = dest / f"{aid}.json"
    existing = sorted({p for p in dest.glob(f"{aid}.*")} | {d for _, d in pairs if d.exists()}) if dest.is_dir() else []
    if existing and not replace:
        rel = ", ".join(str(p.relative_to(repo)).replace("\\", "/") for p in existing[:4])
        raise GenError(f"{rel} already exists. To overwrite it: dx gen pick {jid} {v['letter']} --replace   "
                       "(or make the asset under a new ID to keep both).")
    if existing and replace:
        old = {}
        with contextlib.suppress(OSError, ValueError):
            old = json.loads(sidecar.read_text(encoding="utf-8-sig"))
        for name in old.get("files", []):
            with contextlib.suppress(OSError):
                (dest / name).unlink()
        for p in existing:
            with contextlib.suppress(OSError):
                p.unlink()
    dest.mkdir(parents=True, exist_ok=True)
    for src, dst in pairs:
        shutil.copyfile(src, dst)
    lic = licenses()
    side = {
        "tool": "dx gen", "asset_id": aid, "kind": recipe["kind"], "files": [d.name for _, d in pairs],
        "recipe": recipe["name"], "job": jid, "variant": v["letter"], "seed": v["seed"], "prompt": v["prompt"],
        "subject": job["subject"], "fix": job.get("fix"), "parent_job": job.get("parent"), "ref": job.get("ref"),
        "size": job.get("size"), "seconds": job.get("seconds"), "meters": job.get("meters"),
        "style_version": job.get("style_version"),
        "model": recipe.get("model_files", []), "model_groups": recipe.get("models", []),
        "license": [{"group": g, **(lic.get(g) or {"id": "unknown", "verified": False, "note": "not in gen_models.json"})}
                    for g in recipe.get("models", [])],
        "ai_generated": True, "time": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        "post": {k: {kk: vv for kk, vv in r.items() if kk != "lines"} for k, r in v.get("post", {}).items()},
        "qa": v.get("qa", []),
    }
    sidecar.write_text(json.dumps(side, indent=1), encoding="utf-8")
    with locked(jid):
        job = load_job(jid)
        job.setdefault("picked", []).append({"letter": v["letter"], "repo": str(repo), "time": time.time()})
        save_job(job)
    return {"dest": dest, "files": [d for _, d in pairs], "sidecar": sidecar, "repo": repo}


def cmd_pick(a) -> int:
    r = pick(a.job, a.letter, a.replace, a.repo)
    for f in r["files"]:
        print(f"wrote {f}")
    print(f"wrote {r['sidecar']} (provenance)")
    return 0


def cmd_redo(a) -> int:
    old = find_job(a.job)
    fix = " ".join(a.fix).strip()
    if not fix:
        raise GenError(f'say what to fix, e.g. dx gen redo {old["id"]} "make the lid red, remove the text"')
    if old.get("fix"):
        fix = f"{old['fix']}; {fix}"
    return make(old["recipe"], old["asset_id"], old["subject"], repo_arg=old.get("repo"), fix=fix, parent=old["id"],
                n=old["n"], size=old.get("size") if "size" in get_recipe(old["recipe"])["args"] else None,
                seconds=old.get("seconds"), meters=old.get("meters"), ref=old.get("ref"), seed=old["seed"])


def cmd_post(a) -> int:
    job = find_job(a.job)
    if job["state"] != "done":
        raise GenError(f"job {job['id']} is {job['state']}; post steps run on finished jobs only.")
    with locked(job["id"]):
        job = load_job(job["id"])
        finalize(job, rerun_post=True)
        save_job(job)
    print(describe(job))
    return 0


# ---------------------------------------------------------------- batch (exclusive jobs)

class LLMControl:
    """The same code path as `llm stop` / `llm start` (harness/llm.py)."""

    def state(self) -> dict:
        import core as llm_core
        return llm_core.read_state()

    def running(self) -> bool:
        import core as llm_core
        s = llm_core.read_state()
        return bool(llm_core.pid_alive(s.get("supervisor_pid"))) or llm_core.healthy(timeout=3)

    def profile(self) -> str:
        s = self.state()
        # the profile the user asked for, not a crash fallback the supervisor dropped to (same as llm.py)
        return s.get("requested_profile") or s.get("profile") or "balanced"

    def stop(self) -> None:
        import llm
        llm.stop()

    def start(self, profile: str) -> None:
        import llm
        llm.start(profile)


LLM = LLMControl()


def _inside_worker() -> bool:
    try:
        import core as llm_core
        alias = llm_core.ALIAS
    except Exception:
        alias = "qwen-local"
    return os.environ.get("ANTHROPIC_MODEL") == alias or os.environ.get("CLAUDE_CODE_SUBAGENT_MODEL") == alias


def _fail_job(jid: str, ex: BaseException) -> dict:
    """Marks a job failed with this error (withdrawing anything it still has in ComfyUI) and returns it."""
    msg = str(ex) if isinstance(ex, GenError) else f"{type(ex).__name__}: {ex}"
    with contextlib.suppress(LockBusy):
        with locked(jid, timeout=30, quiet=True):
            job = load_job(jid)
            if job["state"] not in FINAL:
                live = [v for v in job["variants"] if v.get("prompt_id") and v["status"] not in ("done", "failed", "new")]
                _withdraw([v["prompt_id"] for v in live])
                for v in job["variants"]:
                    if v["status"] not in ("done", "failed"):
                        v["status"] = "cancelled"
                job.update(state="failed", finished=time.time())
            if msg not in job["errors"]:
                job["errors"].append(msg)
            save_job(job)
    return load_job(jid)


def batch(dry_run: bool, out=print) -> int:
    queued = [j for j in all_jobs() if j["state"] == "queued" and j["memory"] == "exclusive"]
    if not queued:
        out("no queued exclusive jobs.")
        return 0
    total = sum(j.get("expected_s", 0) for j in queued)
    out(f"{len(queued)} exclusive job(s), ~{_fmt_s(total)} with the LLM stopped, in this order:")
    for i, j in enumerate(queued, 1):
        out(f"  {i}. {j['id']}  {j['n']} variant(s)  ~{_fmt_s(j.get('expected_s'))}")
    if dry_run:
        out("dry run: would check ComfyUI, `llm stop` (if running), free ComfyUI memory, run the jobs above one by one, "
            "free ComfyUI memory, `llm start` (if it was running).")
        return 0
    if _inside_worker():
        raise GenError("dx gen batch stops the local LLM that runs you. Do not run it; tell the user: "
                       f"\"{len(queued)} exclusive job(s) queued, run `dx gen batch`\".")
    lock = gen_home() / "batch.lock"
    gen_home().mkdir(parents=True, exist_ok=True)
    try:
        fd = os.open(lock, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
        os.write(fd, str(os.getpid()).encode())
        os.close(fd)
    except FileExistsError:
        raise GenError(f"another dx gen batch is running (lock {lock}); if it is not, delete that file and run again.")
    try:
        _queue_ids()  # ComfyUI must be up before the LLM goes down
        was_running = LLM.running() and not os.environ.get("GEN_NO_LLM")
        profile = LLM.profile() if was_running else None
        failed = 0
        try:
            if was_running:
                out("stopping the LLM (llm stop) ...")
                LLM.stop()
            with contextlib.suppress(GenError):
                _http("POST", "/free", {"unload_models": True, "free_memory": True})
            for j in queued:
                j = load_job(j["id"])
                if j["state"] != "queued":
                    continue
                out(f"running {j['id']} ...")
                try:
                    submit(j)
                    t_end = time.time() + max(1800, 4 * j.get("expected_s", 600))
                    while True:
                        j = refresh(j["id"])
                        if j["state"] in FINAL:
                            break
                        if time.time() > t_end:
                            out(f"{j['id']} timed out; cancelling it")
                            j = cancel_job(j)
                            break
                        time.sleep(poll_s())
                except ComfyDown as ex:  # nothing else can run either; jobs not yet sent stay queued
                    out(f"stopping the batch: {ex}")
                    failed += 1
                    break
                except (GenError, OSError) as ex:  # one bad job must not block the rest of the queue
                    j = _fail_job(j["id"], ex)
                failed += j["state"] != "done"
                out(describe(j))
        except KeyboardInterrupt:
            out("interrupted: cancelling the running job")
            for j in all_jobs():
                if j["state"] == "running" and j["memory"] == "exclusive":
                    with contextlib.suppress(GenError):
                        cancel_job(j)
            raise
        finally:
            with contextlib.suppress(GenError):
                _http("POST", "/free", {"unload_models": True, "free_memory": True})
            if was_running:
                out(f"starting the LLM again (llm start {profile}) ...")
                LLM.start(profile)
        return 1 if failed else 0
    finally:
        with contextlib.suppress(OSError):
            lock.unlink()


def cmd_batch(a) -> int:
    return batch(a.dry_run)


# ---------------------------------------------------------------- credits

BEGIN, END = "<!-- dx gen credits: generated block, rerun `dx gen credits` instead of editing -->", "<!-- /dx gen credits -->"
KIND_WORDS = {"concept": "concept art", "icons": "icons", "sfx": "sound effects", "music": "music",
              "props": "3D props", "avatars": "character portraits (ASCII avatars)"}


def credits(repo: Path) -> tuple[Path, str]:
    base = repo / "assets" / "gen"
    sides = []
    for p in sorted(base.glob("*/*.json")) if base.is_dir() else []:
        with contextlib.suppress(OSError, ValueError):
            d = json.loads(p.read_text(encoding="utf-8-sig"))
            if d.get("tool") == "dx gen":
                sides.append((p, d))
    lines = [BEGIN, "## Generated assets", ""]
    if not sides:
        lines += ["No generated assets yet.", "", END]
        block = "\n".join(lines)
    else:
        lines += ["| Asset | Kind | Files | Recipe | Models | License |", "|---|---|---|---|---|---|"]
        groups = {}
        for p, d in sides:
            lic = d.get("license", [])
            for l in lic:
                groups[l.get("group")] = l
            lines.append(f"| {d['asset_id']} | {d['kind']} | {', '.join(d.get('files', []))} | {d.get('recipe')} | "
                         f"{', '.join(d.get('model_groups', []))} | "
                         f"{'; '.join(l.get('id', '?') for l in lic)} |")
        lines += ["", "### Model licenses", ""]
        for g, l in sorted(groups.items(), key=lambda kv: str(kv[0])):
            flag = "" if l.get("verified") else " - **UNVERIFIED: read the license text before shipping**"
            note = f" ({l['note']})" if l.get("note") else ""
            lines.append(f"- {g}: {l.get('id')}{note}{flag}")
        if "stable-audio-3" in groups:
            lines.append("- Audio attribution: \"Powered by Stability AI\"")
        kinds = sorted({KIND_WORDS.get(d["kind"], d["kind"]) for _, d in sides})
        models = sorted(groups)
        lines += ["", "### Steam AI content disclosure (draft)", "",
                  "Pre-Generated: this game contains content created with the help of generative AI models running "
                  f"locally on the developer's machine ({', '.join(models)}): {', '.join(kinds)}. Every generated asset "
                  "was selected, edited and checked by the developer; generation settings and prompts are recorded per "
                  "asset in assets/gen/*/*.json. Live-Generated: none.", "", END]
        block = "\n".join(lines)
    path = repo / "CREDITS.md"
    old = path.read_text(encoding="utf-8-sig") if path.is_file() else ""
    if BEGIN in old and END in old:
        new = old[:old.index(BEGIN)] + block + old[old.index(END) + len(END):]
    elif old:
        new = old.rstrip("\n") + "\n\n" + block + "\n"
    else:
        new = "# Credits\n\n" + block + "\n"
    path.write_text(new, encoding="utf-8")
    return path, block


def cmd_credits(a) -> int:
    path, block = credits(resolve_repo(a.repo))
    print(block)
    print(f"wrote {path}")
    return 0


# ---------------------------------------------------------------- argument parsing

class _Parser(argparse.ArgumentParser):
    def error(self, message):
        sys.stderr.write(f"dx gen: {message}\n{self.format_usage()}see: dx gen -h   (recipes: dx gen recipes)\n")
        sys.exit(2)


def _letter(s: str) -> str:
    if len(s.strip()) != 1 or s.strip().upper() not in LETTERS:
        raise argparse.ArgumentTypeError(f"variant must be one letter A-H, got {s!r}")
    return s.strip().upper()


def build_parser() -> argparse.ArgumentParser:
    ap = _Parser(prog="dx gen", description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True, parser_class=_Parser)
    p = sub.add_parser("recipes"); p.set_defaults(fn=cmd_recipes)
    p = sub.add_parser("make"); p.add_argument("recipe"); p.add_argument("id"); p.add_argument("subject", nargs="+")
    p.add_argument("--n", type=int); p.add_argument("--size", type=int); p.add_argument("--seconds", type=float)
    p.add_argument("--meters", type=float); p.add_argument("--ref"); p.add_argument("--seed", type=int)
    p.add_argument("--repo"); p.set_defaults(fn=cmd_make)
    p = sub.add_parser("status"); p.add_argument("job", nargs="?"); p.set_defaults(fn=cmd_status)
    p = sub.add_parser("wait"); p.add_argument("job"); p.add_argument("--timeout", type=float); p.set_defaults(fn=cmd_wait)
    p = sub.add_parser("cancel"); p.add_argument("job"); p.set_defaults(fn=cmd_cancel)
    p = sub.add_parser("pick"); p.add_argument("job"); p.add_argument("letter", nargs="?", type=_letter)
    p.add_argument("--replace", action="store_true"); p.add_argument("--repo"); p.set_defaults(fn=cmd_pick)
    p = sub.add_parser("redo"); p.add_argument("job"); p.add_argument("fix", nargs="+"); p.set_defaults(fn=cmd_redo)
    p = sub.add_parser("post"); p.add_argument("job"); p.set_defaults(fn=cmd_post)
    p = sub.add_parser("batch"); p.add_argument("--dry-run", action="store_true"); p.set_defaults(fn=cmd_batch)
    p = sub.add_parser("credits"); p.add_argument("--repo"); p.set_defaults(fn=cmd_credits)
    p = sub.add_parser("start"); p.set_defaults(fn=lambda a: 0 if comfy.ensure_running() else 1)
    p = sub.add_parser("stop"); p.set_defaults(fn=lambda a: comfy.stop())
    return ap


COMMANDS = ["recipes", "make", "status", "wait", "cancel", "pick", "redo", "post", "batch", "credits", "start", "stop"]


def main(argv=None) -> int:
    argv = list(sys.argv[1:] if argv is None else argv)
    if argv and argv[0] not in ("-h", "--help") and argv[0] not in COMMANDS:
        m = difflib.get_close_matches(argv[0], COMMANDS, n=1, cutoff=0.5)
        sys.stderr.write(f"dx gen: unknown command {argv[0]!r}." + (f" Did you mean {m[0]!r}?" if m else "")
                         + " Commands: recipes make status wait cancel pick redo post batch credits start stop (dx gen -h)\n")
        return 2
    a = build_parser().parse_args(argv)
    try:
        return int(a.fn(a) or 0)
    except GenError as ex:
        sys.stderr.write(f"dx gen: {ex}\n")
        return 2
