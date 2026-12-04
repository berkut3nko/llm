# Game-asset toolchain blueprint

> **Status 2026-11-24:** `dx gen` and `harness/gen/` were removed with the Python harness. The generators in `C:\AI`
> and `tools/gen_fetch.py`, `tools/gen_smoke.py` and `tools/gen_run.py` stay. This document describes the removed
> tool; its code is in the git history.

2026-11-17. Builds on [gamedev-models.md](gamedev-models.md) (which models) and the installed, tested generators in `C:\AI`
(ComfyUI v0.45.0 Intel portable, PyTorch XPU). Source: five research passes (block textures, 2D, 3D-to-engine, orchestration,
audio production), a synthesis and a critic. Paths, timings and formats marked *unverified* still need a check.

## 1. What the target projects actually consume

| Project | What it can load today | Consequence |
|---|---|---|
| Shredborne (now `C:\Users\oleks\Projects\Shredborne`) | 1-byte voxels indexing a 256-entry material palette (colour, roughness, metallic, emissive, variation); MagicaVoxel `.vox` import with per-voxel palette colours; glTF import that **averages each material's texture to one colour** | Generated 3D props must go GLB → our own voxelizer → `.vox`, never straight into the glTF importer. There are no block textures: "textured materials" is an open roadmap item, so texture generation waits for an engine feature. |
| tui-game | ASCII avatars, 7 rows × 18 columns, compiled into `main.cpp` | Image → ASCII fitting is a direct win. |
| Gazebo (gz-sim 8.15 in WSL) | SDF model folders: GLB/DAE visuals, collision meshes, inertia | GLB → model folder with CoACD collision hulls and computed inertia. |
| Audio, video | Neither game has an audio subsystem or video player yet | Keep the generators installed; build the production pipelines when there is a consumer. |

## 2. Lanes, in the order to build them

1. **3D prop → Shredborne `.vox`** (consumer exists).
   1. FLUX 3 Klein concept (front ¾ view, plain background).
   2. TRELLIS.2 GLB (~8.5 min, LLM stopped).
   3. Scale to the requested height in metres and pivot at the bottom centre (inside `tools/glb2vox.py`, numpy + Pillow only, no trimesh).
   4. `tools/glb2vox.py`: supersampled voxelization, colour sampled from the base-colour texture in linear light, palette quantization to ≤255 colours.
   5. Write `.vox` v150 and import it through the editor's existing `.vox` path.
   - QA: dimensions, colour count, no floating islands, and a 4-view render checked by the vision model.
   - **Resolution is fixed:** there is no per-model voxel size; the editor sizes every model with the world's voxel size, 0.125 m by default and 0.1–0.15 m at most (`voxel::kDefaultVoxelSize`, checked 2026-11-17).
     - A 1–3 m prop is therefore only 8–24 voxels tall.
     - At that size an 8.5-minute TRELLIS run buys little over a hand-built or procedural model. Use TRELLIS for large props and buildings (≥ 4 m, 32+ voxels).
     - glTF import caps results at 256 voxels per axis; `.vox` import has no such cap in the editor.
2. **ASCII avatars for tui-game** (consumer exists).
   1. FLUX 3 Klein expression sheet in ink-line style.
   2. BiRefNet cut-out (core ComfyUI node), then an edge map.
   3. `tools/ascii_fit.py`: choose glyphs by shape similarity, with the 95 printable glyphs rendered in the terminal font.
   4. Gate the result on the 7×18 rules, then emit a C++ raw-string snippet.
   5. The vision model checks a `dx shot` of the running game.
3. **3D prop → Gazebo model** (consumer exists).
   1. Steps 1–3 of lane 1 (concept, TRELLIS.2, scale and pivot).
   2. Convert to Z-up.
   3. CoACD convex hulls (MIT, CPU) for collision.
   4. `<inertial auto="true">` or trimesh mass properties.
   5. Write `model.config` and `model.sdf`.
   - QA: 500 headless physics iterations; the model must rest on the ground and not sink or explode.
4. **Concept art, icons, portraits** (general).
   1. FLUX 3 Klein; for icon sets, a 4×4 grid on magenta in one call.
   2. Slice the grid.
   3. BiRefNet cut-out.
   4. `unfake` (MIT) snaps to the pixel grid and a fixed Lospec palette.
   5. Ship palette-indexed PNGs.
   - For consistency, use Klein's edit mode with one reference sheet.
