llm: a local coding agent in one program, with the model in-process (llama.cpp, Vulkan).

Needs: Windows 10 or later, a GPU driver with Vulkan (vulkan-1.dll comes with it), and about 50 GB of free RAM
for the default model (96 GB in the machine).

Start:
  1. Open a terminal in this folder (Windows Terminal is best: it shows the links).
  2. llm fetch        downloads the default model (about 77 GB, SHA-256 checked; run it again to continue).
                      The files go to %USERPROFILE%\.llm\data\models. A "models" folder next to llm.exe also works.
  3. llm tui          the agent prompt, in the git repository of the current folder.

More: llm --help. Your settings, history and sessions are in %USERPROFILE%\.llm.
