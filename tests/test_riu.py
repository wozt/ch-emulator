import struct
import unittest
from tools.smoke_riu import payload
from tools.smoke32 import payload as uart_payload


class RiuTests(unittest.TestCase):
    def test_payload(self):
        data = payload()
        self.assertEqual(struct.unpack('<5I', data[:20]),
                         (0xe3000000, 0xe3410f00, 0xe3a01042,
                          0xe1c010b4, 0xe1d020b4))
        self.assertEqual(data[20:], uart_payload())