5. **Deferred until there is a consumer:**
   - **Shredborne material tiles:** waits for the engine's texture feature.
     - The plan: one small R8 "pattern" tile per material, replacing the current per-voxel brightness hash.
     - It's generated as a 512 px image, downscaled and made periodic in pixel space. DiT seamless-tiling nodes are overkill for 16–64 px.
   - **Audio and voice production:** see section 5.
   - **Cutscene video:** LTX-2.5 or Wan2.2-A14B, pending the running tests.
   - **Characters:** rigid voxel parts per bone, matching the engine roadmap.
     - Skeleton from MediaPipe Pose.
     - Animation clips from Quaternius' CC0 library.
     - Every ML auto-rigger needs CUDA (UniRig, SkinTokens, Puppeteer, HY-Motion).

## 3. `dx gen`: thin, recipe-based, built on existing code

The local worker never sees ComfyUI graphs, paths, seeds or style text. It sees one CLI with closed choices:

```
dx gen recipes                                  list recipes, required args, memory class, typical time
dx gen make RECIPE ID "SUBJECT" [--n 1-8] [--size 512|768|1024] [--meters F] [--ref ASSET_ID]
dx gen status [JOB]  |  dx gen wait JOB [--timeout S]  |  dx gen cancel JOB
dx gen pick JOB [A-H]                           copy the chosen output + provenance into <repo>/assets/gen/<kind>/<id>.*
dx gen redo JOB "what to fix"
dx gen start | stop                             start the local ComfyUI, or stop it to free all of its RAM
```

- **Memory:** an idle ComfyUI that had run video and 3D jobs held 47.5 GB of RAM (2026-11-17), so `make` starts
  ComfyUI when it is down, and dx gen unloads its models (`/free`) as soon as its queue is empty
  (`GEN_KEEP_MODELS=1` keeps them). Models unloaded: 7.9 GB; process stopped: 0 GB. Start: about 50 s.

- **Recipes are data** (`harness/gen/recipes/*.json`): the graph builder in `harness/gen/graphs.py` (written directly, following the named built-in template, because
  `comfy_template.convert` fails on the Klein templates); a memory class (`coresident`, `exclusive`, `cpu`); post-processing steps; QA checks; measured time.
- **No new daemon or database** (critic): ComfyUI already keeps the queue (`/api/jobs`, client-chosen `prompt_id`, per-job cancel,
  `/free`). One `job.json` per job directory is enough. Exclusive jobs (video, 3D) never run inside a worker turn: they are queued,
  and `dx gen batch`, run by Claude Code, by you or overnight, opens the "LLM stopped" window, runs them and restarts the LLM.
- **Mistake-proofing for a small model:**
  - Recipe names are a closed list, with a "did you mean" on typos.
  - Asset IDs are slugs; overwriting an existing one needs `--replace`.
  - Style words are stripped from the subject, because style comes from the project's style bible.
  - Identical calls return the same job instead of a duplicate.
  - The worker prompt gets a 10-line cheat sheet with one example per recipe.
- **Style bible per repo** (`assets/style/style.json` + reference images): prompt prefix and suffix, palette, target sizes, version.
- **Provenance sidecar per asset**: model, license, prompt, seed, recipe, time. `dx gen credits` writes `CREDITS.md` and the
  Steam AI-disclosure text from these sidecars.

## 4. Automatic QA, cheapest first

1. **Deterministic, on CPU:**
   - **Images:** size, alpha, every pixel in the palette.
   - **Meshes:** glTF-Validator with 0 errors, triangle count, bounding box.
   - **`.vox`:** dimensions, colours, islands.
   - **Gazebo:** physics settle.
   - **Audio:** NaN, clipping, true peak, LUFS, loop seam.
   - **ASCII:** the 7×18 rules.
2. **Vision model:** the local Qwen with vision (the existing `inspect_image` path) judges contact sheets against a short rubric. It runs
   when the LLM is idle and asks in two orderings to reduce position bias. *Its reliability as a judge of game assets is unmeasured;
   calibrate it per project.*
3. **Claude or you** sign off hero assets.

## 5. Audio and voice, when the games get sound

- **Masters and runtime format:** 48 kHz WAV masters; Ogg Vorbis at runtime; loop points stored in samples (Vorbis tags plus a manifest).
  For playback the research suggests miniaudio, which supports sample-accurate loops.
- **Loudness** (ffmpeg + pyloudnorm):
  - music and dialogue about −18 LUFS;
  - ambience about −22 LUFS;
  - true peak at most −1 dBTP.
