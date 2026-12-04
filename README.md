# llm: a local coding model on an Intel iGPU

`llm` is one native program (`native/build/dev/llm.exe`) that runs Qwen3.8-Flash-Next GSQ-RCO **IQ3_XXS** on the
Intel iGPU of a Core Ultra 7 356H laptop (96 GB DDR5-5600) with llama.cpp (Vulkan) in-process. It gives a terminal
TUI, an agent with its own tools, unattended work with a daily note, and screen and build tools for the worker.
How to use it: [GUIDE.md](GUIDE.md). Design and lessons: [docs/native-plan.md](docs/native-plan.md),
[docs/auto-mode.md](docs/auto-mode.md).

## Daily use

```bat
llm tui shredborne                 :: the agent prompt in a repository (a short repo name is enough)
llm ask "question"                 :: one answer; --image FILE for a picture
llm agent --task-file brief.md --dir <repo>   :: one task without the TUI, then a report
llm status                         :: the loaded models and their memory
llm stop                           :: unload the models (frees about 50 GB and the iGPU)
llm verify <repo>                  :: build + tests + shaders, last line VERIFY SUMMARY
llm auto start                     :: unattended work from the backlog notes in Obsidian
```

The first request loads the model (about 30 s). `llm --help` lists every command.

## Model settings

The defaults are in `native/src/settings.cpp`: context 128K, KV cache q8_0, `-ub 512`, flash attention, DFlash2
drafter plus n-gram drafting, vision when the memory allows it. Model options on any command: `--model NAME`,
`--ctx N`, `--reserve-gb N`, `--no-draft`, `--no-ngram`, `--no-vision`, `--verbose`.

## Measured speed (driver 32.0.101.8974, tokens/s)

| | prose | new code | prompt reading |
|---|---|---|---|
| plain decode, 1K context | 10.0 | 10.0 | 129 (llama-bench pp512) |
| DFlash2 + n-gram, 1K context | 9-10 | 11-13 | |
| plain decode, 16K context | 8.2 | | |
| plain decode, 37K context | 4.4 | | |

Each token reads 4.68 GB of weights. Measured RAM reads are 76 GB/s from the CPU and 72-78 GB/s from the iGPU
(datasheet 89.6), so plain decode cannot go above about 16 t/s. Drafting goes above that limit on code. Drivers
9030, 9034 and 9175 crash every Direct3D program on this laptop; keep 8974.

## Memory layout

- Shard 1 (47 GB weights) goes to iGPU buffers with direct I/O (`-lm dio`): 22 s load, about 38 GB RAM stays free.
- Shard 2 (28.8 GB n-gram/PLE table) stays on the SSD; rows are read on demand (`--lazy-mode on`).
- KV q8_0 at 128K is about 1.7 GB (only 12 of 48 layers are full attention), DFlash2 0.6 GB, vision 0.9 GB.

## Stability notes

- `-ub 1024/2048` froze Windows on driver 8736; everything uses `-ub 512`.
- The stock chat template rejects a system message after the first turn; `native/resources/chat_template.jinja`
  is the patched copy that the build compiles into the program.
- Telemetry: `powershell -File tools\telemetry.ps1` appends to `logs\telemetry.csv` every 5 s (it survives a hard
  freeze).

## Files

`native/` (the program, its tests read `LLM_TEST_EXE`) - `tools/` (native tests `test_native_*.py`, speed and
telemetry scripts, generator toolchain download, GGUF header reader) - `bin/` prebuilt llama.cpp b12362 (vulkan and
cpu, for `llama-bench`) - `models/` weights and drafters - `docs/` design notes.
