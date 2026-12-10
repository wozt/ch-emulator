import unittest

from tools.memory_layout import validate, LINUX_RAM, MIB


class MemoryLayoutTests(unittest.TestCase):
    def test_confirmed_linux_ram(self):
        self.assertEqual(
            sum(end - start for start, end in LINUX_RAM),
            626 * MIB
        )

    def test_verified_layout(self):
        # Measured on the TV: 2 GiB total, 1 GiB per MIU bank
        # (docs/hardware-verified.md).
        self.assertEqual(
            validate(1024, 1024),
            [
                (0x20000000, 0x60000000),
                (0xA0000000, 0xE0000000),
            ]
        )

    def test_insufficient_ram(self):
        with self.assertRaises(ValueError):
            validate(512, 512)

    def test_overlapping_banks(self):
        with self.assertRaises(ValueError):
            validate(3072, 512)

    def test_address_overflow(self):
        with self.assertRaises(ValueError):
            validate(1024, 2048)

    def test_invalid_capacity(self):
        with self.assertRaises(ValueError):
            validate(1024, -1)
