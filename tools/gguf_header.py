"""Print GGUF metadata and tensor list from a (possibly truncated) GGUF header file.

Usage: python -I tools/gguf_header.py FILE [--tensors PATTERN]
"""
import re
import struct
import sys

TYPES = {0: "B", 1: "b", 2: "H", 3: "h", 4: "I", 5: "i", 6: "f", 7: "?", 10: "Q", 11: "q", 12: "d"}
GGML = {0: "F32", 1: "F16", 2: "Q4_0", 3: "Q4_1", 6: "Q5_0", 7: "Q5_1", 8: "Q8_0", 10: "Q2_K", 11: "Q3_K",
        12: "Q4_K", 13: "Q5_K", 14: "Q6_K", 16: "IQ2_XXS", 17: "IQ2_XS", 18: "IQ3_XXS", 19: "IQ1_S",
        20: "IQ4_NL", 21: "IQ3_S", 22: "IQ2_S", 23: "IQ4_XS", 29: "IQ1_M", 30: "BF16"}


class R:
    def __init__(self, b):
        self.b, self.p = b, 0

    def u(self, fmt):
        v = struct.unpack_from("<" + fmt, self.b, self.p)[0]
        self.p += struct.calcsize(fmt)
        return v

    def s(self):
        n = self.u("Q")
        v = self.b[self.p:self.p + n].decode("utf-8", "replace")
        self.p += n
        return v

    def val(self, t):
        if t == 8:
            return self.s()
        if t == 9:
            et, n = self.u("I"), self.u("Q")
            items = [self.val(et) for _ in range(n)]
            return items if n <= 8 else f"[{n} x type{et}] first={items[:4]}"
        return self.u(TYPES[t])


def main():
    path = sys.argv[1]
    pat = sys.argv[3] if len(sys.argv) > 3 and sys.argv[2] == "--tensors" else None
    r = R(open(path, "rb").read())
    assert r.u("I") == 0x46554747, "not a GGUF file"
    ver, nt, nkv = r.u("I"), r.u("Q"), r.u("Q")
    print(f"GGUF v{ver}: {nt} tensors, {nkv} kv")
    for _ in range(nkv):
        k, t = r.s(), r.u("I")
        v = r.val(t)
        if "tokenizer.ggml." not in k or not isinstance(v, str):
            print(f"  {k} = {v}")
    counts = {}
    for _ in range(nt):
        name = r.s()
        nd = r.u("I")
        dims = [r.u("Q") for _ in range(nd)]
        typ = GGML.get(r.u("I"), "?")
        r.u("Q")
        key = re.sub(r"\.\d+\.", ".N.", name)
        counts.setdefault(key, [0, typ, dims])[0] += 1
        if pat and re.search(pat, name):
            print(f"  T {name} {typ} {dims}")
    print("tensor groups:")
    for k, (c, typ, dims) in sorted(counts.items()):
        print(f"  {c:3d} x {k} {typ} {dims}")


if __name__ == "__main__":
    main()
