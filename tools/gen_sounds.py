"""Generate the takes of a sound list (Shredborne docs/product/sound-list.md format) with Stable Audio 3 in ComfyUI.

  python -I tools/gen_sounds.py LIST.md [--out DIR] [--priority D,L,N] [--only ID,ID] [--redo ID,ID] [--takes 2] [--limit N]

For each sound in the order of the list's checklist (section 19), and for each of its variant lines, the script
makes `--takes` takes (1 ComfyUI job, 1 seed per take) and saves them as WAV 48 kHz 24-bit masters:
<out>/<kind>/<category>/<id>_v<N>_t<T>.wav. A take passes when it has sound (peak above -45 dBFS) and its length.
When every take of a sound passes, the script ticks the sound's "Generated" box in the list's checklist. A sound whose
box is ticked, and a take whose file exists, are skipped, so a stopped run goes on where it stopped.

The sound's length is a condition of the model, not only words in the prompt: `seconds_total` (a
ConditioningStableAudio node) is the list's Length, and a one-shot's latent is 0.5 s longer (the shipping tool cuts the
rest). Without it the model takes the latent's length: a 0.35 s footstep was made as 1 s and held 2-3 steps.

`--redo ID,ID` makes those sounds again although their box is ticked: their old takes move to
<out>/../takes-old/<date-time>/ first (never deleted), then new takes are made and the box stays ticked.

Every take gets 1 line in <out>/log.jsonl (id, variant, take, seed, model, licence, prompt, file, date): the source
for the licence log. ComfyUI must run on 127.0.0.1:8188. ffmpeg must be on PATH.
"""
import argparse
import datetime
import json
import os
import random
import re
import shutil
import subprocess
import sys
import time
import urllib.request

API = "http://127.0.0.1:8188"
COMFY_OUT = r"C:\AI\ComfyUI_windows_portable\ComfyUI\output"
SFX_MODEL = "stable_audio_3_small_sfx.safetensors"
MUSIC_MODEL = "stable_audio_3_small_music.safetensors"
CLIP = "t5gemma_b_b_ul2.safetensors"
LICENCE = "Stability-AI-Community-License (not verified; attribution 'Powered by Stability AI', revenue cap)"
STEPS = 8
MIN_SECONDS = 1.0       # a shorter latent gives no usable audio; the take is trimmed later
MAX_SECONDS = 90.0
PEAK_MIN_DB = -45.0     # a quieter take is silence
TRIES = 3               # jobs per variant line before the sound counts as failed
JOB_TIMEOUT_S = 1800


def log(msg):
    print(time.strftime("[%H:%M:%S] ") + msg, flush=True)


# ------------------------------------------------------------------ the list

def parse_sounds(text):
    """The sound blocks: {id: {length, loop, channels, variants, priority, prompt, lines}}."""
    sounds, cur, in_prompt, prompt = {}, None, False, []
    for line in text.splitlines():
        m = re.match(r"^#### `([^`]+)`", line)
        if m:
            cur = {"id": m.group(1), "lines": {}}
            sounds[cur["id"]] = cur
            continue
        if cur is None:
            continue
        if in_prompt:
            if line.startswith("```"):
                cur["prompt"] = " ".join(prompt).strip()
                in_prompt, prompt = False, []
            else:
                prompt.append(line.strip())
            continue
        if line.startswith("```text"):
            in_prompt = True
            continue
        m = re.search(r"\*\*Length:\*\* ([0-9.]+) s, (one-shot|loop), (mono|stereo)", line)
        if m:
            cur["length"], cur["loop"], cur["channels"] = float(m.group(1)), m.group(2) == "loop", m.group(3)
        m = re.search(r"\*\*Variants:\*\* (\d+)", line)
        if m:
            cur["variants"] = int(m.group(1))
        m = re.search(r"\*\*Priority:\*\* ([DLN])", line)
        if m:
            cur["priority"] = m.group(1)
        m = re.match(r"^- `v(\d+)` (.+)$", line)
        if m:
            cur["lines"][int(m.group(1))] = m.group(2).strip()
        if line.startswith("## "):
            cur = None
    return sounds


ROW = re.compile(r"^\| `([^`]+)` \| ([DLN]) \| (\d+) \| \[( |x)\] \|")


def checklist(text):
    """The checklist rows in order: (id, priority, variants, generated)."""
    return [(m.group(1), m.group(2), int(m.group(3)), m.group(4) == "x")
            for m in (ROW.match(l) for l in text.splitlines()) if m]


def tick_generated(path, sound_id):
    """Ticks the Generated box of 1 row; reads the file again first, because the owner may edit it meanwhile."""
    with open(path, encoding="utf-8", newline="") as f:
        text = f.read()
    pat = re.compile(r"^(\| `" + re.escape(sound_id) + r"` \| [DLN] \| \d+ \| )\[ \]", re.M)
    new, n = pat.subn(r"\1[x]", text, count=1)
    if n:
        with open(path, "w", encoding="utf-8", newline="") as f:
            f.write(new)
    return n == 1


