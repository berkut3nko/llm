"""Zero-dependency Web Search, Documentation Extractor & Library Version Checker for local LLMs.

Designed to save tokens and wall-clock time on local iGPU inference:
  - Strips navigation/scripts/boilerplate HTML into clean Markdown-like text.
  - Extracts only query-relevant sections when reading large documentation pages.
  - Checks GitHub Releases / Tags and PyPI directly for exact library versions & changelogs.
  - Caches responses on disk (logs/web_cache/) so repeated lookups take 0 ms.

CLI usage:
  python harness/web_tools.py search "Vulkan dynamic rendering vkCmdBeginRendering" [--max 6] [--fetch 2]
  python harness/web_tools.py fetch "https://github.com/KhronosGroup/Vulkan-Headers" [--query "VK_KHR"] [--max-chars 5000]
  python harness/web_tools.py lib vma [--repo GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator]
"""
import argparse
import concurrent.futures
import hashlib
import html
from html.parser import HTMLParser
import json
import os
import re
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import core  # noqa: E402

CACHE_DIR = os.path.join(core.LOGS, "web_cache")
DEFAULT_TTL_S = 6 * 3600  # 6 hours
USER_AGENT = (
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
    "AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36"
)

# Curated C++ / Vulkan / GameDev / AI repositories for instant version & release-notes resolution
KNOWN_LIBS = {
    "vulkan-headers": "KhronosGroup/Vulkan-Headers",
    "vulkan-loader": "KhronosGroup/Vulkan-Loader",
    "vulkan-validationlayers": "KhronosGroup/Vulkan-ValidationLayers",
    "volk": "zeux/volk",
    "vma": "GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator",
    "vulkanmemoryallocator": "GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator",
    "vk-bootstrap": "charles-lunarg/vk-bootstrap",
    "glfw": "glfw/glfw",
    "sdl": "libsdl-org/SDL",
    "sdl3": "libsdl-org/SDL",
    "sdl2": "libsdl-org/SDL",
    "glm": "g-truc/glm",
    "imgui": "ocornut/imgui",
    "stb": "nothings/stb",
    "entt": "skypjack/entt",
    "flecs": "SanderMertens/flecs",
    "jolt": "jrouwe/JoltPhysics",
    "joltphysics": "jrouwe/JoltPhysics",
    "shaderc": "google/shaderc",
    "glslang": "KhronosGroup/glslang",
    "spirv-cross": "KhronosGroup/SPIRV-Cross",
    "spirv-tools": "KhronosGroup/SPIRV-Tools",
    "dxc": "microsoft/DirectXShaderCompiler",
    "assimp": "assimp/assimp",
    "tinygltf": "syoyo/tinygltf",
    "fastgltf": "spnda/fastgltf",
    "meshoptimizer": "zeux/meshoptimizer",
    "fmt": "fmtlib/fmt",
    "spdlog": "gabime/spdlog",
    "nlohmann-json": "nlohmann/json",
    "json": "nlohmann/json",
    "catch2": "catchorg/Catch2",
    "doctest": "doctest/doctest",
    "llama.cpp": "ggml-org/llama.cpp",
}


# --------------------------------------------------------------------------- Disk Cache & HTTP
def _cache_get(key: str, ttl_s: int = DEFAULT_TTL_S):
    if ttl_s <= 0:
        return None
    h = hashlib.sha256(key.encode("utf-8")).hexdigest()[:24]
    path = os.path.join(CACHE_DIR, f"{h}.json")
    if not os.path.isfile(path):
        return None
    try:
        with open(path, encoding="utf-8") as f:
            obj = json.load(f)
        if time.time() - obj.get("ts", 0) <= ttl_s:
            return obj.get("data")
    except Exception:
        pass
    return None


def _cache_put(key: str, data):
    try:
        os.makedirs(CACHE_DIR, exist_ok=True)
        h = hashlib.sha256(key.encode("utf-8")).hexdigest()[:24]
        path = os.path.join(CACHE_DIR, f"{h}.json")
        with open(path, "w", encoding="utf-8") as f:
            json.dump({"ts": time.time(), "key": key[:200], "data": data}, f)
    except Exception:
        pass


