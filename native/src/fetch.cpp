#include "fetch.h"

#include "dirs.h"
#include "server-common.h"
#include "settings.h"
#include "sha256.h"
#include "web.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <thread>

namespace fs = std::filesystem;

namespace llm::fetch {

namespace {

constexpr const char * HUB = "https://huggingface.co";
constexpr int MAX_REDIRECTS = 8;
constexpr int DOWNLOAD_TRIES = 4;  // a broken transfer continues from the part on disk
constexpr int RETRY_WAIT_S[DOWNLOAD_TRIES - 1] = {5, 20, 60};
constexpr uint64_t DISK_MARGIN = 2ull << 30;  // free disk space that stays after the downloads

struct remote_file {
    std::string repo, path, sha256;  // sha256 is empty for a small file kept in git (not LFS)
    uint64_t size = 0;
    fs::path dest;
};

std::string host_of(const std::string & url) {
    const size_t s = url.find("://");
    if (s == std::string::npos) return "";
    const size_t e = url.find_first_of("/:?", s + 3);
    return url.substr(s + 3, e == std::string::npos ? std::string::npos : e - s - 3);
}

// The user's Hugging Face token, for gated or private repositories: $HF_TOKEN, else the file `hf auth login` writes.
std::string hf_token() {
    if (const char * t = std::getenv("HF_TOKEN"); t && *t) return t;
    fs::path f;
    if (const char * h = std::getenv("HF_HOME"); h && *h) {
        f = fs::path(h) / "token";
    } else {
#if defined(_WIN32)
        const char * home = std::getenv("USERPROFILE");
#else
        const char * home = std::getenv("HOME");
#endif
        if (!home) return "";
        f = fs::path(home) / ".cache" / "huggingface" / "token";
    }
    std::ifstream in(f);
    std::string tok;
    std::getline(in, tok);
    while (!tok.empty() && (tok.back() == '\r' || tok.back() == ' ')) tok.pop_back();
    return tok;
}

// The token goes only to huggingface.co, never to the storage host a download is redirected to.
std::vector<std::string> headers_for(const std::string & url, const std::vector<std::string> & extra = {}) {
    std::vector<std::string> h = extra;
    const std::string host = host_of(url);
    if (host == "huggingface.co") {
        if (const std::string tok = hf_token(); !tok.empty()) h.push_back("Authorization: Bearer " + tok);
    }
    return h;
}

std::string url_path_encode(const std::string & s) {
    std::string out;
    for (const char ch : s) {
        const unsigned char c = (unsigned char)ch;
        if (std::isalnum(c) || std::strchr("/-._~", c)) {
            out += ch;
        } else {
            char b[4];
            std::snprintf(b, sizeof b, "%%%02X", c);
            out += b;
        }
    }
    return out;
}

// Every file of a repository (main branch), with sizes and the SHA-256 of large files.
std::vector<remote_file> list_repo(const std::string & repo, std::string & error) {
    std::vector<remote_file> files;
    std::string url = std::string(HUB) + "/api/models/" + repo + "/tree/main?recursive=true";
    const web::response r = web::request(url, "", headers_for(url), 20000000, 60);
    if (r.status != 200) {
        error = r.status == 401 || r.status == 403
                    ? repo + ": access denied (a gated model: accept its license on huggingface.co and set HF_TOKEN)"
                : r.status == 404 ? repo + ": no such repository"
                : r.status == 0   ? repo + ": " + r.error
                                  : repo + ": HTTP " + std::to_string(r.status);
        return files;
    }
    const json list = json::parse_no_throw(r.body);
    if (!list.is_array()) {
        error = repo + ": unreadable file list";
        return files;
    }
    for (size_t i = 0; i < list.size(); ++i) {
        const json & e = list.at(i);
        if (!e.is_object() || e.value("type", std::string()) != "file") continue;
        remote_file f;
        f.repo = repo;
        f.path = e.value("path", std::string());
        f.size = e.value("size", uint64_t(0));
        if (e.contains("lfs") && e.at("lfs").is_object()) {
            f.sha256 = e.at("lfs").value("oid", std::string());
            f.size = e.at("lfs").value("size", f.size);
        }
        files.push_back(f);
    }
    return files;
}

std::string gb(uint64_t b) {
    char s[32];
    std::snprintf(s, sizeof s, "%.2f GB", double(b) / 1e9);
    return s;
}

// Downloads one file into dest.part, resuming a partial one, and renames it when the hash is right.
bool download(const remote_file & f, const std::atomic<bool> & stop) {
    const fs::path part = fs::path(f.dest).concat(".part");
    std::error_code ec;
    fs::create_directories(f.dest.parent_path(), ec);
    uint64_t have = fs::exists(part, ec) ? fs::file_size(part, ec) : 0;
    if (have > f.size) {
        fs::remove(part, ec);
        have = 0;
    }
    sha256 hash;
    if (have > 0) {  // the hash covers the whole file, so the part already on disk is read again first
        std::fprintf(stderr, "  resuming at %s: reading the part on disk...\n", gb(have).c_str());
        std::ifstream in(part, std::ios::binary);
        std::vector<char> buf(4 << 20);
        uint64_t left = have;
        while (left > 0 && in) {
            in.read(buf.data(), std::streamsize(std::min<uint64_t>(buf.size(), left)));
            const auto got = in.gcount();
            if (got <= 0) break;
            hash.update(buf.data(), size_t(got));
            left -= uint64_t(got);
        }
    }
    std::string url = std::string(HUB) + "/" + f.repo + "/resolve/main/" + url_path_encode(f.path);
    web::response r;
    for (int hop = 0; hop <= MAX_REDIRECTS; ++hop) {
        std::vector<std::string> extra;
        if (have > 0) extra.push_back("Range: bytes=" + std::to_string(have) + "-");
        std::ofstream out;
        uint64_t got = have;
        const auto t0 = std::chrono::steady_clock::now();
        auto shown = t0;
        uint64_t start = have;
        bool write_failed = false;
        const auto on_start = [&](int status) {
            // 206: the server continues the part. 200: it sends the whole file, so the part and its hash start again.
            const bool append = status == 206 && have > 0;
            if (!append && have > 0) {
                std::fprintf(stderr, "  the server sent the whole file again; starting over\n");
                hash = sha256();
                got = start = have = 0;
            }
            out.open(part, std::ios::binary | (append ? std::ios::app : std::ios::trunc));
        };
        r = web::stream(url, headers_for(url, extra), [&](const char * p, size_t n) {
            out.write(p, std::streamsize(n));
            if (!out) {
                write_failed = true;
                return false;
            }
            hash.update(p, n);
            got += n;
            const auto now = std::chrono::steady_clock::now();
            if (now - shown > std::chrono::seconds(2)) {
                shown = now;
                const double s = std::chrono::duration<double>(now - t0).count();
                const double rate = double(got - start) / std::max(s, 0.001);
                const double eta = rate > 0 ? double(f.size - got) / rate / 60 : 0;
                std::fprintf(stderr, "\r  %s / %s  %.1f MB/s  %.0f min left   ", gb(got).c_str(), gb(f.size).c_str(),
                             rate / 1e6, eta);
            }
            return !stop.load();
        }, on_start, 120);
        if (r.status >= 300 && r.status < 400 && !r.location.empty()) {
            if (r.location[0] == '/') {
                const size_t s = url.find("://");
                url = url.substr(0, url.find('/', s + 3)) + r.location;
            } else {
                url = r.location;
            }
            continue;
        }
        if (r.status == 416 && have == f.size) got = have;  // the part was complete already
        out.close();
        std::fputs("\n", stderr);
        if (write_failed) {
            std::fprintf(stderr, "  writing %s failed (disk full?)\n", part.string().c_str());
            return false;
        }
        if (stop) {
            std::fprintf(stderr, "  stopped; run llm fetch again to continue from %s\n", gb(got).c_str());
            return false;
        }
        if (r.status != 200 && r.status != 206 && !(r.status == 416 && got == f.size)) {
            std::fprintf(stderr, "  %s: %s\n", f.path.c_str(),
                         r.status ? ("HTTP " + std::to_string(r.status)).c_str() : r.error.c_str());
            return false;
        }
        if (!r.error.empty() || got != f.size) {
            std::fprintf(stderr, "  the transfer stopped at %s of %s (%s); run llm fetch again to continue\n",
                         gb(got).c_str(), gb(f.size).c_str(), r.error.empty() ? "connection closed" : r.error.c_str());
            return false;
        }
        if (!f.sha256.empty()) {
            const std::string h = hash.hex();
            if (h != f.sha256) {
                fs::remove(part, ec);
                std::fprintf(stderr, "  checksum mismatch for %s: expected %s, got %s; the download was deleted\n",
                             f.path.c_str(), f.sha256.c_str(), h.c_str());
                return false;
            }
        }
        fs::rename(part, f.dest, ec);
        if (ec) {
            std::fprintf(stderr, "  could not rename %s: %s\n", part.string().c_str(), ec.message().c_str());
            return false;
        }
        std::fprintf(stderr, "  ok %s%s\n", f.dest.string().c_str(), f.sha256.empty() ? "  (no checksum: not an LFS file)"
                                                                                     : "  (SHA-256 checked)");
        return true;
    }
    std::fprintf(stderr, "  %s: too many redirects\n", f.path.c_str());
    return false;
}

// Where a model goes: $LLM_MODELS, else the root that already has its folder, else the data folder.
fs::path target_root(const fs::path & exe_dir, const std::string & name) {
    if (const char * env = std::getenv("LLM_MODELS"); env && *env) return env;
    std::error_code ec;
    for (const auto & r : model_roots(exe_dir))
        if (fs::is_directory(r / name, ec)) return r;
    return dirs::data() / "models";
}

int usage() {
    std::fputs("usage: llm fetch [NAME] [--dir ROOT] [--verify]       a known model (default: the first one listed)\n"
               "       llm fetch REPO PATTERN... [--as NAME] [--dir ROOT] [--verify]\n"
               "                                     files of a Hugging Face repository; PATTERN like \"Q4_K_M/*.gguf\"\n"
               "       llm fetch --list              the known models\n"
               "Files are checked with the SHA-256 the Hub keeps; an interrupted download continues where it stopped.\n"
               "--verify also hashes files that are already there. HF_TOKEN (or `hf auth login`) for gated models.\n",
               stderr);
    return 2;
}

}  // namespace

const std::vector<known_model> & catalog() {
    static const std::vector<known_model> c = {
        {"qwen3.8-flash-next",
         "Qwen3.8 Flash Next, GSQ-RCO IQ3_XXS (75.8 GB), vision projector and DFlash2 drafter; fits 96 GB of RAM",
         {{"ISTA-DASLab/Qwen3.8-Flash-Next-GSQ-RCO-GGUF", "IQ3_XXS/*.gguf", "", ""},
          {"ISTA-DASLab/Qwen3.8-Flash-Next-GSQ-RCO-GGUF", "mmproj-Qwen3.8-Flash-Next-BF16.gguf", "", ""},
          {"incoai/Qwen3.8-Flash-Next-DFlash2-GGUF", "Qwen3.8-Flash-Next-DFlash2-Q8_0.gguf", "drafters",
           "dflash-Qwen3.8-Flash-Next-Q8_0.gguf"}}},
    };
    return c;
}

bool glob_match(const std::string & pat, const std::string & s) {
    size_t p = 0, i = 0, star = std::string::npos, mark = 0;
    while (i < s.size()) {
        if (p < pat.size() && (pat[p] == '?' ? s[i] != '/' : pat[p] == s[i]) && pat[p] != '*') {
            ++p;
            ++i;
        } else if (p < pat.size() && pat[p] == '*') {
            star = p++;
            mark = i;
        } else if (star != std::string::npos && s[mark] != '/') {
            p = star + 1;
            i = ++mark;
        } else {
            return false;
        }
    }
    while (p < pat.size() && pat[p] == '*') ++p;
    return p == pat.size();
}

int run(const std::vector<std::string> & args, const fs::path & exe_dir, const std::atomic<bool> & stop) {
    std::vector<std::string> pos;
    std::string as, dir;
    bool verify = false, list = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string & a = args[i];
        if (a == "--as" && i + 1 < args.size()) as = args[++i];
        else if (a == "--dir" && i + 1 < args.size()) dir = args[++i];
        else if (a == "--verify") verify = true;
        else if (a == "--list") list = true;
        else if (a == "-h" || a == "--help") return usage();
        else if (!a.empty() && a[0] == '-') return usage();
        else pos.push_back(a);
    }
    if (list) {
        for (const auto & m : catalog()) std::printf("%s\n  %s\n", m.name.c_str(), m.about.c_str());
        return 0;
    }
    if (!web::available()) {
        std::fputs("llm fetch: this build has no web access (built without libcurl)\n", stderr);
        return 1;
    }
    known_model want;
    if (pos.size() <= 1) {
        const std::string name = pos.empty() ? catalog().front().name : pos[0];
        bool found = false;
        for (const auto & m : catalog())
            if (m.name == name) {
                want = m;
                found = true;
            }
        if (!found) {
            std::fprintf(stderr, "llm fetch: no known model \"%s\" (llm fetch --list); for any repository: "
                                 "llm fetch OWNER/REPO PATTERN\n", name.c_str());
            return 2;
        }
    } else {
        want.name = as.empty() ? pos[0].substr(pos[0].find('/') + 1) : as;
        for (size_t i = 1; i < pos.size(); ++i) want.parts.push_back({pos[0], pos[i], "", ""});
    }
    const fs::path root = dir.empty() ? target_root(exe_dir, want.name) : fs::path(dir);

