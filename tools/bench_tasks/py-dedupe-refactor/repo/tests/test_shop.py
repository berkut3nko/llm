import unittest

from shop.cart import Cart
from shop.invoice import render
from shop.report import summary


class ShopTest(unittest.TestCase):
    def test_cart(self):
        c = Cart()
        c.add("pen", 150, 3)
        c.add("lamp", 123456)
        self.assertEqual(c.total_str(), "$1,239.06")

    def test_invoice(self):
        c = Cart()
        c.add("pen", 150, 2)
        self.assertEqual(render(c, 50), "pen x2  $3.00\ndiscount  -$0.50\nTOTAL  $2.50")

    def test_report(self):
        self.assertEqual(summary([("mon", 5), ("tue", 100000)]), "mon: $0.05\ntue: $1,000.00\nsum: $1,000.05")


if __name__ == "__main__":
    unittest.main()
