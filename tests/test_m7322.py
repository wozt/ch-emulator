import struct
import unittest
from tools.mboot import extract_m7322

class M7322Tests(unittest.TestCase):
    def test_extract(self):
        data = bytearray(0x8300)
        struct.pack_into('<5I', data, 0, 0x8200, 0x23500000, 0x23500100, 0x8300, 0x23500000)
        struct.pack_into('<I', data, 0x8200, 0xea000016)
        payload, address, entry = extract_m7322(data)
        self.assertEqual((len(payload), address, entry), (0x100, 0x23500000, 0x23500000))
        for bad in (data[:-1], bytes(len(data))):
            with self.assertRaises(ValueError):
                extract_m7322(bad)
