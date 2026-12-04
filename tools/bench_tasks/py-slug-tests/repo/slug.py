"""URL slugs for page titles."""
import re
import unicodedata


def slugify(title, max_len=60, sep="-"):
    """Turn a title into a URL slug.

    - Accents are removed: "Café" becomes "cafe". Other non-ASCII characters are dropped.
    - The result is lower case. Every run of characters other than a-z and 0-9 becomes one `sep`.
    - The result never starts or ends with `sep`.
    - A result longer than max_len is cut to at most max_len characters. When the kept part contains `sep`,
      the cut is made at the last `sep`, so no word is split.
    - A title that gives an empty slug raises ValueError.
    """
    s = unicodedata.normalize("NFKD", title).encode("ascii", "ignore").decode("ascii").lower()
    s = re.sub(r"[^a-z0-9]+", sep, s).strip(sep)
    if len(s) > max_len:
        cut = s[:max_len]
        if sep in cut:
            cut = cut[:cut.rfind(sep)]
        s = cut.strip(sep)
    if not s:
        raise ValueError("title has no letters or digits")
    return s