    // The plan: every file, where it goes, and what is still missing.
    std::vector<remote_file> todo;
    std::map<std::string, std::vector<remote_file>> trees;
    uint64_t total = 0, missing = 0;
    for (const auto & p : want.parts) {
        if (!trees.count(p.repo)) {
            std::string err;
            trees[p.repo] = list_repo(p.repo, err);
            if (!err.empty()) {
                std::fprintf(stderr, "llm fetch: %s\n", err.c_str());
                return 1;
            }
        }
        size_t matched = 0;
        for (const auto & f : trees[p.repo]) {
            if (!glob_match(p.pattern, f.path)) continue;
            ++matched;
            remote_file r = f;
            const fs::path folder = root / (p.folder.empty() ? want.name : p.folder);
            r.dest = folder / fs::path(std::u8string(reinterpret_cast<const char8_t *>(
                                           (p.rename.empty() ? f.path : p.rename).c_str())));
            total += r.size;
            std::error_code ec;
            const bool there = fs::exists(r.dest, ec) && fs::file_size(r.dest, ec) == r.size;
            if (!there) {
                const fs::path part = fs::path(r.dest).concat(".part");
                missing += r.size - (fs::exists(part, ec) ? std::min<uint64_t>(fs::file_size(part, ec), r.size) : 0);
            }
            todo.push_back(r);
        }
        if (matched == 0) {
            std::fprintf(stderr, "llm fetch: no file of %s matches \"%s\"\n", p.repo.c_str(), p.pattern.c_str());
            return 1;
        }
    }
    std::error_code ec;
    fs::create_directories(root, ec);
    const auto space = fs::space(root, ec);
    std::printf("%s: %zu files, %s, into %s\n", want.name.c_str(), todo.size(), gb(total).c_str(),
                root.string().c_str());
    if (missing > 0 && !ec && space.available < missing + DISK_MARGIN) {
        std::fprintf(stderr, "llm fetch: %s to download, but only %s of disk space is free there (%s must stay free)\n",
                     gb(missing).c_str(), gb(space.available).c_str(), gb(DISK_MARGIN).c_str());
        return 1;
    }

