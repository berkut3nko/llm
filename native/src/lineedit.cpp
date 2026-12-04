#include "lineedit.h"

#include <algorithm>
#include <filesystem>
#include <map>
#include <tuple>

namespace fs = std::filesystem;

namespace llm::lineedit {

// ------------------------------------------------------------------------------------------------ text
std::u32string to_u32(const std::string & s) {
    std::u32string out;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = (unsigned char)s[i];
        int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        char32_t cp = extra ? char32_t(c & (0x3F >> extra)) : c;
        ++i;
        for (; extra > 0 && i < s.size() && ((unsigned char)s[i] & 0xC0) == 0x80; --extra, ++i)
            cp = (cp << 6) | ((unsigned char)s[i] & 0x3F);
        out += extra ? char32_t(0xFFFD) : cp;
    }
    return out;
}

std::string to_utf8(const std::u32string & s) {
    std::string out;
    for (char32_t c : s) {
        if (c < 0x80) {
            out += char(c);
        } else if (c < 0x800) {
            out += char(0xC0 | (c >> 6));
            out += char(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            out += char(0xE0 | (c >> 12));
            out += char(0x80 | ((c >> 6) & 0x3F));
            out += char(0x80 | (c & 0x3F));
        } else {
            out += char(0xF0 | (c >> 18));
            out += char(0x80 | ((c >> 12) & 0x3F));
            out += char(0x80 | ((c >> 6) & 0x3F));
            out += char(0x80 | (c & 0x3F));
        }
    }
    return out;
}

namespace {

bool is_space(char32_t c) {
    return c == ' ' || (c >= 0x09 && c <= 0x0D) || (c >= 0x1C && c <= 0x1F) || c == 0x85 || c == 0xA0 || c == 0x1680 ||
           (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

bool is_ascii_letter(char32_t c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

// Letters: ASCII, and above Latin-1's symbols every code point outside the punctuation, symbol and digit blocks
// (close to Python's str.isalpha for the scripts people type).
bool is_alpha(char32_t c) {
    if (c < 0x80) return is_ascii_letter(c);
    if (c < 0xC0 || c == 0xD7 || c == 0xF7) return false;
    if ((c >= 0x2000 && c <= 0x2BFF) || (c >= 0x3000 && c <= 0x303F) || (c >= 0xFF00 && c <= 0xFF20) ||
        (c >= 0x0660 && c <= 0x0669) || (c >= 0xFE30 && c <= 0xFE4F) || (c >= 0x1F000 && c <= 0x1FAFF))
        return false;
    return true;
}

bool is_upper(char32_t c) {
    return (c >= 'A' && c <= 'Z') || (c >= 0xC0 && c <= 0xDE && c != 0xD7) || (c >= 0x391 && c <= 0x3A9) ||
           (c >= 0x400 && c <= 0x42F);
}

char32_t lower_cp(char32_t c) {
    if (c >= 'A' && c <= 'Z') return c + 32;
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return c + 32;
    if (c >= 0x391 && c <= 0x3A9) return c + 32;
    if (c >= 0x410 && c <= 0x42F) return c + 32;
    if (c >= 0x400 && c <= 0x40F) return c + 80;
    return c;
}

char32_t upper_cp(char32_t c) {
    if (c >= 'a' && c <= 'z') return c - 32;
    if (c >= 0xE0 && c <= 0xFE && c != 0xF7) return c - 32;
    if (c >= 0x3B1 && c <= 0x3C9 && c != 0x3C2) return c - 32;
    if (c >= 0x430 && c <= 0x44F) return c - 32;
    if (c >= 0x450 && c <= 0x45F) return c - 80;
    return c;
}

std::u32string lower(std::u32string s) {
    for (auto & c : s) c = lower_cp(c);
    return s;
}

bool starts_with(const std::u32string & s, const std::u32string & p) { return s.size() >= p.size() && s.compare(0, p.size(), p) == 0; }

const std::map<std::u32string, std::string> & vt_keys() {
    static const std::map<std::u32string, std::string> m = {
        {U"[A", "up"},          {U"[B", "down"},       {U"[C", "right"},      {U"[D", "left"},
        {U"OA", "up"},          {U"OB", "down"},       {U"OC", "right"},      {U"OD", "left"},
        {U"[H", "home"},        {U"[F", "end"},        {U"OH", "home"},       {U"OF", "end"},
        {U"[1~", "home"},       {U"[4~", "end"},       {U"[7~", "home"},      {U"[8~", "end"},
        {U"[2~", "insert"},     {U"[3~", "delete"},    {U"[5~", "pgup"},      {U"[6~", "pgdn"},
        {U"[Z", "shift-tab"},   {U"[1;5C", "ctrl-right"}, {U"[1;5D", "ctrl-left"}, {U"[1;3C", "ctrl-right"},
        {U"[1;3D", "ctrl-left"}, {U"[5C", "ctrl-right"}, {U"[5D", "ctrl-left"},  {U"[1;5A", "up"},
        {U"[1;5B", "down"},     {U"[3;5~", "delete-word"}, {U"[1;2A", "up"},   {U"[1;2B", "down"},
        {U"[1;2C", "right"},    {U"[1;2D", "left"},    {U"[I", "focus-in"},   {U"[O", "focus-out"}};
    return m;
}

key vt(const std::u32string & seq) {
    auto it = vt_keys().find(seq);
    return it == vt_keys().end() ? key{} : key::named(it->second);
}

// An SGR mouse report (after CSI ?1006h): "<button>;<col>;<row>" and M for a press, m for a release. A press of the
// left button, with Shift, Alt or Ctrl or without, is a click; motion, other buttons, the wheel and releases are no key.
key sgr_mouse(const std::u32string & params, char32_t final) {
    int v[3] = {0, 0, 0}, n = 0;
    bool digit = false;
    for (char32_t c : params) {
        if (c >= '0' && c <= '9') {
            if (n < 3 && v[n] < 100000) v[n] = v[n] * 10 + int(c - '0');
            digit = true;
        } else if (c == ';' && digit && n < 3) {
            ++n;
            digit = false;
        } else {
            return {};
        }
    }
    if (n != 2 || !digit || final != 'M' || (v[0] & ~(4 | 8 | 16)) != 0 || v[1] < 1 || v[2] < 1) return {};
    return key::clicked(v[1], v[2]);
}

// Optimal string alignment distance; stops early above limit.
int distance(const std::u32string & a, const std::u32string & b, int limit) {
    if (std::abs(int(a.size()) - int(b.size())) > limit) return limit + 1;
    std::vector<int> prev2, prev(b.size() + 1), cur(b.size() + 1);
    for (size_t j = 0; j <= b.size(); ++j) prev[j] = int(j);
    for (size_t i = 1; i <= a.size(); ++i) {
        cur.assign(b.size() + 1, 0);
        cur[0] = int(i);
        for (size_t j = 1; j <= b.size(); ++j) {
            const int cost = a[i - 1] == b[j - 1] ? 0 : 1;
            cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + cost});
            if (!prev2.empty() && i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1])
                cur[j] = std::min(cur[j], prev2[j - 2] + 1);
        }
        if (*std::min_element(cur.begin(), cur.end()) > limit) return limit + 1;
        prev2 = prev;
        prev = cur;
    }
    return prev[b.size()];
}

}  // namespace

// ------------------------------------------------------------------------------------------------ keys
key key_of(char32_t c) {
    switch (c) {
        case '\r': return key::named("enter");
        case '\n': return key::named("newline");
        case '\t': return key::named("tab");
        case 0x08: case 0x7F: return key::named("backspace");
        case 0x03: return key::named("ctrl-c");
        case 0x11: return key::named("ctrl-q");
        case 0x0C: return key::named("ctrl-l");
        case 0x15: return key::named("ctrl-u");
        case 0x0B: return key::named("ctrl-k");
        case 0x17: return key::named("ctrl-w");
        case 0x01: return key::named("home");
        case 0x05: return key::named("end");
        case 0x04: return key::named("ctrl-d");
        case 0x02: return key::named("left");
        case 0x06: return key::named("right");
        case 0x10: return key::named("up");
        case 0x0E: return key::named("down");
        default: break;
    }
    return c >= ' ' ? key::named(to_utf8(std::u32string(1, c))) : key{};
}

std::pair<key, size_t> parse_vt(const std::u32string & s) {
    if (s.empty()) return {key{}, 0};
    const char32_t ch = s[0];
    if (ch != 0x1B) return {key_of(ch), 1};
    if (s.size() == 1) return {key{}, 0};
    if (starts_with(s, U"\x1b[200~")) {
        const size_t end = s.find(U"\x1b[201~");
        if (end == std::u32string::npos) return {key{}, 0};
        return {key::pasted(to_utf8(s.substr(6, end - 6))), end + 6};
    }
    const char32_t nxt = s[1];
    if (nxt == '[') {
        size_t i = 2;
        while (i < s.size() && !(s[i] >= '@' && s[i] <= '~')) ++i;
        if (i >= s.size()) return {key{}, 0};
        if (s.size() > 2 && s[2] == '<') return {sgr_mouse(s.substr(3, i - 3), s[i]), i + 1};
        return {vt(s.substr(1, i)), i + 1};
    }
    if (nxt == 'O') {
        if (s.size() < 3) return {key{}, 0};
        return {vt(s.substr(1, 2)), 3};
    }
    if (nxt == '\r' || nxt == '\n') return {key::named("newline"), 2};  // Alt+Enter
    if (nxt == 0x7F) return {key::named("ctrl-w"), 2};                   // Alt+Backspace
    if (nxt == 'b' || nxt == 'B') return {key::named("ctrl-left"), 2};
    if (nxt == 'f' || nxt == 'F') return {key::named("ctrl-right"), 2};
    if (nxt == 0x1B) return {key::named("esc"), 1};
    return {key{}, 2};  // an unknown Alt+key: swallowed instead of inserting garbage
}

// ------------------------------------------------------------------------------------------------ vocabulary
void vocabulary::add_text(const std::string & text, int weight) {
    const std::u32string t = to_u32(text);
    auto in_class = [](char32_t c) { return is_ascii_letter(c) || (c >= '0' && c <= '9') || c == '_' || c == '\'' || c == '-'; };
    for (size_t i = 0; i < t.size();) {
        if (!is_ascii_letter(t[i])) { ++i; continue; }
        size_t j = i + 1;
        while (j < t.size() && in_class(t[j])) ++j;
        if (j - i >= 3) {
            const std::u32string w = t.substr(i, j - i), k = lower(w);
            auto it = index_.find(k);
            if (it == index_.end()) {
                index_[k] = counts_.size();
                counts_.push_back({k, weight});
            } else {
                counts_[it->second].second += weight;
            }
            if (!spelling_.count(k) || w == k) spelling_[k] = w;
            i = j;
        } else {
            ++i;
        }
    }
}

bool vocabulary::known(const std::string & word) const { return index_.count(lower(to_u32(word))) > 0; }

std::string vocabulary::complete(const std::string & prefix) const {
    const std::u32string pre = to_u32(prefix), p = lower(pre);
    if (p.size() < 3) return "";
    const std::u32string * best = nullptr;
    int n = 0;
    for (const auto & [k, c] : counts_)
        if (c > n && k.size() > p.size() && starts_with(k, p)) { best = &k; n = c; }
    if (!best) return "";
    auto sp = spelling_.find(*best);
    const std::u32string word = sp == spelling_.end() ? *best : sp->second;
    return starts_with(lower(word), p) ? to_utf8(word.substr(pre.size())) : "";
}

std::string vocabulary::correct(const std::string & word) const {
    const std::u32string orig = to_u32(word), w = lower(orig);
    if (w.size() < 4 || index_.count(w)) return "";
    for (char32_t c : w)
        if (!is_alpha(c)) return "";
    const int limit = w.size() < 7 ? 1 : 2;
    std::vector<std::tuple<int, int, std::u32string>> scored;
    for (const auto & [k, c] : counts_) {
        if (std::abs(int(k.size()) - int(w.size())) > limit) continue;
        // Typos rarely change the first letter, except by swapping the first two.
        const bool swapped_head = k.size() >= 2 && k[0] == w[1] && k[1] == w[0];
        if (k[0] != w[0] && !swapped_head) continue;
        const int d = distance(w, k, limit);
        if (d <= limit) scored.push_back({d, -c, k});
    }
    if (scored.empty()) return "";
    std::sort(scored.begin(), scored.end());
    const auto & best = scored[0];
    if (scored.size() > 1 && std::get<0>(scored[1]) == std::get<0>(best) && std::get<1>(scored[1]) == std::get<1>(best))
        return "";  // a tie: no clear guess
    auto sp = spelling_.find(std::get<2>(best));
    std::u32string fixed = sp == spelling_.end() ? std::get<2>(best) : sp->second;
    if (is_upper(orig[0]) && !fixed.empty()) fixed[0] = upper_cp(fixed[0]);
    return to_utf8(fixed);
}

// ------------------------------------------------------------------------------------------------ editor
editor::editor(std::vector<std::string> history, completer_fn completer)
    : history_(std::move(history)), hist_idx_(history_.size()), completer_(std::move(completer)) {}

std::string editor::text() const { return to_utf8(buf_); }

void editor::set_text(const std::string & text) {
    buf_ = to_u32(text);
    cursor_ = buf_.size();
}

void editor::insert(const std::string & text) {
    const std::u32string t = to_u32(text);
    buf_.insert(cursor_, t);
    cursor_ += t.size();
}

bool editor::suggest(suggestion & out) const {
    if (!vocab_ || cursor_ != buf_.size() || buf_.empty()) return false;
    if (buf_[0] == '/' || buf_[0] == '!') return false;
    if (buf_.back() == ' ') {
        size_t end = buf_.size();
        while (end > 0 && buf_[end - 1] == ' ') --end;
        size_t start = end;
        while (start > 0 && !is_space(buf_[start - 1])) --start;
        const std::u32string word = buf_.substr(start, end - start);
        if (word.empty()) return false;
        for (char32_t c : word)
            if (!is_alpha(c)) return false;
        const std::u32string fix = to_u32(vocab_->correct(to_utf8(word)));
        if (fix.empty() || fix == word) return false;
        out = {true, fix, start, end};
        return true;
    }
    size_t start = buf_.size();
    while (start > 0 && !is_space(buf_[start - 1])) --start;
    const std::u32string word = buf_.substr(start);
    if (!word.empty() && std::u32string(U"@/~.-").find(word[0]) != std::u32string::npos) return false;
    if (word.find_first_of(U"/\\:") != std::u32string::npos) return false;
    const std::u32string rest = to_u32(vocab_->complete(to_utf8(word)));
    if (rest.empty()) return false;
    out = {false, rest, 0, 0};
    return true;
}

std::string editor::ghost() const {
    suggestion s;
    if (!suggest(s)) return "";
    return s.fix ? "\xE2\x86\x92 " + to_utf8(s.text) : to_utf8(s.text);
}

bool editor::accept_suggestion() {
    suggestion s;
    if (!suggest(s)) return false;
    if (!s.fix) {
        insert(to_utf8(s.text));
    } else {
        buf_.replace(s.start, s.end - s.start, s.text);
        cursor_ = buf_.size();
    }
    return true;
}

size_t editor::word_left() const {
    size_t i = cursor_;
    while (i > 0 && is_space(buf_[i - 1])) --i;
    while (i > 0 && !is_space(buf_[i - 1])) --i;
    return i;
}

size_t editor::word_right() const {
    size_t i = cursor_;
    const size_t n = buf_.size();
    while (i < n && is_space(buf_[i])) ++i;
    while (i < n && !is_space(buf_[i])) ++i;
    return i;
}

void editor::hist_go(long idx) {
    if (history_.empty()) return;
    if (hist_idx_ == history_.size()) draft_ = buf_;  // keep what was being typed
    hist_idx_ = size_t(std::max(0L, std::min(long(history_.size()), idx)));
    buf_ = hist_idx_ < history_.size() ? to_u32(history_[hist_idx_]) : draft_;
    cursor_ = buf_.size();
}

void editor::replace(size_t start, const std::u32string & text) {
    buf_.replace(start, cursor_ - start, text);
    cursor_ = start + text.size();
}

action editor::tab(int step) {
    if (cycle_) {
        const size_t n = cycle_->cands.size();
        cycle_->idx = size_t((long(cycle_->idx) + step + long(n)) % long(n));
        replace(cycle_->start, cycle_->cands[cycle_->idx]);
        return {};
    }
    if (!completer_) return {};
    auto [start, raw] = completer_(to_utf8(buf_.substr(0, cursor_)));
    if (raw.empty()) return {};
    start = std::min(start, cursor_);
    std::vector<std::u32string> cands;
    for (const auto & c : raw) cands.push_back(to_u32(c));
    if (cands.size() == 1) {
        const std::u32string & one = cands[0];
        const bool dir = !one.empty() && (one.back() == '/' || one.back() == '\\');
        replace(start, dir ? one : one + U" ");
        return {};
    }
    const std::u32string typed = buf_.substr(start, cursor_ - start);
    std::u32string common = cands[0];
    for (const auto & c : cands) {
        size_t i = 0;
        while (i < common.size() && i < c.size() && common[i] == c[i]) ++i;
        common.resize(i);
    }
    if (common.size() > typed.size() && starts_with(lower(common), lower(typed))) {
        replace(start, common);
        return {"show", "", raw};
    }
    cycle_ = std::make_unique<cycle>(cycle{start, cands, step > 0 ? 0 : cands.size() - 1});
    replace(start, cands[cycle_->idx]);
    return {"show", "", raw};
}

action editor::feed(const key & k) {
    if (k.none()) return {};
    if (k.is_paste) {
        cycle_.reset();
        std::string t;
        for (size_t i = 0; i < k.paste.size(); ++i) {
            if (k.paste[i] == '\r') {
                t += '\n';
                if (i + 1 < k.paste.size() && k.paste[i + 1] == '\n') ++i;
            } else {
                t += k.paste[i];
            }
        }
        while (!t.empty() && t.back() == '\n') t.pop_back();
        insert(t);
        return {};
    }
    const std::string & name = k.name;
    if (name == "focus-in" || name == "focus-out" || name == "click") return {};  // no edit: a Tab cycle goes on
    if (name == "tab") {
        if (!cycle_ && accept_suggestion()) return {};  // the hint first; file completion where there is none
        return tab(1);
    }
    if (name == "shift-tab") return tab(-1);
    cycle_.reset();
    if (name == "enter") {
        if (!buf_.empty() && buf_.back() == '\\' && cursor_ == buf_.size()) {  // a trailing backslash continues the line
            buf_.back() = '\n';
            return {};
        }
        const std::string line = text();
        bool blank = true;
        for (char32_t c : buf_) blank = blank && is_space(c);
        if (!blank && (history_.empty() || history_.back() != line)) history_.push_back(line);
        buf_.clear();
        cursor_ = 0;
        draft_.clear();
        hist_idx_ = history_.size();
        return {"submit", line, {}};
    }
    if (name == "newline") {
        insert("\n");
    } else if (name == "ctrl-c") {
        if (buf_.empty()) return {"interrupt", "", {}};
        buf_.clear();
        cursor_ = 0;
    } else if (name == "ctrl-q" || name == "eof") {
        return {"interrupt", "", {}};
    } else if (name == "ctrl-d") {
        if (buf_.empty()) return {"interrupt", "", {}};
        if (cursor_ < buf_.size()) buf_.erase(cursor_, 1);
    } else if (name == "ctrl-l") {
        return {"clear_screen", "", {}};
    } else if (name == "ctrl-u" || name == "esc") {
        buf_.clear();
        cursor_ = 0;
    } else if (name == "ctrl-k") {
        buf_.erase(cursor_);
    } else if (name == "ctrl-w") {
        const size_t i = word_left();
        buf_.erase(i, cursor_ - i);
        cursor_ = i;
    } else if (name == "delete-word") {
        buf_.erase(cursor_, word_right() - cursor_);
    } else if (name == "backspace") {
        if (cursor_ > 0) {
            buf_.erase(cursor_ - 1, 1);
            --cursor_;
        }
    } else if (name == "delete") {
        if (cursor_ < buf_.size()) buf_.erase(cursor_, 1);
    } else if (name == "left") {
        if (cursor_ > 0) --cursor_;
    } else if (name == "right") {
        if (cursor_ < buf_.size() || !accept_suggestion()) cursor_ = std::min(buf_.size(), cursor_ + 1);  // at the end, Right takes the hint
    } else if (name == "ctrl-left") {
        cursor_ = word_left();
    } else if (name == "ctrl-right") {
        cursor_ = word_right();
    } else if (name == "home") {
        cursor_ = 0;
    } else if (name == "end") {
        if (cursor_ == buf_.size()) accept_suggestion();
        cursor_ = buf_.size();
    } else if (name == "up") {
        hist_go(long(hist_idx_) - 1);
    } else if (name == "down") {
        hist_go(long(hist_idx_) + 1);
    } else if (name == "pgup") {
        hist_go(0);
    } else if (name == "pgdn") {
        hist_go(long(history_.size()));
    } else {
        const std::u32string c = to_u32(name);
        if (c.size() == 1 && c[0] >= ' ') insert(name);
    }
    return {};
}

// ------------------------------------------------------------------------------------------------ completion helpers
std::vector<std::string> fuzzy_files(const std::string & query, const std::vector<std::string> & files, size_t limit) {
    std::u32string q = lower(to_u32(query));
    std::replace(q.begin(), q.end(), char32_t('\\'), char32_t('/'));
    if (q.empty()) {
        std::vector<std::tuple<long, std::u32string, std::string>> order;
        for (const auto & f : files) {
            const std::u32string fl = lower(to_u32(f));
            order.push_back({long(std::count(f.begin(), f.end(), '/')), fl, f});
        }
        std::stable_sort(order.begin(), order.end(), [](const auto & a, const auto & b) {
            return std::tie(std::get<0>(a), std::get<1>(a)) < std::tie(std::get<0>(b), std::get<1>(b));
        });
        std::vector<std::string> out;
        for (size_t i = 0; i < order.size() && i < limit; ++i) out.push_back(std::get<2>(order[i]));
        return out;
    }
    std::vector<std::tuple<int, size_t, std::u32string, std::string>> scored;
    for (const auto & f : files) {
        const std::u32string fu = to_u32(f), fl = lower(fu);
        const size_t slash = fl.rfind('/');
        const std::u32string base = slash == std::u32string::npos ? fl : fl.substr(slash + 1);
        int rank;
        if (starts_with(fl, q)) rank = 0;
        else if (starts_with(base, q)) rank = 1;
        else if (base.find(q) != std::u32string::npos) rank = 2;
        else if (fl.find(q) != std::u32string::npos) rank = 3;
        else {
            size_t at = 0;
            bool all = true;
            for (char32_t c : q) {
                const size_t p = fl.find(c, at);
                if (p == std::u32string::npos) { all = false; break; }
                at = p + 1;
            }
            if (!all) continue;
            rank = 4;
        }
        scored.push_back({rank, fu.size(), fl, f});
    }
    std::sort(scored.begin(), scored.end());
    if (!scored.empty() && std::get<0>(scored[0]) < 4)  // loose letter-order hits only when nothing better exists
        scored.erase(std::remove_if(scored.begin(), scored.end(), [](const auto & x) { return std::get<0>(x) >= 4; }),
                     scored.end());
    std::vector<std::string> out;
    for (size_t i = 0; i < scored.size() && i < limit; ++i) out.push_back(std::get<3>(scored[i]));
    return out;
}

std::vector<std::string> complete_path(const std::string & fragment, const std::string & base_dir, size_t limit) {
    const bool backslash = fragment.find('\\') != std::string::npos && fragment.find('/') == std::string::npos;
    const char sep = backslash ? '\\' : '/';
    const size_t s1 = fragment.rfind('/'), s2 = fragment.rfind('\\');
    const size_t cut = (s1 == std::string::npos && s2 == std::string::npos)
                           ? 0
                           : std::max(s1 == std::string::npos ? 0 : s1 + 1, s2 == std::string::npos ? 0 : s2 + 1);
    const std::string head = fragment.substr(0, cut), tail = fragment.substr(cut);
    const fs::path base = fs::path(std::u8string(base_dir.begin(), base_dir.end()));
    const fs::path d = head.empty() ? base : base / fs::path(std::u8string(head.begin(), head.end()));
    std::error_code ec;
    std::vector<std::pair<std::u32string, std::string>> names;
    for (auto it = fs::directory_iterator(d, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        const std::u8string u = it->path().filename().u8string();
        const std::string n(u.begin(), u.end());
        names.push_back({lower(to_u32(n)), n});
    }
    if (ec && names.empty()) return {};
    std::sort(names.begin(), names.end());
    const std::u32string t = lower(to_u32(tail));
    std::vector<std::string> out;
    for (const auto & [low, n] : names) {
        if (!starts_with(low, t) || (!n.empty() && n[0] == '.' && (tail.empty() || tail[0] != '.'))) continue;
        const bool dir = fs::is_directory(d / fs::path(std::u8string(n.begin(), n.end())), ec);
        out.push_back(head + n + (dir ? std::string(1, sep) : ""));
        if (out.size() >= limit) break;
    }
    return out;
}

}  // namespace llm::lineedit
