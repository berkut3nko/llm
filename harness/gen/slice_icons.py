"""Slice a 4x4 icon sheet into 16 transparent PNGs (runs under GEN_PY: needs numpy + Pillow).

  GEN_PY -I harness/gen/slice_icons.py SHEET.png OUTDIR [--prefix A] [--grid 4] --json
  -> {"files": [...16 paths...], "empty": [cell numbers 1-16 with almost nothing in them], "coverage": [...],
      "alpha_source": "sheet" | "key", "removed_lines": N}

Alpha: the sheet's own alpha channel when it has one (the icons recipe cuts the sheet out with birefnet), else a
colour key against each cell's background, estimated as the median of a ring inside the cell (the model does not
reliably paint the exact #FF00FF it is asked for). Thin strokes that touch a cell edge (grid lines the model drew
although told not to) are removed.
"""
import argparse
import json
import sys
from collections import deque
from pathlib import Path


def _components(mask):
    """4-connected components of a small boolean array: list of (ys, xs) index lists."""
    h, w = mask.shape
    seen = [[False] * w for _ in range(h)]
    rows = mask.tolist()
    comps = []
    for y0 in range(h):
        for x0 in range(w):
            if not rows[y0][x0] or seen[y0][x0]:
                continue
            seen[y0][x0] = True
            q, ys, xs = deque([(y0, x0)]), [], []
            while q:
                y, x = q.popleft()
                ys.append(y)
                xs.append(x)
                for ny, nx in ((y - 1, x), (y + 1, x), (y, x - 1), (y, x + 1)):
                    if 0 <= ny < h and 0 <= nx < w and rows[ny][nx] and not seen[ny][nx]:
                        seen[ny][nx] = True
                        q.append((ny, nx))
            comps.append((ys, xs))
    return comps


def _drop_edge_lines(np, alpha):
    """Cleans one cell's alpha in place and returns how many components it removed:
    - near-transparent fringe (alpha < 24) becomes fully transparent;
    - components touching the cell edge that are line-like (bbox fill < 20 %, or at most ~4 % of the cell thick)
      are grid lines;
    - specks smaller than 0.2 % of the cell are noise.
    The largest component is always kept."""
    h, w = alpha.shape
    alpha[alpha < 24] = 0
    comps = sorted(_components(alpha > 0), key=lambda c: -len(c[0]))
    thin = max(3, h * 4 // 100)
    removed = 0
    for i, (ys, xs) in enumerate(comps):
        if i == 0 and len(ys) >= 0.002 * h * w:
            continue
        y0, y1, x0, x1 = min(ys), max(ys), min(xs), max(xs)
        bh, bw = y1 - y0 + 1, x1 - x0 + 1
        edge = y0 == 0 or x0 == 0 or y1 == h - 1 or x1 == w - 1
        line = len(ys) / float(bh * bw) < 0.2 or min(bh, bw) <= thin
        if (edge and line) or len(ys) < 0.002 * h * w:
            alpha[np.array(ys), np.array(xs)] = 0
            removed += 1
    return removed


def _key(np, cell):
    """Alpha from distance to the cell's background colour (median of a ring 6-12 % inside the edges)."""
    h, w, _ = cell.shape
    a, b = max(1, h * 6 // 100), max(2, h * 12 // 100)
    ring = np.concatenate([cell[a:b, :].reshape(-1, 3), cell[h - b:h - a, :].reshape(-1, 3),
                           cell[:, a:b].reshape(-1, 3), cell[:, w - b:w - a].reshape(-1, 3)])
    bg = np.median(ring, axis=0)
    spread = float(np.median(np.linalg.norm(ring - bg, axis=1)))
    lo = max(30.0, 3.0 * spread)
    d = np.linalg.norm(cell - bg, axis=-1)
    alpha = np.clip((d - lo) / 45.0, 0.0, 1.0)
    # remove background spill from soft edges: c = (c - (1 - a) * bg) / a
    safe = np.maximum(alpha, 1e-3)[..., None]
    rgb = np.clip((cell - (1.0 - alpha)[..., None] * bg) / safe, 0, 255)
    return rgb, alpha * 255.0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("sheet")
    ap.add_argument("outdir")
    ap.add_argument("--prefix", default="A")
    ap.add_argument("--grid", type=int, default=4)
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args(argv)
    try:
        import numpy as np
        from PIL import Image
    except ImportError as ex:
        print(f"slice_icons needs numpy and Pillow ({ex}); run it with GEN_PY (ComfyUI's python)", file=sys.stderr)
        return 1
    try:
        src = Image.open(a.sheet)
        im = np.asarray(src.convert("RGBA")).astype(np.float32)
    except OSError as ex:
        print(f"cannot read {a.sheet}: {ex}", file=sys.stderr)
        return 1
    has_alpha = float((im[..., 3] < 128).mean()) > 0.05
    h, w = im.shape[:2]
    out = Path(a.outdir)
    out.mkdir(parents=True, exist_ok=True)
    files, empty, cover, removed = [], [], [], 0
    n = a.grid
    for row in range(n):
        for col in range(n):
            k = row * n + col + 1
            y0, y1, x0, x1 = row * h // n, (row + 1) * h // n, col * w // n, (col + 1) * w // n
            cell = im[y0:y1, x0:x1]
            if has_alpha:
                rgb, alpha = cell[..., :3], cell[..., 3].copy()
            else:
                rgb, alpha = _key(np, cell[..., :3])
            removed += _drop_edge_lines(np, alpha)
            rgba = np.concatenate([rgb, alpha[..., None]], axis=-1).round().clip(0, 255).astype(np.uint8)
            c = float((alpha > 32).mean())
            cover.append(round(c, 4))
            if c < 0.01:
                empty.append(k)
            p = out / f"{a.prefix}_icon{k:02d}.png"
            Image.fromarray(rgba, "RGBA").save(p)
            files.append(str(p))
    res = {"files": files, "empty": empty, "coverage": cover, "alpha_source": "sheet" if has_alpha else "key",
           "removed_lines": removed}
    print(json.dumps(res) if a.json else "\n".join(files))
    return 0


if __name__ == "__main__":
    sys.exit(main())
