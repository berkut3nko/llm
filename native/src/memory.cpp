#include "memory.h"

#include "settings.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <thread>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace llm::mem {

info query() {
    info r;
#if defined(_WIN32)
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    if (GlobalMemoryStatusEx(&ms)) {
        r.total = ms.ullTotalPhys;
        r.available = ms.ullAvailPhys;
    }
#else
    std::ifstream f("/proc/meminfo");
    std::string key;
    uint64_t kb;
    std::string unit;
    while (f >> key >> kb >> unit) {
        if (key == "MemTotal:") r.total = kb * 1024;
        else if (key == "MemAvailable:") r.available = kb * 1024;
    }
#endif
    return r;
}

static uint64_t size_of(const fs::path & p) {
    std::error_code ec;
    return p.empty() ? 0 : uint64_t(fs::file_size(p, ec));
}

uint64_t base_footprint(const model_files & m, const engine_settings & s) {
    uint64_t b = size_of(m.weights) + 2560 * MiB;
    if (s.vision) b += size_of(m.mmproj);
    if (s.drafting) b += size_of(m.drafter);
    return b;
}

static std::string gb(uint64_t bytes) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.1f GB", double(bytes) / double(GiB));
    return buf;
}

std::string fit(const model_files & m, engine_settings & s, uint64_t reserve, int wait_s, uint64_t * available) {
    uint64_t base = base_footprint(m, s);
    info now = query();
    // Memory of a process that just ended (a stopped server) comes back over several seconds.
    const auto t_end = std::chrono::steady_clock::now() + std::chrono::seconds(wait_s);
    while (now.available < base + reserve && std::chrono::steady_clock::now() < t_end) {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        now = query();
    }
    if (now.available < base + reserve && s.vision && !m.mmproj.empty()) {
        s.vision = false;  // images are the first thing to give up
        base = base_footprint(m, s);
        std::fprintf(stderr, "llm: not enough free memory for vision; loading without it\n");
    }
    if (now.available < base + reserve) {
        return "not enough free memory: the model needs " + gb(base) + ", " + gb(reserve) +
               " stay free for the system, and only " + gb(now.available) +
               " is free. Close programs (or `dx gen stop`), or lower the reserve with --reserve-gb.";
    }
    const uint64_t spare = now.available - base - reserve;
    s.cache_ram_mib = int(std::min<uint64_t>(uint64_t(s.cache_ram_mib), spare / MiB));
    if (available) *available = now.available;
    return "";
}

bool cap_process(uint64_t limit) {
#if defined(_WIN32)
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job) return false;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim{};
    lim.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    lim.ProcessMemoryLimit = SIZE_T(limit);
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &lim, sizeof lim) ||
        !AssignProcessToJobObject(job, GetCurrentProcess())) {
        CloseHandle(job);
        return false;
    }
    return true;  // the handle stays open for the life of the process, and the limit with it
#else
    (void)limit;
    return true;
#endif
}

std::string prepare(const model_files & m, engine_settings & s) {
    const uint64_t reserve = uint64_t(s.reserve_gb * double(GiB));
    // The cache size and the limit come from the same reading: base + cache = available - reserve = limit.
    uint64_t available = 0;
    if (const std::string err = fit(m, s, reserve, 90, &available); !err.empty()) return err;
    const uint64_t limit = available - reserve;
    if (!cap_process(limit)) {
        std::fprintf(stderr, "llm: could not set the memory limit; continuing without it\n");
    }
    std::fprintf(stderr, "llm: %s free, %s kept for the system, prompt cache %d MiB, memory limit %s\n",
                 gb(available).c_str(), gb(reserve).c_str(), s.cache_ram_mib, gb(limit).c_str());
    return "";
}

}  // namespace llm::mem
