"""Daily sales summary."""


def price_str(cents):
    sign = "-" if cents < 0 else ""
    cents = abs(cents)
    return f"{sign}${cents // 100:,}.{cents % 100:02d}"


def summary(sales):
    """sales: list of (day, cents). Returns one line per day plus the sum."""
    lines = [f"{day}: {price_str(c)}" for day, c in sales]
    lines.append(f"sum: {price_str(sum(c for _, c in sales))}")
    return "\n".join(lines)
