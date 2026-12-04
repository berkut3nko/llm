import unittest

from slug import slugify


class SlugifyTest(unittest.TestCase):
    def test_basic(self):
        self.assertEqual(slugify("Hello World"), "hello-world")

    def test_accents(self):
        self.assertEqual(slugify("Café Crème"), "cafe-creme")

    def test_runs_and_edges(self):
        self.assertEqual(slugify("  --Hello,   World!!  "), "hello-world")

    def test_sep(self):
        self.assertEqual(slugify("a b c", sep="_"), "a_b_c")

    def test_max_len_word_boundary(self):
        self.assertEqual(slugify("alpha beta gamma", max_len=12), "alpha-beta")

    def test_max_len_single_word(self):
        self.assertEqual(slugify("abcdefgh", max_len=5), "abcde")

    def test_empty(self):
        with self.assertRaises(ValueError):
            slugify("!!!")


if __name__ == "__main__":
    unittest.main()