    int failed = 0;
    for (const auto & f : todo) {
        if (stop) break;
        const bool there = fs::exists(f.dest, ec) && fs::file_size(f.dest, ec) == f.size;
        if (there && !verify) {
            std::printf("  have %s\n", f.dest.string().c_str());
            continue;
        }
        if (there) {
            if (f.sha256.empty()) {
                std::printf("  have %s  (no checksum: not an LFS file)\n", f.dest.string().c_str());
                continue;
            }
            std::fprintf(stderr, "  hashing %s...\n", f.dest.string().c_str());
            const std::string h = sha256_file(f.dest);
            if (h == f.sha256) {
                std::printf("  ok %s  (SHA-256 checked)\n", f.dest.string().c_str());
                continue;
            }
            std::fprintf(stderr, "  %s does not match the Hub's checksum; downloading it again\n", f.dest.string().c_str());
            fs::remove(f.dest, ec);
        }
        std::fprintf(stderr, "  get %s/%s (%s)\n", f.repo.c_str(), f.path.c_str(), gb(f.size).c_str());
        // A try that moved the part forward does not count: only DOWNLOAD_TRIES tries in a row without progress
        // end the file, so a long download on a line that drops now and then still finishes.
        const fs::path part = fs::path(f.dest).concat(".part");
        const auto part_size = [&] { return fs::exists(part, ec) ? uint64_t(fs::file_size(part, ec)) : uint64_t(0); };
        bool ok = false;
        for (int idle = 1; idle <= DOWNLOAD_TRIES && !ok && !stop;) {
            const uint64_t before = part_size();
            ok = download(f, stop);
            if (ok || stop) break;
            idle = part_size() > before ? 1 : idle + 1;
            if (idle > DOWNLOAD_TRIES) break;
            // A dropped network often needs a moment before names resolve again.
            const int wait_s = RETRY_WAIT_S[idle - 2 < 0 ? 0 : idle - 2];
            std::fprintf(stderr, "  try again in %d s (%d of %d tries without progress used)\n", wait_s, idle - 1,
                         DOWNLOAD_TRIES);
            for (int i = 0; i < wait_s * 10 && !stop; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (!ok) ++failed;
    }
    if (stop) return 130;
    if (failed) {
        std::fprintf(stderr, "llm fetch: %d file(s) failed\n", failed);
        return 1;
    }
    std::printf("done: llm models lists it; llm tui uses the largest model\n");
    return 0;
}

}  // namespace llm::fetch