def _http_fetch(url: str, data: bytes | None = None, headers: dict | None = None, timeout: int = 15) -> tuple[str, str]:
    hdrs = {
        "User-Agent": USER_AGENT,
        "Accept": "text/html,application/xhtml+xml,application/json;q=0.9,*/*;q=0.8",
        "Accept-Language": "en-US,en;q=0.9",
    }
    if headers:
        hdrs.update(headers)
    req = urllib.request.Request(url, data=data, headers=hdrs)
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        final_url = resp.geturl()
        ctype = resp.headers.get("Content-Type", "")
        m_cs = re.search(r"charset=([^\s;]+)", ctype, re.I)
        encoding = m_cs.group(1) if m_cs else "utf-8"
        raw = resp.read(1_500_000)  # cap download at 1.5 MB
        return raw.decode(encoding, errors="replace"), final_url


# --------------------------------------------------------------------------- HTML Parsers
class _CleanMarkdownExtractor(HTMLParser):
    """Converts HTML into compact, readable Markdown/text while stripping scripts & nav noise."""

    SKIP_TAGS = {"script", "style", "noscript", "svg", "nav", "footer", "aside", "form", "button", "iframe"}
    BLOCK_TAGS = {"p", "div", "section", "article", "br", "tr", "blockquote", "hr"}
    HEADING_TAGS = {"h1": "# ", "h2": "## ", "h3": "### ", "h4": "#### "}

    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.skip_depth = 0
        self.in_pre = False
        self.in_code = False
        self.out: list[str] = []

    def handle_starttag(self, tag, attrs):
        t = tag.lower()
        if t in self.SKIP_TAGS:
            self.skip_depth += 1
            return
        if self.skip_depth > 0:
            return
        if t in self.HEADING_TAGS:
            self.out.append("\n\n" + self.HEADING_TAGS[t])
        elif t == "pre":
            self.in_pre = True
            self.out.append("\n```\n")
        elif t == "code" and not self.in_pre:
            self.in_code = True
            self.out.append("`")
        elif t == "li":
            self.out.append("\n- ")
        elif t in ("td", "th"):
            self.out.append(" | ")
        elif t in self.BLOCK_TAGS:
            self.out.append("\n")

    def handle_endtag(self, tag):
        t = tag.lower()
        if t in self.SKIP_TAGS:
            self.skip_depth = max(0, self.skip_depth - 1)
            return
        if self.skip_depth > 0:
            return
        if t == "pre" and self.in_pre:
            self.in_pre = False
            self.out.append("\n```\n")
        elif t == "code" and self.in_code:
            self.in_code = False
            self.out.append("`")
        elif t in self.HEADING_TAGS or t in self.BLOCK_TAGS:
            self.out.append("\n")

    def handle_data(self, data):
        if self.skip_depth > 0:
            return
        if self.in_pre:
            self.out.append(data)
        else:
            collapsed = re.sub(r"[ \t\r\n]+", " ", data)
            self.out.append(collapsed)

    def get_text(self) -> str:
        raw = "".join(self.out)
        lines = [ln.rstrip() for ln in raw.splitlines()]
        cleaned = []
        blank_run = 0
        for ln in lines:
            if not ln.strip():
                blank_run += 1
                if blank_run <= 1:
                    cleaned.append("")
            else:
                blank_run = 0
                cleaned.append(ln)
        return "\n".join(cleaned).strip()