def variant_text(sound, k):
    """v1 is the prompt; each other variant is the prompt with its variant line as the last sentence."""
    line = sound["lines"].get(k, "")
    if k == 1 or not line:
        return sound["prompt"]
    return sound["prompt"] + " " + line


def gen_seconds(sound):
    """(latent seconds, seconds_total): how long the generated file is, and how long the model is told the sound is."""
    if sound["loop"]:
        length = min(MAX_SECONDS, sound["length"])
        return length, length
    # A one-shot: the model is told its real length; the latent has 0.5 s of room after it (at least MIN_SECONDS).
    total = min(MAX_SECONDS, sound["length"])
    return min(MAX_SECONDS, max(MIN_SECONDS, round(total + 0.5, 2))), total


# ------------------------------------------------------------------ ComfyUI

def graph(text, seconds, total, seed, takes, model, prefix):
    return {
        "1": {"class_type": "CheckpointLoaderSimple", "inputs": {"ckpt_name": model}},
        "2": {"class_type": "CLIPLoader", "inputs": {"clip_name": CLIP, "type": "stable_audio"}},
        "3": {"class_type": "CLIPTextEncode", "inputs": {"text": text, "clip": ["2", 0]}},
        "4": {"class_type": "CLIPTextEncode", "inputs": {"text": "", "clip": ["2", 0]}},
        "5": {"class_type": "EmptyLatentAudio", "inputs": {"seconds": seconds, "batch_size": takes}},
        # The sound's length for the model's duration embedding (else it is the latent's, whole seconds).
        "9": {"class_type": "ConditioningStableAudio", "inputs": {"positive": ["3", 0], "negative": ["4", 0],
                                                                "seconds_start": 0.0, "seconds_total": total}},
        # Small SFX is distilled: 8 steps at CFG 1.0, so the negative prompt has no effect (write prompts positively).
        "6": {"class_type": "KSampler", "inputs": {"model": ["1", 0], "seed": seed, "steps": STEPS, "cfg": 1.0,
                                                   "sampler_name": "lcm", "scheduler": "simple", "positive": ["9", 0],
                                                   "negative": ["9", 1], "latent_image": ["5", 0], "denoise": 1.0}},
        "7": {"class_type": "VAEDecodeAudio", "inputs": {"samples": ["6", 0], "vae": ["1", 2]}},
        "8": {"class_type": "SaveAudio", "inputs": {"audio": ["7", 0], "filename_prefix": prefix}},
    }


def run_job(g):
    req = urllib.request.Request(f"{API}/prompt", json.dumps({"prompt": g}).encode(), {"Content-Type": "application/json"})
    pid = json.load(urllib.request.urlopen(req, timeout=60))["prompt_id"]
    t0 = time.time()
    while time.time() - t0 < JOB_TIMEOUT_S:
        h = json.load(urllib.request.urlopen(f"{API}/history/{pid}", timeout=30))
        if pid in h:
            st = h[pid].get("status", {})
            if st.get("status_str") == "error":
                msgs = [m for m in st.get("messages", []) if m[0] == "execution_error"]
                raise RuntimeError(json.dumps(msgs[0][1] if msgs else st)[:600])
            if st.get("completed"):
                return [os.path.join(COMFY_OUT, o.get("subfolder", ""), o["filename"])
                        for node in h[pid].get("outputs", {}).values() for o in node.get("audio", [])]
        time.sleep(1)
    raise RuntimeError(f"job {pid} timed out")


def comfy_up():
    try:
        urllib.request.urlopen(f"{API}/system_stats", timeout=5)
        return True
    except OSError:
        return False


# ------------------------------------------------------------------ audio checks

