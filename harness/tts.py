"""tts - character voices with Qwen3-TTS (local, CPU). Runs in its own venv (Python 3.12):

  C:/AI/tts/venv/Scripts/python.exe harness/tts.py design NAME --describe "voice description" [--sample "text"]
  C:/AI/tts/venv/Scripts/python.exe harness/tts.py say NAME "line" [--out FILE.wav]
  C:/AI/tts/venv/Scripts/python.exe harness/tts.py say NAME --file lines.txt --outdir DIR   (one line per row)
  C:/AI/tts/venv/Scripts/python.exe harness/tts.py voices

design: the 1.7B VoiceDesign model creates a voice from a text description once and saves a reference clip
(voices/NAME.wav + NAME.txt). say: the 1.7B Base model clones that reference for every line, so a character always
sounds the same. Languages: as supported by Qwen3-TTS (English, Chinese, and others; pass --lang).
"""
import argparse
import os
import sys
import time

ROOT = os.environ.get("GEN_ROOT", "C:/AI")
TTS_DIR = os.path.join(ROOT, "tts")
VOICES = os.path.join(TTS_DIR, "voices")
DESIGN_MODEL = os.path.join(TTS_DIR, "Qwen3-TTS-12Hz-1.7B-VoiceDesign")
BASE_MODEL = os.path.join(TTS_DIR, "Qwen3-TTS-12Hz-1.7B-Base")
DEFAULT_SAMPLE = ("I have flown this route more times than I can count, and every time the stars look a little "
                  "different. Stay close, keep your eyes open, and we will make it home.")


def _load(path: str):
    if not os.path.isfile(os.path.join(path, "model.safetensors")):
        sys.exit(f"tts: model files missing in {path}; run: python -I tools/gen_fetch.py --only qwen3-tts")
    import torch
    from qwen_tts import Qwen3TTSModel
    torch.set_num_threads(max(1, (os.cpu_count() or 4) - 2))
    return Qwen3TTSModel.from_pretrained(path, device_map="cpu", dtype=torch.float32)


def _save(path: str, wav, sr: int):
    import soundfile as sf
    os.makedirs(os.path.dirname(os.path.abspath(path)) or ".", exist_ok=True)
    sf.write(path, wav, sr)


def design(name: str, describe: str, sample: str, lang: str):
    t0 = time.time()
    m = _load(DESIGN_MODEL)
    wavs, sr = m.generate_voice_design(text=sample, instruct=describe, language=lang)
    wav_path = os.path.join(VOICES, f"{name}.wav")
    _save(wav_path, wavs[0], sr)
    with open(os.path.join(VOICES, f"{name}.txt"), "w", encoding="utf-8") as f:
        f.write(sample)
    with open(os.path.join(VOICES, f"{name}.describe.txt"), "w", encoding="utf-8") as f:
        f.write(describe)
    secs = len(wavs[0]) / sr
    print(f"voice '{name}' saved: {wav_path} ({secs:.1f} s of audio, {time.time() - t0:.0f} s to make)")


def say(name: str, lines: list[str], out: str | None, outdir: str | None, lang: str):
    ref = os.path.join(VOICES, f"{name}.wav")
    if not os.path.isfile(ref):
        known = sorted(f[:-4] for f in os.listdir(VOICES) if f.endswith(".wav")) if os.path.isdir(VOICES) else []
        sys.exit(f"tts: no voice '{name}'; known: {', '.join(known) or 'none'}; make one with: tts design {name} "
                 "--describe \"...\"")
    ref_text = open(os.path.join(VOICES, f"{name}.txt"), encoding="utf-8").read().strip()
    t0 = time.time()
    m = _load(BASE_MODEL)
    prompt = m.create_voice_clone_prompt(ref_audio=ref, ref_text=ref_text)
    for i, line in enumerate(lines, 1):
        t1 = time.time()
        wavs, sr = m.generate_voice_clone(text=line, language=lang, voice_clone_prompt=prompt, non_streaming_mode=True)
        if out and len(lines) == 1:
            path = out
        else:
            path = os.path.join(outdir or os.path.join(TTS_DIR, "out"), f"{name}_{i:03d}.wav")
        _save(path, wavs[0], sr)
        secs = len(wavs[0]) / sr
        print(f"{path}  ({secs:.1f} s audio in {time.time() - t1:.0f} s)")
    print(f"done: {len(lines)} line(s) in {time.time() - t0:.0f} s (including model load)")


def main(argv):
    ap = argparse.ArgumentParser(prog="tts", description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("design")
    p.add_argument("name")
    p.add_argument("--describe", required=True, help="e.g. 'gravelly middle-aged male pilot, calm, low pitch'")
    p.add_argument("--sample", default=DEFAULT_SAMPLE, help="text spoken in the reference clip")
    p.add_argument("--lang", default="English")
    p = sub.add_parser("say")
    p.add_argument("name")
    p.add_argument("text", nargs="?")
    p.add_argument("--file")
    p.add_argument("--out")
    p.add_argument("--outdir")
    p.add_argument("--lang", default="English")
    sub.add_parser("voices")
    a = ap.parse_args(argv)
    if a.cmd == "design":
        design(a.name, a.describe, a.sample, a.lang)
    elif a.cmd == "say":
        if a.file:
            lines = [ln.strip() for ln in open(a.file, encoding="utf-8") if ln.strip()]
        elif a.text:
            lines = [a.text]
        else:
            sys.exit("tts say: give a line of text or --file lines.txt")
        say(a.name, lines, a.out, a.outdir, a.lang)
    else:
        names = sorted(f[:-4] for f in os.listdir(VOICES) if f.endswith(".wav")) if os.path.isdir(VOICES) else []
        for n in names:
            d = os.path.join(VOICES, f"{n}.describe.txt")
            print(f"{n:20} {open(d, encoding='utf-8').read().strip()[:80] if os.path.isfile(d) else ''}")
        if not names:
            print("no voices yet; make one with: tts design NAME --describe \"...\"")


if __name__ == "__main__":
    main(sys.argv[1:])
