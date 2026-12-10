import unittest

from tools.smoke_display import COLORS, HEIGHT, WIDTH, pattern


class DisplayTests(unittest.TestCase):
    def test_colorbar_pattern(self):
        data = pattern()
        self.assertEqual(len(data), WIDTH * HEIGHT * 4)
        for bar in (0, 1, 3, 7):
            x = bar * WIDTH // 8
            r, g, b = COLORS[bar]
            off = (100 * WIDTH + x) * 4
            self.assertEqual(tuple(data[off:off + 4]), (b, g, r, 0xff))


if __name__ == '__main__':
    unittest.main()
