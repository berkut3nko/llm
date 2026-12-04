"""Shopping cart with line items in cents."""


def _fmt(cents):
    sign = "-" if cents < 0 else ""
    cents = abs(cents)
    return f"{sign}${cents // 100:,}.{cents % 100:02d}"


class Cart:
    def __init__(self):
        self.lines = []

    def add(self, name, unit_cents, qty=1):
        self.lines.append((name, unit_cents, qty))

    def total(self):
        return sum(u * q for _, u, q in self.lines)

    def total_str(self):
        return _fmt(self.total())