def to_master(src, dst):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    r = subprocess.run(["ffmpeg", "-y", "-v", "error", "-i", src, "-ar", "48000", "-c:a", "pcm_s24le", dst],
                       capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError("ffmpeg: " + r.stderr[-300:])


def probe(path):
    """(seconds, peak dBFS) of a file."""
    r = subprocess.run(["ffmpeg", "-v", "info", "-i", path, "-af", "volumedetect", "-f", "null", "-"],
                       capture_output=True, text=True)
    dur = re.search(r"Duration: (\d+):(\d+):([\d.]+)", r.stderr)
    peak = re.search(r"max_volume: (-?[\d.]+|-inf) dB", r.stderr)
    seconds = int(dur.group(1)) * 3600 + int(dur.group(2)) * 60 + float(dur.group(3)) if dur else 0.0
    return seconds, (float(peak.group(1)) if peak and peak.group(1) != "-inf" else -999.0)


# ------------------------------------------------------------------ the run

def take_path(out, sid, k, t):
    parts = sid.split(".")
    return os.path.join(out, parts[0], parts[1] if len(parts) > 1 else "misc", f"{sid}_v{k}_t{t}.wav")


def make_sound(sound, out, takes, logf):
    sid = sound["id"]
    model = MUSIC_MODEL if sid.startswith("mus.") else SFX_MODEL
    seconds, total = gen_seconds(sound)
    for k in range(1, sound["variants"] + 1):
        paths = [take_path(out, sid, k, t) for t in range(1, takes + 1)]
        missing = [p for p in paths if not os.path.exists(p)]
        if not missing:
            continue
        text = variant_text(sound, k)
        for attempt in range(1, TRIES + 1):
            seed = random.randint(0, 2**31 - 1)
            prefix = f"shredborne/{sid}/{sid}_v{k}_s{seed}"
            t0 = time.time()
            try:
                files = run_job(graph(text, seconds, total, seed, len(missing), model, prefix))
            except (RuntimeError, OSError) as ex:
                log(f"{sid} v{k}: job failed (try {attempt}): {ex}")
                continue
            good = 0
            for i, (src, dst) in enumerate(zip(sorted(files), missing)):
                to_master(src, dst)
                dur, peak = probe(dst)
                ok = peak > PEAK_MIN_DB and dur >= 0.9 * seconds
                if not ok:
                    log(f"{sid} v{k}: take rejected ({dur:.2f} s, peak {peak:.1f} dBFS): {os.path.basename(dst)}")
                    os.remove(dst)
                    continue
                good += 1
                logf.write(json.dumps({"id": sid, "variant": k, "take": int(dst[-5]), "seed": seed, "batch_index": i,
                                       "model": model, "licence": LICENCE, "steps": STEPS, "seconds": seconds,
                                       "seconds_total": total,
                                       "prompt": text, "file": dst, "date": datetime.date.today().isoformat()}) + "\n")
                logf.flush()
            log(f"{sid} v{k}: {good} of {len(missing)} takes in {time.time() - t0:.0f} s")
            missing = [p for p in paths if not os.path.exists(p)]
            if not missing:
                break
        if missing:
            return False
    return True


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("list")
    ap.add_argument("--out", default=r"C:\AI\gen\shredborne-sounds\takes")
    ap.add_argument("--priority", default="D,L,N")
    ap.add_argument("--only", default="")
    ap.add_argument("--redo", default="", help="IDs to make again although their box is ticked (old takes are moved aside)")
    ap.add_argument("--takes", type=int, default=2)
    ap.add_argument("--limit", type=int, default=0, help="stop after this many sounds")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args(argv)

    with open(a.list, encoding="utf-8") as f:
        text = f.read()
    sounds = parse_sounds(text)
    rows = checklist(text)
    want = set(a.priority.split(","))
    only = set(filter(None, a.only.split(",")))
    redo = set(filter(None, a.redo.split(",")))
    unknown = redo - {sid for sid, _, _, _ in rows}
    if unknown:
        sys.exit("--redo names IDs that are not in the checklist: " + ", ".join(sorted(unknown)))
    if redo:
        only |= redo
    todo = [sid for sid, pri, _, done in rows
            if (sid in redo) or (pri in want and not done and (not only or sid in only))]
    bad = [sid for sid in todo if sid not in sounds or not sounds[sid].get("prompt") or "variants" not in sounds[sid]]
    if bad:
        sys.exit("no block, prompt or variant count for: " + ", ".join(bad))
    jobs = sum(sounds[s]["variants"] for s in todo)
    log(f"{len(todo)} sounds to make ({jobs} variant lines, {jobs * a.takes} takes); {len(rows) - len(todo)} skipped")
    if a.dry_run:
        for sid in todo:
            s = sounds[sid]
            latent, total = gen_seconds(s)
            print(f"  {sid}: {s['variants']} variants, latent {latent} s, seconds_total {total} s, "
                  f"{'loop' if s['loop'] else 'one-shot'}{' (redo)' if sid in redo else ''}")
        return 0
    if not comfy_up():
        sys.exit(f"ComfyUI does not answer at {API}")
    if not shutil.which("ffmpeg"):
        sys.exit("ffmpeg is not on PATH")
    os.makedirs(a.out, exist_ok=True)
    if redo:
        # The old takes of a redone sound are kept, out of the way of the new ones (the shipping tool reads every take).
        old_root = os.path.join(os.path.dirname(a.out.rstrip("\\/")), "takes-old", time.strftime("%Y%m%d-%H%M%S"))
        moved = 0
        for sid in sorted(redo):
            for k in range(1, sounds[sid]["variants"] + 1):
                for t in range(1, a.takes + 1):
                    src = take_path(a.out, sid, k, t)
                    if os.path.exists(src):
                        dst = take_path(old_root, sid, k, t)
                        os.makedirs(os.path.dirname(dst), exist_ok=True)
                        shutil.move(src, dst)
                        moved += 1
        log(f"--redo: moved {moved} old take(s) of {len(redo)} sound(s) to {old_root}")
    done = failed = 0
    with open(os.path.join(os.path.dirname(a.out.rstrip("\\/")), "log.jsonl"), "a", encoding="utf-8") as logf:
        for sid in todo:
            if a.limit and done + failed >= a.limit:
                break
            if make_sound(sounds[sid], a.out, a.takes, logf):
                done += 1
                ticked = tick_generated(a.list, sid)
                log(f"PASS {sid}" + ("" if ticked else " (the checklist row was not found)"))
            else:
                failed += 1
                log(f"FAIL {sid}: not every take passed; the checklist box stays open")
    log(f"end: {done} sounds generated, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
