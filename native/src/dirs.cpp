#include "dirs.h"

#include <cstdlib>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

namespace fs = std::filesystem;

namespace llm::dirs {

static fs::path env_path(const char * name) {
    const char * v = std::getenv(name);
    return (v && *v) ? fs::path(v) : fs::path();
}

static fs::path home() {
#if defined(_WIN32)
    fs::path h = env_path("USERPROFILE");
#else
    fs::path h = env_path("HOME");
#endif
    return h.empty() ? fs::temp_directory_path() : h;
}

static fs::path made(fs::path p, bool private_dir = false) {
    std::error_code ec;
    fs::create_directories(p, ec);
#if !defined(_WIN32)
    if (private_dir) ::chmod(p.c_str(), 0700);
#else
    (void)private_dir;
#endif
    return p;
}

fs::path config() {
#if defined(_WIN32)
    return made(home() / ".llm" / "config");
#else
    const fs::path x = env_path("XDG_CONFIG_HOME");
    return made((x.empty() ? home() / ".config" : x) / "llm");
#endif
}

fs::path state() {
#if defined(_WIN32)
    return made(home() / ".llm" / "state");
#else
    const fs::path x = env_path("XDG_STATE_HOME");
    return made((x.empty() ? home() / ".local" / "state" : x) / "llm");
#endif
}

fs::path data() {
#if defined(_WIN32)
    return made(home() / ".llm" / "data");
#else
    const fs::path x = env_path("XDG_DATA_HOME");
    return made((x.empty() ? home() / ".local" / "share" : x) / "llm");
#endif
}

fs::path runtime() {
#if defined(_WIN32)
    return made(home() / ".llm" / "run");
#else
    const fs::path x = env_path("XDG_RUNTIME_DIR");
    return made((x.empty() ? home() / ".cache" : x) / "llm", true);  // only this user may reach the socket
#endif
}

}  // namespace llm::dirs
