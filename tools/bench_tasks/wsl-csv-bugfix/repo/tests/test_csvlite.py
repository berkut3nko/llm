import unittest

from csvlite import split_line


class SplitTest(unittest.TestCase):
    def test_plain(self):
        self.assertEqual(split_line("a,b,c"), ["a", "b", "c"])

    def test_escaped_quote(self):
        self.assertEqual(split_line('"say ""hi""",x'), ['say "hi"', "x"])

    def test_trailing_empty(self):
        self.assertEqual(split_line("a,"), ["a", ""])


if __name__ == "__main__":
    unittest.main()
