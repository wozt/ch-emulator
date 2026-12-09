import unittest
from tools.mboot import inspect, validate, BASE, END


class MBootTests(unittest.TestCase):
    def test_bounds(self):
        validate(16, BASE, BASE + 4)
        for args in [(0, BASE, BASE), (8, END - 4, END - 4), (8, BASE, BASE + 8), (8, BASE, BASE + 1)]:
            with self.assertRaises(ValueError):
                validate(*args)

    def test_headers(self):
        self.assertTrue(inspect(b'\x7fELF')['elf'])
        self.assertTrue(inspect(bytes.fromhex('27051956'))['uimage'])
        self.assertFalse(inspect(b'raw')['elf'])
