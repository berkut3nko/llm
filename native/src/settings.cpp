#include "settings.h"

#include "dirs.h"
#include "resources.h"

#include <algorithm>
#include <cstdlib>

namespace fs = std::filesystem;

namespace llm {

double engine_settings::default_reserve_gb() {
    if (const char * v = std::getenv("LLM_RESERVE_GB"); v && *v) {
        char * end = nullptr;
        const double gb = std::strtod(v, &end);
        if (end != v && gb >= 0) return gb;
    }
    return 3.0;
}

std::vector<fs::path> model_roots(const fs::path & exe_dir) {
    std::vector<fs::path> roots;
    if (const char * env = std::getenv("LLM_MODELS"); env && *env) {
        roots.emplace_back(env);
    }
    roots.push_back(dirs::data() / "models");                      // llm fetch puts models here
    roots.push_back(exe_dir / ".." / "share" / "llm" / "models");  // a package that ships the weights
    roots.push_back(exe_dir / "models");                           // the Windows folder
    roots.push_back(fs::current_path() / "models");
    std::vector<fs::path> unique;
    for (auto & r : roots) {
        r = r.lexically_normal();
        if (std::find(unique.begin(), unique.end(), r) == unique.end()) unique.push_back(r);
    }
    return unique;
}

static bool ends_with(const std::string & s, const std::string & tail) {
    return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}

static std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return s;
}

// A draft of the DFlash family ("dflash-<weights prefix>-Q8_0.gguf", "dspark-..."); draft-dflash runs every one.
static bool is_drafter(const std::string & lower_name) {
    return lower_name.rfind("dflash", 0) == 0 || lower_name.rfind("dspark", 0) == 0;
}

// Weights: a single .gguf or the first shard (-00001-of-N); not a projector or a drafter.
static bool is_weights(const fs::path & p) {
    const std::string n = lower(p.filename().string());
    if (!ends_with(n, ".gguf") || n.rfind("mmproj", 0) == 0 || is_drafter(n) || n.rfind("mtp", 0) == 0) {
        return false;
    }
    const auto shard = n.find("-of-");
    return shard == std::string::npos || n.find("-00001-of-") != std::string::npos;
}

