# Local multimodal models for game development

Research note, 2026-11-16. Target: the **Core Ultra 9 285H (Arc 140T) + Arch Linux** laptop the setup moves to around
2026-11-23 (same 2x48 GB DDR5-5600 kit), next to Qwen3.8-Flash-Next as coding/orchestrator model. Sources: two research
workflows (model picks per modality with independent benchmarks, and the 285H/Arch platform), each checked by skeptics and a
completeness critic. Speeds marked *est.* are estimates; **no diffusion, video or 3D timing exists yet for either iGPU at these
model sizes**, so the first job on the new machine is to measure.

## 1. The constraints that decide everything

- **No CUDA.** Everything runs on the Intel iGPU (through PyTorch XPU, OpenVINO or Vulkan) or on the CPU.
- **The LLM and a generator take turns.** Running SDXL beside LLM decode on one Intel iGPU dropped the LLM from 19.8 to
  0.2 tok/s ([OpenVINO #36604](https://github.com/openvinotoolkit/openvino/discussions/36604)). The orchestrator waits for each
  asset anyway, so this only rules out running both at once.
- **Memory.** On Arch with a light window manager: ~35-40 GB free with the current IQ3_XXS model resident; only ~10-18 GB if a
  future Qwen 4 Flash ships as Q4 only. Light jobs (TTS, SFX, a 4-6B image model) can stay beside the LLM; video and 3D need
  `llm stop` (~30 s to reload). The toolchain must handle both.
- **The 285H iGPU is only modestly faster for diffusion.** 8 Xe-LPG+ cores with matrix units (77 INT8 TOPS) vs 4 Xe3 (40 TOPS)
  today, but measured SDXL (UL Procyon, OpenVINO, 1024², 100 steps) is 103 s vs 139 s per image: ~30-35 s for a normal 25-30-step
  SDXL image ([IDC review](https://www.notebookcheck.net/Intel-Arc-Graphics-140T-analysis-Arrow-Lake-H-iGPU-gains-frame-generation-support.960242.0.html)).
- **Use the matrix units.** On Linux, Mesa exposes no usable cooperative-matrix shapes on the Arc 140T, so Vulkan tools
  (stable-diffusion.cpp, trellis.cpp, llama.cpp) run without them; PyTorch XPU and OpenVINO reach them through oneDNN. That makes
  **ComfyUI on PyTorch XPU** the main runtime and **OpenVINO GenAI** the scripted one; stable-diffusion.cpp is the fallback.
- **Licenses matter more than benchmarks here.** The starting list contained a non-commercial model (Qwen-Image-2.1), and several
  others carry revenue caps, attribution or territory clauses; see section 4.

## 2. Picks

| Need | Pick | License (commercial game use) | Size (quantized) | Runs on | Speed on the 285H |
|---|---|---|---|---|---|
| Images, edits (default) | [FLUX.2 klein 4B](https://huggingface.co/black-forest-labs/FLUX.2-klein-4B) | Apache-2.0 | ~5-7 GB with encoder | ComfyUI XPU, OpenVINO GenAI, sd.cpp | *est.* under 1 min at 1024², 4 steps |
| Images (best quality) | [FLUX 3 Image Klein](https://huggingface.co/black-forest-labs/flux-3-image-klein) | FLUX Kommunity: outputs free under US$5M revenue; no commercial fine-tuning | ~9-10 GB (Q4 + Qwen3-VL-4B encoder) | ComfyUI XPU, sd.cpp | *est.* minutes per 1024² image |
| Images with your own LoRAs (pixel art, style) | [Z-Image-Turbo](https://huggingface.co/Tongyi-MAI/Z-Image-Turbo) | Apache-2.0 | ~6-9 GB | ComfyUI XPU, OpenVINO GenAI (not sd.cpp Vulkan: blank-image bug #1031) | *est.* ~1-2 min at 1024², 8 steps |
| Images with transparency | [Ming-Image-0.1-Design](https://huggingface.co/inclusionAI/Ming-Image-0.1-Design) | MIT | ~18 GB | ComfyUI XPU (check) | not measured |
| Video, cutscenes with audio | [LTX-2.5 distilled](https://huggingface.co/Lightricks/LTX-2.5) | LTX Community: free under US$10M revenue; keep provenance marking, label AI content | ~14 GB GGUF + text encoder, 25-32 GB peak | ComfyUI XPU, sd.cpp; `llm stop` | *est.* 8-20 min per 5 s at 768x512 |
| Video, permissive | [Wan2.2-TI2V-5B](https://huggingface.co/Wan-AI/Wan2.2-TI2V-5B) + FastWan/Turbo | Apache-2.0 | ~8.5-13 GB | ComfyUI XPU, sd.cpp | *est.* 5-15 min per 5 s at 480p |
| 3D props (textured GLB) | [TRELLIS.2-4B](https://huggingface.co/microsoft/TRELLIS.2-4B) | MIT (+ DINOv3 license for the encoder) | q8 ~10 GB | ComfyUI native nodes (XPU), trellis.cpp; `llm stop` | *est.* 6-12 min at res 512, 20-65 min at 1024 |
| 3D props, higher quality | [Pixal3D](https://huggingface.co/TencentARC/Pixal3D) | MIT (+ DINOv3) | F16 flows only, ~11 GB | same as TRELLIS.2 | slower than TRELLIS.2 |
| 3D shape, cleanest topology | [Hunyuan3D-2.1](https://huggingface.co/tencent/Hunyuan3D-2.1) (shape) | Tencent community license: not valid in EU/UK/South Korea, MAU caps | ~7.4 GB | ComfyUI native (shape only); texture painting needs CUDA | *est.* 4-15 min per shape |
| SFX, ambience, loops | [Stable Audio 3 Small SFX / Small Music](https://huggingface.co/stabilityai/stable-audio-3-small-sfx) | Stability Community: register, show "Powered by Stability AI", under US$1M revenue, no training on outputs | ~2-3.5 GB | CPU (vendor-documented) | seconds to a minute per clip *est.* |
| SFX, no strings attached | [MOSS-SoundEffect v2.0](https://huggingface.co/OpenMOSS-Team/MOSS-SoundEffect-v2.0) | Apache-2.0 | ~1.3B | PyTorch (check XPU/CPU) | not benchmarked anywhere |
| Music with vocals/instruments | [ACE-Step 1.5](https://huggingface.co/ACE-Step/Ace-Step1.5) | MIT | ~9-10 GB | official Intel XPU support, tested on a 285H iGPU | *est.* 1-3 min per song |
| Character voices (safe baseline) | [Kokoro-82M](https://huggingface.co/hexgrad/Kokoro-82M) | Apache-2.0 | <1 GB | CPU, OpenVINO GenAI (verified) | faster than real time |
| Voice design / cloning | [Qwen3-TTS 1.7B](https://huggingface.co/Qwen/Qwen3-TTS-12Hz-1.7B-VoiceDesign), [Ming-3.0-tts-0.5B](https://huggingface.co/inclusionAI/Ming-3.0-tts-0.5B) | Apache-2.0 / MIT; consent for real voices | 2-4 GB | Qwen3-TTS via OpenVINO; Ming via audio.cpp (license of audio.cpp unclear) | not measured |

What happened to the starting list:

- **Qwen-Image-2.1** is under the Qwen Research License, **non-commercial only**. Its predecessors Qwen-Image-2512 and
  Qwen-Image-Edit-2511 are Apache-2.0 but 20B and heavy; FLUX.2 klein / FLUX 3 Klein / Z-Image score close or higher on the
  [Artificial Analysis open-weights arena](https://artificialanalysis.ai/image/leaderboard/text-to-image/open-weights)
  (FLUX 3 Klein Elo 1041, tied with Qwen-Image-2.1).
- **Wan2.1-T2V-14B** is superseded by Wan2.2 (the 5B TI2V model fits this hardware; the A14B models do not) and, for quality,
  by LTX-2.5 ([AA video arena](https://artificialanalysis.ai/video/leaderboard/text-to-video/open-weights): 939, best open model
  usable worldwide).
- **Hunyuan3D-2.1** still has the best topology among open models on [HF 3D Arena](https://huggingface.co/spaces/3d-arena/3d-arena)
  (1318), but its texture stage needs CUDA and its license excludes the EU, UK and South Korea. TRELLIS.2 / Pixal3D (MIT) give a
  textured GLB without CUDA.
- **stable-audio-open-1.0** is superseded by Stable Audio 3 (Small runs on CPU; Medium ties MiniMax Music 3.0 on the
  [AA instrumental arena](https://artificialanalysis.ai/music/leaderboard/instrumental) at Elo 996).

## 3. Gaps no model covers well yet

- **Tileable / PBR block textures** for the voxel engine: no proven pick. Try seamless-tiling in ComfyUI with FLUX.2 klein or
  Z-Image, then derive normal/height maps with a classic filter; AI PBR extraction (e.g. Marigold IID) needs a license check.
- **Pixel art and sprites**: Z-Image + a pixel-art LoRA + nearest-neighbour downscale + palette quantization. Consistent sprite
  animation has no good local option on an iGPU.
- **Rigging, animation, texturing an existing mesh**: the open models (SkinTokens/UniRig, HY-Motion, Hunyuan3D-Paint, UltraTex)
  need CUDA or are non-commercial. Use Blender (Rigify, auto-weights) scripted headless.
- **Utilities**: background removal with BiRefNet (MIT) on CPU via ONNX Runtime; upscaling with Real-ESRGAN on CPU or OpenVINO.
- **GLB → voxels / Gazebo**: trimesh-based voxelization for Shredborne; for Gazebo, scale, convex decomposition (CoACD/V-HACD)
  and SDF export. Scripts, not models.

## 4. License checklist for a shipped game

- Steam (and other stores) require an AI-content disclosure.
- Stable Audio 3: register at stability.ai/community-license, show "Powered by Stability AI", revenue under US$1M.
- LTX-2.x: free under US$10M revenue; keep provenance marking, label AI-generated content.
- FLUX Kommunity (FLUX 3 Klein): outputs free under US$5M revenue; no commercial fine-tuning (use Apache-2.0 FLUX.2 klein 4B or
  Z-Image for your own LoRAs).
- Tencent community licenses (Hunyuan3D, HunyuanVideo, HY-Motion): not valid in the EU, UK or South Korea; user caps.
- Qwen-Image-2.1: research only. Voice cloning of real people: consent required.

## 5. What to do, in order

1. **Now, on the current Windows laptop:** skip GPU generators. PyTorch XPU is not validated for its "Intel Graphics"
   (non-Arc) iGPU, and Vulkan compute risks the driver-8736 freeze. CPU-only audio (Kokoro, Stable Audio 3 Small SFX) works if
   anything is needed this week.
2. **Day 1 on the 285H:** check that both SODIMM slots run the 2x48 GB kit in dual channel, keep the default `i915` driver
   (`xe` caps GPU jobs at 10 s), install `vulkan-intel`, `intel-compute-runtime`, `level-zero-loader`, `python-pytorch-opt-xpu`,
   `openvino`. Stress-test llama.cpp for 30-60 min and watch `dmesg` for GPU resets.
3. **Calibrate:** ComfyUI on PyTorch XPU with FLUX.2 klein 4B at 512² then 1024², with and without the LLM resident; record
   seconds per image and peak memory. Then Wan2.2-TI2V-5B (short 480p clip), TRELLIS.2 at res 512, Stable Audio 3 Small, Kokoro.
   Replace the estimates in this file with the measurements.
4. **Wire into the harness:** one `dx gen` entry point that talks to ComfyUI's HTTP API (or OpenVINO GenAI for scripted jobs),
   checks free memory and either runs beside the LLM or stops and restarts it, and drops results into the repo's asset folders.
