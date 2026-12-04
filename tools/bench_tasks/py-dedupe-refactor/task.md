The `shop` package formats prices in three places with three private copies of the same helper
(`cart.py`, `invoice.py`, `report.py`). Move the helper into a new module `shop/money.py` as the public function
`format_price(cents)`, delete the three copies and use the new function everywhere. The behaviour must not
change, and `python -m unittest discover -s tests` must still pass.