class _DDGHtmlParser(HTMLParser):
    """Parses DuckDuckGo HTML search results cleanly without external dependencies."""

    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.results: list[dict] = []
        self._in_title = False
        self._in_snippet = False
        self._cur_title: list[str] = []
        self._cur_snippet: list[str] = []
        self._cur_url = ""

    @staticmethod
    def _unwrap_ddg_url(href: str) -> str:
        if "duckduckgo.com/l/?" in href or href.startswith("/l/?"):
            parsed = urllib.parse.urlparse(href)
            qs = urllib.parse.parse_qs(parsed.query)
            if "uddg" in qs and qs["uddg"]:
                return qs["uddg"][0]
        if href.startswith("//"):
            return "https:" + href
        return href

    def handle_starttag(self, tag, attrs):
        attr_map = dict(attrs)
        cls = attr_map.get("class", "")
        if tag == "a" and "result__a" in cls:
            self._in_title = True
            self._cur_title = []
            self._cur_url = self._unwrap_ddg_url(attr_map.get("href", ""))
        elif tag in ("a", "div", "span") and "result__snippet" in cls:
            self._in_snippet = True
            self._cur_snippet = []

    def handle_endtag(self, tag):
        if tag == "a" and self._in_title:
            self._in_title = False
        elif tag in ("a", "div", "span") and self._in_snippet:
            self._in_snippet = False
            title = re.sub(r"\s+", " ", "".join(self._cur_title)).strip()
            snippet = re.sub(r"\s+", " ", "".join(self._cur_snippet)).strip()
            if title and self._cur_url and not self._cur_url.startswith("https://duckduckgo.com/y.js"):
                self.results.append({"title": title, "url": self._cur_url, "snippet": snippet})
            self._cur_title, self._cur_snippet, self._cur_url = [], [], ""

    def handle_data(self, data):
        if self._in_title:
            self._cur_title.append(data)
        elif self._in_snippet:
            self._cur_snippet.append(data)


# --------------------------------------------------------------------------- Core Operations
def _normalize_url(url: str) -> str:
    """Converts GitHub blob URLs to raw.githubusercontent.com for clean source/docs retrieval."""
    m = re.match(r"^https?://github\.com/([^/]+/[^/]+)/blob/(.+)$", url.strip())
    if m:
        return f"https://raw.githubusercontent.com/{m.group(1)}/{m.group(2)}"
    return url.strip()


def extract_relevant_chunks(text: str, query: str | None, max_chars: int = 5000) -> str:
    """If a focus query is given, ranks paragraphs/blocks by keyword overlap to save tokens."""
    if len(text) <= max_chars or not query:
        return text[:max_chars] + ("\n...[truncated]" if len(text) > max_chars else "")

    terms = [t.lower() for t in re.findall(r"[A-Za-z0-9_.:-]{2,}", query)]
    if not terms:
        return text[:max_chars] + "\n...[truncated]"

    blocks = [b.strip() for b in text.split("\n\n") if b.strip()]
    scored = []
    for idx, blk in enumerate(blocks):
        low = blk.lower()
        hits = sum(low.count(t) for t in terms)
        # Slight boost for headings and code blocks
        bonus = 2 if blk.startswith("#") or "```" in blk else 0
        scored.append((hits + bonus, idx, blk))

    scored.sort(key=lambda x: (-x[0], x[1]))
    chosen = []
    used = 0
    for score, idx, blk in scored:
        if score == 0 and chosen:
            break
        if used + len(blk) + 2 > max_chars:
            continue
        chosen.append((idx, blk))
        used += len(blk) + 2

    if not chosen:
        return text[:max_chars] + "\n...[truncated]"

    chosen.sort(key=lambda x: x[0])
    return "\n\n".join(b for _, b in chosen)


def fetch_page(url: str, max_chars: int = 5000, query: str | None = None, ttl_s: int = DEFAULT_TTL_S) -> dict:
    norm_url = _normalize_url(url)
    cache_key = f"fetch:{norm_url}"
    cached = _cache_get(cache_key, ttl_s=ttl_s)
    if cached is not None:
        clean_text = cached["text"]
        final_url = cached["url"]
    else:
        raw_body, final_url = _http_fetch(norm_url)
        stripped_head = raw_body.lstrip()[:300].lower()
        if "<html" in stripped_head or "<!doctype" in stripped_head or "<body" in raw_body.lower()[:1500]:
            parser = _CleanMarkdownExtractor()
            parser.feed(raw_body)
            clean_text = parser.get_text()
        else:
            clean_text = html.unescape(raw_body).strip()
        _cache_put(cache_key, {"url": final_url, "text": clean_text})

    excerpt = extract_relevant_chunks(clean_text, query=query, max_chars=max_chars)
    return {
        "url": final_url,
        "total_chars": len(clean_text),
        "content": excerpt,
    }


