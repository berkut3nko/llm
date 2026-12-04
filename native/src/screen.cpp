#include "screen.h"

#include "screen_backend.h"

#include <zlib.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <set>
#include <thread>

namespace fs = std::filesystem;

namespace llm::screen {

namespace {

std::string lower(std::string s) {
    for (auto & c : s) c = char(std::tolower((unsigned char)c));
    return s;
}

std::string trim(const std::string & s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

std::string cut(const std::string & s, size_t n) { return s.size() <= n ? s : s.substr(0, n); }

std::string name_of(const window & w) { return w.title.empty() ? "#" + std::to_string(w.id) : w.title; }

std::set<long> & own_pids() {
    static std::set<long> pids = backend::own_pids();
    return pids;
}

bool is_own(const window & w) {
    if (w.id && w.id == backend::own_terminal()) return true;
    if (own_pids().count(w.pid)) return true;
    return lower(w.title).rfind("llm tui", 0) == 0;
}

region clip(const region & r, int W, int H, const char * what) {
    const int x0 = std::max(0, r.x), y0 = std::max(0, r.y);
    const int x1 = std::min(W, r.x + r.w), y1 = std::min(H, r.y + r.h);
    if (x1 <= x0 || y1 <= y0)
        throw error("region " + std::to_string(r.x) + "," + std::to_string(r.y) + "," + std::to_string(r.w) + "," +
                    std::to_string(r.h) + " is outside the " + what + " (" + std::to_string(W) + "x" +
                    std::to_string(H) + "); pick x, y inside it");
    return {x0, y0, x1 - x0, y1 - y0};
}

std::vector<uint8_t> crop(const std::vector<uint8_t> & bgra, int W, const region & r) {
    std::vector<uint8_t> out(size_t(r.w) * r.h * 4);
    for (int row = 0; row < r.h; ++row)
        std::memcpy(out.data() + size_t(row) * r.w * 4, bgra.data() + (size_t(r.y + row) * W + r.x) * 4, size_t(r.w) * 4);
    return out;
}

// ------------------------------------------------------------------------------------------------ PNG
void put_be32(std::string & s, uint32_t v) {
    s += char(v >> 24); s += char(v >> 16); s += char(v >> 8); s += char(v);
}

std::string chunk(const char * tag, const std::string & data) {
    std::string out;
    put_be32(out, uint32_t(data.size()));
    std::string body = std::string(tag, 4) + data;
    out += body;
    put_be32(out, uint32_t(crc32(0L, reinterpret_cast<const Bytef *>(body.data()), uInt(body.size()))));
    return out;
}

void save_rgb_png(const fs::path & path, int w, int h, const std::vector<uint8_t> & rgb) {
    const size_t stride = size_t(w) * 3;
    std::vector<uint8_t> raw(size_t(h) * (stride + 1));
    for (int y = 0; y < h; ++y) {
        raw[size_t(y) * (stride + 1)] = 0;
        std::memcpy(raw.data() + size_t(y) * (stride + 1) + 1, rgb.data() + size_t(y) * stride, stride);
    }
    uLongf n = compressBound(uLong(raw.size()));
    std::string z(n, '\0');
    if (compress2(reinterpret_cast<Bytef *>(z.data()), &n, raw.data(), uLong(raw.size()), 6) != Z_OK)
        throw error("could not compress the PNG");
    z.resize(n);
    std::string ihdr;
    put_be32(ihdr, uint32_t(w));
    put_be32(ihdr, uint32_t(h));
    ihdr += std::string("\x08\x02\x00\x00\x00", 5);
    std::error_code ec;
    fs::create_directories(fs::absolute(path, ec).parent_path(), ec);
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) throw error("cannot write " + path.string());
    f << std::string("\x89PNG\r\n\x1a\n", 8) << chunk("IHDR", ihdr) << chunk("IDAT", z) << chunk("IEND", "");
    if (!f) throw error("cannot write " + path.string());
}

uint32_t be32(const uint8_t * p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

// 8-bit RGB or RGBA, not interlaced: what save_png and most screenshot tools write.
std::vector<uint8_t> read_png(const fs::path & path, int & w, int & h) {
    std::ifstream f(path, std::ios::binary);
    const std::string blob((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const auto * b = reinterpret_cast<const uint8_t *>(blob.data());
    if (blob.size() < 8 || blob.compare(0, 8, std::string("\x89PNG\r\n\x1a\n", 8)) != 0)
        throw error(path.string() + " is not a PNG file");
    size_t pos = 8;
    std::string idat;
    int bpp = 0;
    w = h = 0;
    while (pos + 8 <= blob.size()) {
        const uint32_t n = be32(b + pos);
        const std::string tag = blob.substr(pos + 4, 4);
        if (pos + 12 + n > blob.size()) break;
        const uint8_t * body = b + pos + 8;
        if (tag == "IHDR") {
            w = int(be32(body));
            h = int(be32(body + 4));
            if (body[8] != 8 || (body[9] != 2 && body[9] != 6) || body[12] != 0)
                throw error(path.string() + ": only 8-bit RGB or RGBA PNGs without interlacing are supported");
            bpp = body[9] == 2 ? 3 : 4;
        } else if (tag == "IDAT") {
            idat.append(reinterpret_cast<const char *>(body), n);
        } else if (tag == "IEND") {
            break;
        }
        pos += 12 + n;
    }
    if (!w || !h) throw error(path.string() + ": the PNG has no IHDR chunk");
    const size_t stride = size_t(w) * bpp;
    std::vector<uint8_t> data((stride + 1) * h);
    uLongf len = uLongf(data.size());
    if (uncompress(data.data(), &len, reinterpret_cast<const Bytef *>(idat.data()), uLong(idat.size())) != Z_OK ||
        len < data.size())
        throw error(path.string() + ": truncated PNG data");
    std::vector<uint8_t> px(stride * h), prev(stride, 0);
    for (int y = 0; y < h; ++y) {
        const uint8_t ft = data[size_t(y) * (stride + 1)];
        uint8_t * line = px.data() + size_t(y) * stride;
        std::memcpy(line, data.data() + size_t(y) * (stride + 1) + 1, stride);
        for (size_t i = 0; i < stride; ++i) {
            const int a = i >= size_t(bpp) ? line[i - bpp] : 0, up = prev[i], c = i >= size_t(bpp) ? prev[i - bpp] : 0;
            int add = 0;
            if (ft == 1) add = a;
            else if (ft == 2) add = up;
            else if (ft == 3) add = (a + up) >> 1;
            else if (ft == 4) {
                const int p = a + up - c, pa = std::abs(p - a), pb = std::abs(p - up), pc = std::abs(p - c);
                add = pa <= pb && pa <= pc ? a : pb <= pc ? up : c;
            }
            line[i] = uint8_t(line[i] + add);
        }
        std::memcpy(prev.data(), line, stride);
    }
    if (bpp == 3) return px;
    std::vector<uint8_t> rgb(size_t(w) * h * 3);
    for (size_t i = 0, n = size_t(w) * h; i < n; ++i) std::memcpy(&rgb[i * 3], &px[i * 4], 3);
    return rgb;
}

// Averages k x k blocks.
std::vector<uint8_t> box(const std::vector<uint8_t> & rgb, int w, int h, int k, int & ow, int & oh) {
    ow = w / k;
    oh = h / k;
    std::vector<uint8_t> out(size_t(ow) * oh * 3);
    for (int oy = 0; oy < oh; ++oy)
        for (int ox = 0; ox < ow; ++ox)
            for (int c = 0; c < 3; ++c) {
                int sum = 0;
                for (int dy = 0; dy < k; ++dy)
                    for (int dx = 0; dx < k; ++dx) sum += rgb[(size_t(oy * k + dy) * w + ox * k + dx) * 3 + c];
                out[(size_t(oy) * ow + ox) * 3 + c] = uint8_t(sum / (k * k));
            }
    return out;
}

// For each of nn output samples, the first and the last source sample it covers (a resample below 2x).
std::vector<std::pair<int, int>> pairs(int n, int nn) {
    std::vector<std::pair<int, int>> r;
    for (int j = 0; j < nn; ++j) {
        const int a = std::min(n - 1, int(int64_t(j) * n / nn));
        const int ceil = int((int64_t(j + 1) * n + nn - 1) / nn);
        r.push_back({a, std::min(n - 1, std::max(a, ceil - 1))});
    }
    return r;
}

std::vector<uint8_t> pair_resample(const std::vector<uint8_t> & rgb, int w, int h, int nw, int nh) {
    const auto xp = pairs(w, nw), yp = pairs(h, nh);
    std::vector<uint8_t> out(size_t(nw) * nh * 3);
    for (int j = 0; j < nh; ++j) {
        const auto [a, b] = yp[j];
        for (int i = 0; i < nw; ++i)
            for (int c = 0; c < 3; ++c) {
                auto at = [&](int row, int col) { return int(rgb[(size_t(row) * w + col) * 3 + c]); };
                const int v0 = a != b ? at(a, xp[i].first) + at(b, xp[i].first) : at(a, xp[i].first);
                const int v1 = a != b ? at(a, xp[i].second) + at(b, xp[i].second) : at(a, xp[i].second);
                out[(size_t(j) * nw + i) * 3 + c] = uint8_t((v0 + v1) >> (a != b ? 2 : 1));
            }
    }
    return out;
}

}  // namespace

// ------------------------------------------------------------------------------------------------ windows
std::vector<window> list_windows(bool include_minimized) { return backend::list(include_minimized); }

window refresh(const window & w) {
    if (!backend::exists(w.id)) throw error("window '" + name_of(w) + "' no longer exists; run: llm win list");
    return backend::info(w.id);
}

window find_window(const std::string & query) {
    const std::string q = trim(query);
    if (q.empty()) throw error("empty window query; use a title part, exe:<name>, pid:<n> or #<id>");
    const std::string low = lower(q);
    if (q[0] == '#') {
        uint64_t id = 0;
        try {
            id = std::stoull(q.substr(1), nullptr, 0);
        } catch (const std::exception &) {
            throw error("bad window id '" + q + "'; use #123456 or #0x1e240");
        }
        if (!backend::exists(id)) throw error("no window with id " + q + "; run: llm win list");
        window w = backend::info(id);
        w.ambiguous = false;
        return w;
    }
    const auto wins = backend::list(true);
    std::vector<window> hits;
    std::string what;
    const bool by_pid = low.rfind("pid:", 0) == 0, by_exe = low.rfind("exe:", 0) == 0;
    if (by_pid) {
        long pid = 0;
        try {
            pid = std::stol(trim(q.substr(4)));
        } catch (const std::exception &) {
            throw error("bad pid in '" + q + "'; use pid:1234");
        }
        for (const auto & w : wins)
            if (w.pid == pid) hits.push_back(w);
        what = "process id " + std::to_string(pid);
    } else if (by_exe) {
        std::string exe = trim(low.substr(4));
#if defined(_WIN32)
        if (exe.size() < 4 || exe.compare(exe.size() - 4, 4, ".exe") != 0) exe += ".exe";
#endif
        for (const auto & w : wins)
            if (lower(w.process) == exe) hits.push_back(w);
        what = "program " + exe;
    } else {
        for (const auto & w : wins)
            if (lower(w.title).find(low) != std::string::npos) hits.push_back(w);
        what = "title containing '" + q + "'";
    }
    if (!by_pid) {
        std::vector<window> mine, rest;
        for (auto & w : hits) (is_own(w) ? mine : rest).push_back(w);
        hits = rest;
        if (!mine.empty() && hits.empty())
            throw error("'" + q + "' only matches the agent's own window ('" + cut(mine[0].title, 40) +
                        "'); use a more specific title or the #id from: llm win list");
    }
    if (hits.empty()) {
        std::string sample;
        int n = 0;
        for (const auto & w : wins) {
            if (n >= 8 || is_own(w)) continue;
            sample += (sample.empty() ? "" : ", ") + ("'" + cut(w.title, 40) + "'");
            ++n;
        }
        throw error("no window with " + what + "; open windows: " + (sample.empty() ? "none" : sample) +
                    "; run: llm win list");
    }
    // The exact title first, then front to back; the foreground window is never preferred for its own sake.
    std::stable_sort(hits.begin(), hits.end(),
                     [&](const window & a, const window & b) { return (lower(a.title) == low) > (lower(b.title) == low); });
    window best = hits[0];
    best.ambiguous = !by_pid && !by_exe && hits.size() > 1 && lower(best.title) != low;
    for (size_t i = 1; i < hits.size() && i <= 10; ++i) best.others.push_back({hits[i].id, hits[i].title});
    return best;
}

window wait_window(const std::string & query, double timeout_s) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(int64_t(timeout_s * 1000));
    for (;;) {
        try {
            return find_window(query);
        } catch (const error &) {
            if (std::chrono::steady_clock::now() >= end) {
                char t[32];
                std::snprintf(t, sizeof t, "%g", timeout_s);
                throw error("no window matching '" + query + "' appeared within " + t +
                            "s; check that the program started (llm win list), or wait longer");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
    }
}

std::vector<monitor> monitors() { return backend::monitors(); }

// ------------------------------------------------------------------------------------------------ capture
bool looks_flat(const std::vector<uint8_t> & bgra) {
    const size_t n = bgra.size() / 4;
    if (!n) return true;
    const size_t step = std::max<size_t>(1, n / 4096);
    std::set<uint32_t> colors;
    for (size_t i = 0; i < n; i += step) {
        colors.insert(uint32_t(bgra[i * 4]) | uint32_t(bgra[i * 4 + 1]) << 8 | uint32_t(bgra[i * 4 + 2]) << 16);
        if (colors.size() > 2) return false;
    }
    return true;
}

void save_png(const fs::path & path, int w, int h, const std::vector<uint8_t> & bgra) {
    const size_t n = size_t(w) * h;
    if (bgra.size() < n * 4) throw error("save_png: too few pixels for " + std::to_string(w) + "x" + std::to_string(h));
    std::vector<uint8_t> rgb(n * 3);
    for (size_t i = 0; i < n; ++i) {
        rgb[i * 3] = bgra[i * 4 + 2];
        rgb[i * 3 + 1] = bgra[i * 4 + 1];
        rgb[i * 3 + 2] = bgra[i * 4];
    }
    save_rgb_png(path, w, h, rgb);
}

shot capture_window(const window & w, const fs::path & out, std::optional<region> part) {
    const window now = refresh(w);
    if (now.minimized)
        throw error("'" + name_of(now) + "' is minimized; run: llm win '" + now.title + "' restore");
    backend::image img = backend::grab_window(now.id);
    region r{0, 0, img.w, img.h};
    if (part) r = clip(*part, img.w, img.h, "window");
    if (r.w != img.w || r.h != img.h) img.bgra = crop(img.bgra, img.w, r);
    save_png(out, r.w, r.h, img.bgra);
    return {out, r.w, r.h, 0, 0, looks_flat(img.bgra)};
}

shot capture_screen(const fs::path & out, int monitor_n, std::optional<region> part) {
    region base;
    if (monitor_n) {
        const auto mons = backend::monitors();
        if (monitor_n < 1 || monitor_n > int(mons.size()))
            throw error("no monitor " + std::to_string(monitor_n) + "; this desktop has " + std::to_string(mons.size()) +
                        " (1 = primary)");
        const monitor & m = mons[size_t(monitor_n - 1)];
        base = {m.x, m.y, m.w, m.h};
    } else {
        base = backend::desktop();
    }
    region r = base;
    if (part) {
        const region c = clip({part->x - base.x, part->y - base.y, part->w, part->h}, base.w, base.h, "screen area");
        r = {base.x + c.x, base.y + c.y, c.w, c.h};
    }
    const backend::image img = backend::grab_screen(r.x, r.y, r.w, r.h);
    save_png(out, img.w, img.h, img.bgra);
    return {out, img.w, img.h, r.x, r.y, looks_flat(img.bgra)};
}

std::pair<fs::path, double> downscale_for_vision(const fs::path & png, int max_side) {
    int w = 0, h = 0;
    std::vector<uint8_t> rgb = read_png(png, w, h);
    if (std::max(w, h) <= max_side) return {png, 1.0};
    const double s = double(max_side) / std::max(w, h);
    const int nw = std::max(1, int(std::nearbyint(w * s))), nh = std::max(1, int(std::nearbyint(h * s)));
    const int k = std::min(w / nw, h / nh);
    int cw = w, ch = h;
    if (k >= 2) rgb = box(rgb, w, h, k, cw, ch);
    if (cw != nw || ch != nh) rgb = pair_resample(rgb, cw, ch, nw, nh);
    fs::path out = png;
    out.replace_extension(".vision.png");
    save_rgb_png(out, nw, nh, rgb);
    return {out, double(nw) / w};
}

// ------------------------------------------------------------------------------------------------ actions
bool focus(const window & w) { return backend::focus(refresh(w).id); }

static window settle(uint64_t id, int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    return backend::info(id);
}

window restore(const window & w) { const uint64_t id = refresh(w).id; backend::show(id, "restore"); return settle(id, 250); }
window minimize(const window & w) { const uint64_t id = refresh(w).id; backend::show(id, "minimize"); return settle(id, 250); }
window maximize(const window & w) { const uint64_t id = refresh(w).id; backend::show(id, "maximize"); return settle(id, 250); }
bool close(const window & w, double wait_s) { return backend::close(refresh(w).id, wait_s); }
window move(const window & w, int x, int y) { const uint64_t id = refresh(w).id; backend::move(id, x, y); return settle(id, 100); }
window resize(const window & w, int width, int height) {
    const uint64_t id = refresh(w).id;
    backend::resize(id, width, height);
    return settle(id, 100);
}

void key(const window & w, const std::string & combo) { backend::key(refresh(w), combo); }
void type_text(const window & w, const std::string & text) { backend::type_text(refresh(w), text); }

void click(const window & w, int x, int y, const std::string & button, bool twice) {
    if (button != "left" && button != "right" && button != "middle")
        throw error("unknown mouse button '" + button + "'; use left, right or middle");
    const window now = refresh(w);
    if (x < 0 || y < 0 || x >= now.w || y >= now.h)
        throw error("point (" + std::to_string(x) + ", " + std::to_string(y) + ") is outside '" + name_of(now) +
                    "' (size " + std::to_string(now.w) + "x" + std::to_string(now.h) +
                    "); coordinates are relative to the window's top-left, as in its screenshot");
    backend::click(now, x, y, button, twice);
}

void scroll(const window & w, int notches, std::optional<int> x, std::optional<int> y) {
    const window now = refresh(w);
    backend::scroll(now, notches, x.value_or(now.w / 2), y.value_or(now.h / 2));
}

std::vector<control> controls(const window & w, int max_items) { return backend::controls(refresh(w), max_items); }

std::string press(const window & w, const std::string & name, int index) {
    if (name.empty()) throw error("press needs a control name; run: llm win '<title>' controls");
    return backend::press(refresh(w), name, index);
}

}  // namespace llm::screen
