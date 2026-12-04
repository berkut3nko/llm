#pragma once
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace llm {

// Files of one installed model. Found on disk, never configured by hand: each folder directly under a models root
// holds one model, and the folder name is the model's name.
struct model_files {
    std::string name;                // the model's folder, e.g. "qwen3.8-flash-next"
    std::filesystem::path weights;   // first shard of the GGUF
    std::filesystem::path mmproj;    // vision projector in the model's folder, empty when it has none
    std::filesystem::path drafter;   // DFlash drafter made for this model, empty when none is installed
    uint64_t size = 0;               // bytes of all weight shards
    bool main = false;               // the largest installed model: the default, reached at llm.sock
    bool helper = false;             // the largest other model under HELPER_MAX_BYTES: light requests go to it
};

// A model smaller than this is a helper: short context, small prompt cache, light requests only.
constexpr uint64_t HELPER_MAX_BYTES = 16ull * 1024 * 1024 * 1024;

// Engine settings for this machine. Chosen in code from the hardware class, not read from a profile file.
struct engine_settings {
    int ctx = 131072;
    std::string kv_type = "q8_0";
    bool vision = true;
    bool drafting = true;      // DFlash drafter model, when installed
    bool ngram = true;         // n-gram drafting from the context (no model; helps rewrites and repeated text)
    int threads = 4;           // the iGPU does the work; more CPU threads measured no faster
    int cache_ram_mib = 8192;  // host-side prompt cache for prefixes of earlier requests; lowered to fit the reserve
    double reserve_gb = default_reserve_gb();  // physical memory that always stays free for the system

    // $LLM_RESERVE_GB, else 3.
    static double default_reserve_gb();
};

// Where models live, searched in this order: $LLM_MODELS, the data folder (llm fetch), <exe dir>/../share/llm/models
// (package layout), <exe dir>/models (the Windows folder), ./models.
std::vector<std::filesystem::path> model_roots(const std::filesystem::path & exe_dir);

// Every installed model, the largest first.
std::vector<model_files> list_models(const std::vector<std::filesystem::path> & roots);

// The model whose name contains `want` (case does not matter); with `want` empty, the largest model, which is the
// main one. Nothing when no model matches.
std::optional<model_files> find_model(const std::vector<std::filesystem::path> & roots, const std::string & want = "");

// The helper model next to the main one; nothing when only one model is installed or every other model is large.
std::optional<model_files> find_helper(const std::vector<std::filesystem::path> & roots);

// Settings for one model on this machine: a model under HELPER_MAX_BYTES gets a short context and a small prompt cache.
engine_settings settings_for(const model_files & m);

// The chat template to use: ours for the model it was patched for, empty (the GGUF's own) for every other model.
std::string chat_template_for(const model_files & m);

// Arguments in llama-server's own syntax, parsed by llama.cpp's common_params_parse. Keeping its syntax means every
// engine option keeps the meaning it has in llama-server, with no option table of our own to keep in step.
std::vector<std::string> engine_args(const model_files & m, const engine_settings & s);

}  // namespace llm
