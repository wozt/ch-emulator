import unittest
from tools.boot_status import summarize


class BootStatusTests(unittest.TestCase):
    def test_failed_boot(self):
        result = summarize(['UART_115200', 'AUTH_ARMFW_FAIL',
                            'U-Boot 2011.06', 'Optee OS is not running',
                            'do_Secure_Init failed', 'Auth CustomerKeyBank FAIL',
                            '<< MStar >>#'])
        self.assertEqual(result['armfw_failure'], 1)
        self.assertEqual(result['optee_unavailable'], 1)
        self.assertEqual(result['console'], 1)
        self.assertEqual(result['linux'], 0)

    def test_empty(self):
        self.assertFalse(any(summarize([]).values()))

    def test_unrelated_data(self):
        self.assertFalse(any(summarize(['synthetic unrelated payload']).values()))