def search_web(query: str, max_results: int = 6, fetch_top: int = 0, ttl_s: int = DEFAULT_TTL_S) -> list[dict]:
    cache_key = f"search:{query.strip().lower()}"
    results = _cache_get(cache_key, ttl_s=ttl_s)
    if results is None:
        encoded = urllib.parse.urlencode({"q": query}).encode("utf-8")
        try:
            body, _ = _http_fetch(
                "https://html.duckduckgo.com/html/",
                data=encoded,
                headers={"Content-Type": "application/x-www-form-urlencoded", "Referer": "https://html.duckduckgo.com/"},
            )
            parser = _DDGHtmlParser()
            parser.feed(body)
            results = parser.results
        except Exception as e:
            results = [{"title": "Search error", "url": "", "snippet": str(e)}]

        if results and results[0].get("url"):
            _cache_put(cache_key, results)

    trimmed = results[:max_results]
    if fetch_top > 0 and trimmed:
        targets = [r for r in trimmed[:fetch_top] if r.get("url")]

        def _grab(r):
            try:
                pg = fetch_page(r["url"], max_chars=2600, query=query, ttl_s=ttl_s)
                r["page_excerpt"] = pg["content"]
            except Exception as ex:
                r["page_excerpt"] = f"(fetch failed: {ex})"

        with concurrent.futures.ThreadPoolExecutor(max_workers=min(3, len(targets))) as pool:
            list(pool.map(_grab, targets))

    return trimmed


def _github_json(api_url: str, ttl_s: int = DEFAULT_TTL_S):
    cached = _cache_get(f"gh:{api_url}", ttl_s=ttl_s)
    if cached is not None:
        return cached
    headers = {"Accept": "application/vnd.github+json", "User-Agent": USER_AGENT}
    tok = os.environ.get("GITHUB_TOKEN") or os.environ.get("GH_TOKEN")
    if tok:
        headers["Authorization"] = f"Bearer {tok}"
    raw, _ = _http_fetch(api_url, headers=headers)
    data = json.loads(raw)
    _cache_put(f"gh:{api_url}", data)
    return data


def check_lib(name: str, repo: str | None = None, ttl_s: int = DEFAULT_TTL_S) -> str:
    """Checks latest release/tag version, date, and release notes for a C++/Vulkan/Python library."""
    key = name.strip().lower()
    gh_repo = repo or KNOWN_LIBS.get(key)

    if not gh_repo and "/" in name and " " not in name:
        gh_repo = name.strip()

    if not gh_repo:
        # Search GitHub repositories by name
        try:
            q = urllib.parse.quote(name.strip())
            sdata = _github_json(f"https://api.github.com/search/repositories?q={q}&per_page=3", ttl_s=ttl_s)
            items = sdata.get("items") or []
            if items:
                gh_repo = items[0]["full_name"]
        except Exception:
            pass

    lines = []
    if gh_repo:
        try:
            rel = _github_json(f"https://api.github.com/repos/{gh_repo}/releases/latest", ttl_s=ttl_s)
            tag = rel.get("tag_name", "unknown")
            pub = (rel.get("published_at") or "")[:10]
            rurl = rel.get("html_url", f"https://github.com/{gh_repo}/releases")
            notes = (rel.get("body") or "").strip()
            if len(notes) > 1800:
                notes = notes[:1800] + "\n...[release notes truncated]"
            lines.append(f"=== Library: {gh_repo} ===")
            lines.append(f"Latest Release : {tag}  (published {pub})")
            lines.append(f"URL            : {rurl}")
            if notes:
                lines.append(f"\nRelease Notes:\n{notes}")
            return "\n".join(lines)
        except Exception:
            # Fallback to git tags (e.g. Vulkan-Headers or glm which publish tags rather than releases)
            try:
                tags = _github_json(f"https://api.github.com/repos/{gh_repo}/tags?per_page=6", ttl_s=ttl_s)
                if isinstance(tags, list) and tags:
                    tag_names = [t.get("name", "") for t in tags if t.get("name")]
                    lines.append(f"=== Library: {gh_repo} (Git Tags) ===")
                    lines.append(f"Latest Tag  : {tag_names[0]}")
                    lines.append(f"Recent Tags : {', '.join(tag_names)}")
                    lines.append(f"URL         : https://github.com/{gh_repo}/tags")
                    return "\n".join(lines)
            except Exception as ex:
                lines.append(f"GitHub lookup failed for {gh_repo}: {ex}")

    # PyPI fallback for Python packages
    try:
        pkg = urllib.parse.quote(name.strip())
        pdata = _github_json(f"https://pypi.org/pypi/{pkg}/json", ttl_s=ttl_s)
        info = pdata.get("info") or {}
        ver = info.get("version", "unknown")
        summary = info.get("summary", "")
        home = info.get("project_url") or info.get("home_page") or f"https://pypi.org/project/{pkg}/"
        lines.append(f"=== PyPI Package: {info.get('name', name)} ===")
        lines.append(f"Latest Version : {ver}")
        lines.append(f"Summary        : {summary}")
        lines.append(f"URL            : {home}")
        return "\n".join(lines)
    except Exception:
        pass

    # Final fallback: targeted web search
    hits = search_web(f"{name} latest release version changelog", max_results=4, ttl_s=ttl_s)
    lines.append(f"=== Web Version Search: {name} ===")
    for i, h in enumerate(hits, 1):
        lines.append(f"[{i}] {h['title']}\n    URL: {h['url']}\n    {h['snippet']}")
    return "\n".join(lines)


