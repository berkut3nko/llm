#pragma once
#include <cstdint>
#include <string>

namespace llm {

struct model_files;
struct engine_settings;

namespace mem {

struct info {
    uint64_t total = 0;      // physical memory
    uint64_t available = 0;  // physical memory free for new allocations without paging others out
};

info query();

inline constexpr uint64_t MiB = 1024ull * 1024;
inline constexpr uint64_t GiB = 1024ull * MiB;

// Memory the engine needs besides the host prompt cache: the weights that are loaded (the first shard; further
// shards of this model are read from disk on demand), the vision projector, the drafter, and about 2.5 GB of KV cache
// and work buffers (measured 2026-11-18: 50.6 GB private for 48.6 GB of loaded files at 128K context).
uint64_t base_footprint(const model_files & m, const engine_settings & s);

// Checks that the model fits while `reserve` stays free for the system, waiting up to wait_s for memory that is still
// being released (a server that just stopped). Sets s.cache_ram_mib to what fits, at most its current value, and
// *available to the free memory it decided on. Returns an error text, empty when the model may load.
std::string fit(const model_files & m, engine_settings & s, uint64_t reserve, int wait_s, uint64_t * available = nullptr);

// Puts this process in a job whose committed memory may not exceed `limit` (Windows; elsewhere a no-op). An
// allocation above it then fails inside llm instead of starving the rest of the system. False if the job could not
// be set up.
bool cap_process(uint64_t limit);

// Everything before a model load: fit() with s.reserve_gb and a 90 s wait, then cap_process() at what was free minus
// the reserve. Returns an error text, empty when the model may load.
std::string prepare(const model_files & m, engine_settings & s);

}  // namespace mem
}  // namespace llm
