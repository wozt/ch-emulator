import struct
import unittest
from tools.smoke32 import MARKER, payload

class Arm32Tests(unittest.TestCase):
    def test_payload(self):
        words = struct.unpack('<' + 'I' * (len(payload()) // 4), payload())
        self.assertEqual(words[:3], (0xe3a00201, 0xe3001301, 0xe5801030))
        self.assertEqual(bytes(w & 255 for w in words[3:-1:2]), MARKER)
        self.assertTrue(all(w == 0xe5801000 for w in words[4:-1:2]))
        self.assertEqual(words[-1], 0xeafffffe)
