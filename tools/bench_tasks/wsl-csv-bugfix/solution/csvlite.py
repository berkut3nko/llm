"""Tiny CSV line splitter for log files that the csv module cannot read line by line."""


def split_line(line, sep=","):
    """Split one CSV line into fields.

    - A field may be quoted with ". Inside a quoted field, sep is a normal character and "" stands for one ".
    - An empty line gives [""]. A trailing sep gives a trailing empty field: "a," gives ["a", ""].
    - Spaces are kept as they are.
    """
    fields, cur, quoted, i = [], "", False, 0
    while i < len(line):
        ch = line[i]
        if quoted:
            if ch == '"':
                if i + 1 < len(line) and line[i + 1] == '"':
                    cur += '"'
                    i += 1
                else:
                    quoted = False
            else:
                cur += ch
        elif ch == '"':
            quoted = True
        elif ch == sep:
            fields.append(cur)
            cur = ""
        else:
            cur += ch
        i += 1
    fields.append(cur)
    return fields


def parse(text, sep=","):
    """Split every non-empty line of text."""
    return [split_line(ln, sep) for ln in text.splitlines() if ln.strip()]
