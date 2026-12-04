"""Plain-text invoices."""
from shop.cart import Cart


def format_price(cents):
    sign = "-" if cents < 0 else ""
    cents = abs(cents)
    return f"{sign}${cents // 100:,}.{cents % 100:02d}"


def render(cart: Cart, discount_cents=0):
    rows = [f"{name} x{qty}  {format_price(unit * qty)}" for name, unit, qty in cart.lines]
    if discount_cents:
        rows.append(f"discount  {format_price(-discount_cents)}")
    rows.append(f"TOTAL  {format_price(cart.total() - discount_cents)}")
    return "\n".join(rows)