def format_search_report(query: str, results: list[dict]) -> str:
    if not results:
        return f"No web search results found for: {query!r}"
    out = [f"=== Web Search: {query} ({len(results)} result(s)) ==="]
    for i, r in enumerate(results, 1):
        out.append(f"\n[{i}] {r.get('title', '(untitled)')}")
        if r.get("url"):
            out.append(f"    URL: {r['url']}")
        if r.get("snippet"):
            out.append(f"    Snippet: {r['snippet']}")
        if r.get("page_excerpt"):
            out.append("    --- Extracted Page Content ---")
            for ln in r["page_excerpt"].splitlines():
                out.append(f"    {ln}")
    return "\n".join(out)


def main(argv):
    ap = argparse.ArgumentParser(prog="llm web")
    sub = ap.add_subparsers(dest="sub", required=True)

    ps = sub.add_parser("search", help="search the web and optionally fetch top results")
    ps.add_argument("query", nargs="+", help="search query")
    ps.add_argument("--max", type=int, default=6, help="max results (default 6)")
    ps.add_argument("--fetch", type=int, default=0, help="auto-fetch top N result pages")
    ps.add_argument("--no-cache", action="store_true", help="bypass disk cache")

    pf = sub.add_parser("fetch", help="fetch a URL and extract clean Markdown/text")
    pf.add_argument("url", help="target URL")
    pf.add_argument("--query", help="optional focus keywords to rank/filter sections")
    pf.add_argument("--max-chars", type=int, default=5000, help="character cap (default 5000)")
    pf.add_argument("--no-cache", action="store_true", help="bypass disk cache")

    pl = sub.add_parser("lib", help="check latest release version & changelog for a library")
    pl.add_argument("name", help="library name or GitHub owner/repo (e.g. vma, sdl3, KhronosGroup/Vulkan-Headers)")
    pl.add_argument("--repo", help="explicit GitHub owner/repo")
    pl.add_argument("--no-cache", action="store_true", help="bypass disk cache")

    a = ap.parse_args(argv)
    try:
        _dispatch(a)
    except urllib.error.HTTPError as ex:
        sys.exit(f"web {a.sub}: HTTP {ex.code} {ex.reason} for {ex.url}")
    except (urllib.error.URLError, TimeoutError, OSError) as ex:
        sys.exit(f"web {a.sub}: {getattr(ex, 'reason', ex)}")


def _dispatch(a):
    ttl = 0 if a.no_cache else DEFAULT_TTL_S
    if a.sub == "search":
        q = " ".join(a.query)
        res = search_web(q, max_results=a.max, fetch_top=a.fetch, ttl_s=ttl)
        print(format_search_report(q, res))
    elif a.sub == "fetch":
        pg = fetch_page(a.url, max_chars=a.max_chars, query=a.query, ttl_s=ttl)
        print(f"=== Fetched: {pg['url']} ({pg['total_chars']} total chars) ===\n{pg['content']}")
    elif a.sub == "lib":
        print(check_lib(a.name, repo=a.repo, ttl_s=ttl))


if __name__ == "__main__":
    main(sys.argv[1:])