- **Loops and variants:**
  - Loops: PyMusicLooper (MIT) finds beat-aligned loop points; a short equal-power crossfade, then a seam check on 3× concatenation.
  - SFX variants: several seeds plus small pitch, time and gain changes; keep the 4–5 most distinct.
- **Voices:** Qwen3-TTS design → clone, already working.
  - **Emotion:** cloning has no emotion control, so keep one designed reference per emotion per character.
  - **Ukrainian:** Qwen3-TTS supports 10 languages, and Ukrainian isn't one of them. Use Piper `uk_UA` voices for narration; no permissive
    clonable Ukrainian model exists.
  - **Quality gates:** ASR round-trip, plus speaker similarity (SpeechBrain ECAPA).
  - **Lip-sync:** Rhubarb Lip Sync (MIT) produces visemes, which map to ASCII mouth frames in tui-game.

## 6. Licenses: verify before shipping anything

The primary license text of **FLUX 3 Image Klein** has not been read yet; it is reported as free for commercial use only under about
US$5M revenue. Also check:
- Stable Audio 3: Stability Community License, requires registration and attribution;
- TRELLIS.2 and its DINOv3 encoder;
- LTX-2.5: LTX-2.x Community License, revenue cap;
- every small tool listed below.

Record a `license` field per model in `tools/gen_models.json` so the sidecars carry it. FLUX.2 klein 4B (Apache-2.0) is the fallback
image model if Klein's terms don't fit.

## 7. To add (each install with your approval)

| Tool | Purpose | License | Lane |
|---|---|---|---|
| trimesh + manifold3d (Python 3.12 venv) | mesh repair, voxelization, mass properties | MIT / Apache-2.0 | 1, 3 |
| Khronos glTF-Validator | mesh QA | Apache-2.0 | 1, 3 |
| CoACD | collision hulls | MIT | 3 |
| unfake, PixelOE | pixel-art grid snap, palette, downscale | MIT / Apache-2.0 | 4 |
| ffmpeg (**installed 2026-11-17**, gyan.dev 9.0.2 via winget) | audio/video processing | LGPL/GPL tool | 4, 5 |
| pyloudnorm, PyMusicLooper, soundfile, librosa | audio post | MIT / ISC / BSD | 5 |
| Rhubarb Lip Sync, Piper `uk_UA` | lip-sync, Ukrainian narration | MIT / per voice card | 5 |

To drop:
- **Wan2.2-TI2V-5B:** rejected on quality; its 3 files (11.7 GB) were deleted on 2026-11-17. Video is Wan2.2-A14B (text to video) and LTX-2.5 (image to video).
- **Conv2d circular-padding tiling nodes:** they don't work on FLUX-class models.
- **CUDA-only riggers.**
- **Non-commercial voice and QA models.**
- **Giving the worker raw ComfyUI graphs or a 40-tool MCP server.**

## 8. Plan

- **This week (Windows):**
  1. Licenses first.
  2. **Built 2026-11-17:** `dx gen` (`harness/gen/`), with recipes concept, icons, edit, sfx, music, avatar and prop3d (exclusive), plus `dx gen batch`; `tools/glb2vox.py`; `tools/ascii_fit.py`. Tests: `tools/test_gen.py`, `test_glb2vox.py`, `test_ascii_fit.py`.
  3. Lane 1 (`glb2vox` on the existing canister GLB → Shredborne editor import) and lane 2 (ASCII avatars).
  4. Finish the Wan2.2-A14B / LTX-2.5 tests and record measured times in the recipes.
  - Avoid Windows-only glue.
- **After the move to Arch (285H):**
  - Reinstall ComfyUI on PyTorch XPU for Linux and re-measure every recipe.
  - Run the detached jobs as systemd user units instead of `detach.py`.
  - Gazebo lane, with gz-sim native rather than through WSL.
  - Audio/voice lanes once a game plays sound.
  - Shredborne material tiles once the engine has the texture feature.
- **Engine facts checked 2026-11-17** (Shredborne source, Windows checkout):
  - The editor imports `.vox` with its own palette (`RegisterVoxPalette`).
  - glTF import averages each texture to one colour (`MeshImport.cppm`).
  - Voxel size is a per-world setting, not per-model.
  - glTF import is capped at 256 voxels per axis.
  - Headless screenshots work: `Shredborne --headless --validation --frames N --screenshot out.png`; there is no flag that loads an imported model into that run yet.