static std::vector<fs::path> gguf_files(const fs::path & dir) {
    std::vector<fs::path> out;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (!ec && it->is_regular_file(ec) && ends_with(lower(it->path().filename().string()), ".gguf")) {
            out.push_back(it->path());
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

// "dflash-Qwen3.8-Flash-Next-Q8_0.gguf" is made for weights whose name starts with "Qwen3.8-Flash-Next"; the same
// for "dspark-Inkling-2-Mini-Q8_0.gguf" and "Inkling-2-Mini".
static bool drafter_fits(const fs::path & drafter, const fs::path & weights) {
    std::string d = lower(drafter.stem().string());
    d = d.substr(d.find('-') + 1);  // drop "dflash-" or "dspark-"
    const size_t quant = d.rfind('-');
    if (quant != std::string::npos) d = d.substr(0, quant);  // drop "-q8_0"
    return !d.empty() && lower(weights.filename().string()).rfind(d, 0) == 0;
}

std::vector<model_files> list_models(const std::vector<fs::path> & roots) {
    std::vector<model_files> models;
    for (const auto & root : roots) {
        std::error_code ec;
        if (!fs::is_directory(root, ec)) continue;
        std::vector<fs::path> drafters;
        for (const auto & p : gguf_files(root))
            if (is_drafter(lower(p.filename().string()))) drafters.push_back(p);
        for (const auto & dir : fs::directory_iterator(root, ec)) {
            if (!dir.is_directory(ec)) continue;
            model_files m;
            m.name = dir.path().filename().string();
            for (const auto & p : gguf_files(dir.path())) {
                const std::string n = lower(p.filename().string());
                if (n.rfind("mmproj", 0) == 0) {
                    if (m.mmproj.empty()) m.mmproj = p;
                } else if (is_drafter(n) || n.rfind("mtp", 0) == 0) {
                    continue;
                } else {
                    if (is_weights(p) && m.weights.empty()) m.weights = p;
                    m.size += uint64_t(fs::file_size(p, ec));  // every shard counts
                }
            }
            if (m.weights.empty()) continue;  // a drafters folder, or an unfinished download
            for (const auto & d : drafters)
                if (drafter_fits(d, m.weights)) { m.drafter = d; break; }
            models.push_back(std::move(m));
        }
    }
    std::stable_sort(models.begin(), models.end(), [](const model_files & a, const model_files & b) { return a.size > b.size; });
    if (!models.empty()) models.front().main = true;
    for (size_t i = 1; i < models.size(); ++i)
        if (models[i].size < HELPER_MAX_BYTES) { models[i].helper = true; break; }
    return models;
}

std::optional<model_files> find_helper(const std::vector<fs::path> & roots) {
    for (const auto & m : list_models(roots))
        if (m.helper) return m;
    return std::nullopt;
}

std::optional<model_files> find_model(const std::vector<fs::path> & roots, const std::string & want) {
    const auto models = list_models(roots);
    if (want.empty()) {
        if (!models.empty()) return models.front();
        return std::nullopt;
    }
    const std::string w = lower(want);
    for (const auto & m : models)
        if (lower(m.name).find(w) != std::string::npos || lower(m.weights.filename().string()).find(w) != std::string::npos)
            return m;
    return std::nullopt;
}

engine_settings settings_for(const model_files & m) {
    engine_settings s;
    if (m.size < HELPER_MAX_BYTES) {
        // A helper model next to the main one: commands, short answers and short agent tasks, not long sessions.
        // 64K holds the agent's system prompt and tools plus the files of a small change; it costs Inkling-2-Mini
        // 0.85 GB more than 32K.
        s.ctx = 65536;
        s.cache_ram_mib = 1024;
    }
    if (lower(m.drafter.filename().string()).rfind("dspark", 0) == 0) {
        // Measured on Inkling-2-Mini (a looped MoE): its DSpark draft cuts the writing speed of prose and code by
        // 30 to 50 % against n-gram drafting alone, because each verify batch reads many more experts. On Vulkan it
        // also needs draft sampling on the CPU (--no-spec-draft-backend-sampling): the Vulkan top_k asserts on its
        // logits.
        s.drafting = false;
    }
    return s;
}

std::string chat_template_for(const model_files & m) {
    // The patched template (see harness/chat_template.jinja) is for the Qwen3.8-Flash-Next family only.
    return lower(m.weights.filename().string()).rfind("qwen3.8-flash-next", 0) == 0 ? resources::chat_template : "";
}

std::vector<std::string> engine_args(const model_files & m, const engine_settings & s) {
    std::vector<std::string> a = {
        "llm",
        "-m", m.weights.string(),
        // direct I/O load: weights go to GPU buffers without also pinning ~24 GB of mapped file pages
        "-lm", "dio", "--lazy-mode", "on",
        "-ngl", "99", "-fa", "on",
        "-b", "2048", "-ub", "512",  // larger -ub froze Windows on driver 8736
        "-t", std::to_string(s.threads),
        "--parallel", "1",
        "--cache-ram", std::to_string(s.cache_ram_mib),
        "-c", std::to_string(s.ctx), "-ctk", s.kv_type, "-ctv", s.kv_type,
        "--jinja",
        "--chat-template-kwargs", R"({"reasoning_effort":"medium"})",
    };
    if (s.vision && !m.mmproj.empty()) {
        a.insert(a.end(), {"--mmproj", m.mmproj.string()});
    }
    const bool dflash = s.drafting && !m.drafter.empty();
    if (dflash || s.ngram) {
        a.insert(a.end(), {"--spec-type", dflash && s.ngram ? "draft-dflash,ngram-mod" : dflash ? "draft-dflash" : "ngram-mod"});
    }
    if (dflash) {
        a.insert(a.end(), {"-md", m.drafter.string(), "-ngld", "99"});
    }
    return a;
}

}  // namespace llm
