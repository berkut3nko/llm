"""Smoke tests for the local generators through ComfyUI's HTTP API (ComfyUI must be running on 127.0.0.1:8188).

  python -I tools/gen_smoke.py sfx | music | image [--w 1024 --h 1024 --steps 16]

Video runs from saved API jobs instead: python -I tools/gen_run.py C:/AI/wan14_t2v_api.json

Prints the wall time and the output files (in ComfyUI/output). Graphs use ComfyUI core nodes only.
"""
import argparse
import json
import random
import sys
import time
import urllib.request

API = "http://127.0.0.1:8188"


def post(graph: dict) -> str:
    req = urllib.request.Request(f"{API}/prompt", json.dumps({"prompt": graph}).encode(), {"Content-Type": "application/json"})
    try:
        return json.load(urllib.request.urlopen(req, timeout=60))["prompt_id"]
    except urllib.error.HTTPError as ex:
        sys.exit(f"ComfyUI rejected the graph: {ex.read().decode()[:1500]}")


def wait(pid: str, timeout: float) -> dict:
    t0 = time.time()
    while time.time() - t0 < timeout:
        h = json.load(urllib.request.urlopen(f"{API}/history/{pid}", timeout=30))
        if pid in h:
            st = h[pid].get("status", {})
            if st.get("status_str") == "error" or st.get("completed"):
                return h[pid]
        time.sleep(2)
    sys.exit(f"timeout after {timeout:.0f}s (job {pid} may still be running; see ComfyUI log)")


def sfx(prompt, seconds, music=False):
    ckpt = "stable_audio_3_small_music.safetensors" if music else "stable_audio_3_small_sfx.safetensors"
    return {
        "1": {"class_type": "CheckpointLoaderSimple", "inputs": {"ckpt_name": ckpt}},
        "2": {"class_type": "CLIPLoader", "inputs": {"clip_name": "t5gemma_b_b_ul2.safetensors", "type": "stable_audio"}},
        "3": {"class_type": "CLIPTextEncode", "inputs": {"text": prompt, "clip": ["2", 0]}},
        "4": {"class_type": "CLIPTextEncode", "inputs": {"text": "", "clip": ["2", 0]}},
        "5": {"class_type": "EmptyLatentAudio", "inputs": {"seconds": seconds, "batch_size": 1}},
        "6": {"class_type": "KSampler", "inputs": {"model": ["1", 0], "seed": random.randint(0, 2**31), "steps": 8,
                                                   "cfg": 1.0, "sampler_name": "lcm", "scheduler": "simple",
                                                   "positive": ["3", 0], "negative": ["4", 0], "latent_image": ["5", 0],
                                                   "denoise": 1.0}},
        "7": {"class_type": "VAEDecodeAudio", "inputs": {"samples": ["6", 0], "vae": ["1", 2]}},
        "8": {"class_type": "SaveAudio", "inputs": {"audio": ["7", 0], "filename_prefix": "smoke/music" if music else "smoke/sfx"}},
    }


def image(prompt, w, h, steps):
    return {
        "1": {"class_type": "UNETLoader", "inputs": {"unet_name": "flux3-image-klein-int8-convrot.safetensors", "weight_dtype": "default"}},
        "2": {"class_type": "CLIPLoader", "inputs": {"clip_name": "qwen3vl_4b_int8_convrot.safetensors", "type": "flux3"}},
        "3": {"class_type": "VAELoader", "inputs": {"vae_name": "flux2-vae.safetensors"}},
        "4": {"class_type": "CLIPTextEncode", "inputs": {"text": prompt, "clip": ["2", 0]}},
        "5": {"class_type": "CLIPTextEncode", "inputs": {"text": "", "clip": ["2", 0]}},
        "6": {"class_type": "EmptyFlux2LatentImage", "inputs": {"width": w, "height": h, "batch_size": 1}},
        "7": {"class_type": "KSampler", "inputs": {"model": ["1", 0], "seed": random.randint(0, 2**31), "steps": steps, "cfg": 1.0,
                                                   "sampler_name": "euler", "scheduler": "simple", "positive": ["4", 0],
                                                   "negative": ["5", 0], "latent_image": ["6", 0], "denoise": 1.0}},
        "8": {"class_type": "VAEDecode", "inputs": {"samples": ["7", 0], "vae": ["3", 0]}},
        "9": {"class_type": "SaveImage", "inputs": {"images": ["8", 0], "filename_prefix": "smoke/image"}},
    }


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("kind", choices=["sfx", "music", "image"])
    ap.add_argument("--prompt")
    ap.add_argument("--seconds", type=float, default=5.0)
    ap.add_argument("--w", type=int, default=640)
    ap.add_argument("--h", type=int, default=352)
    ap.add_argument("--steps", type=int, default=4)
    ap.add_argument("--timeout", type=float, default=7200)
    a = ap.parse_args(argv)
    if a.kind == "sfx":
        g = sfx(a.prompt or "heavy metal blast door opening on a spaceship, hydraulic hiss, deep clunk", a.seconds)
    elif a.kind == "music":
        g = sfx(a.prompt or "calm ambient synth loop for a space exploration game, 90 bpm, pads and soft arpeggio",
                a.seconds, music=True)
    else:
        g = image(a.prompt or ("A single weathered sci-fi fuel canister with yellow hazard stripes and a dented steel body, "
                               "standing upright, the whole object visible and centered, isolated on a plain light grey "
                               "background, soft studio lighting, clean game asset concept render"),
                  a.w if a.w != 640 else 1024, a.h if a.h != 352 else 1024, a.steps if a.steps != 4 else 16)
    t0 = time.time()
    res = wait(post(g), a.timeout)
    dt = time.time() - t0
    st = res.get("status", {})
    if st.get("status_str") == "error":
        msgs = [m for m in st.get("messages", []) if m[0] == "execution_error"]
        err = msgs[0][1] if msgs else st
        sys.exit(f"FAILED after {dt:.0f}s: {json.dumps(err)[:1500]}")
    files = [f"{o.get('subfolder', '')}/{o['filename']}" for node in res.get("outputs", {}).values()
             for key in ("audio", "images", "gifs", "videos") for o in node.get(key, [])]
    print(f"{a.kind}: done in {dt:.0f}s -> {', '.join(files) or '(no files?)'}")


if __name__ == "__main__":
    main(sys.argv[1:])
