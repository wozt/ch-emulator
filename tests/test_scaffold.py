import struct
import tempfile
import unittest
from pathlib import Path
from tools.build import ANCHOR, LINE, BOARD_SOURCES, install_overlay
from tools.smoke import MARKER, payload


class ScaffoldTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.arm = self.root / 'hw/arm'
        self.arm.mkdir(parents=True)
        self.meson = self.arm / 'meson.build'
        self.meson.write_text('arm_ss = ss.source_set()\n' + ANCHOR + '\n')
        self.overlay = self.root / 'overlay'
        self.overlay.mkdir()
        for name in (*BOARD_SOURCES, 'ch_emulator.h'):
            (self.overlay / name).write_bytes(
                f'/* fixture: {name} */\n'.encode()
            )

    def test_overlay_is_idempotent(self):
        install_overlay(self.root, self.overlay)
        install_overlay(self.root, self.overlay)
        self.assertEqual(self.meson.read_text().count(LINE), 1)
        for name in (*BOARD_SOURCES, 'ch_emulator.h'):
            self.assertEqual(
                (self.arm / name).read_bytes(),
                (self.overlay / name).read_bytes()
            )

    def test_unknown_layout_is_rejected(self):
        self.meson.write_text('unexpected layout\n')
        with self.assertRaises(RuntimeError):
            install_overlay(self.root, self.overlay)
        self.assertFalse((self.arm / 'ch_emulator.c').exists())

    def test_manual_edits_are_not_overwritten(self):
        dest = self.arm / 'ch_emulator.c'
        dest.write_text('manual work')
        with self.assertRaises(RuntimeError):
            install_overlay(self.root, self.overlay)
        self.assertEqual(dest.read_text(), 'manual work')

    def test_missing_module_is_rejected(self):
        (self.overlay / 'ch_timer.c').unlink()
        with self.assertRaises(RuntimeError):
            install_overlay(self.root, self.overlay)
        self.assertFalse((self.arm / 'ch_emulator.c').exists())

    def test_late_conflict_does_not_install_partial_overlay(self):
        dest = self.arm / 'ch_xiu.c'
        dest.write_text('manual work')
        before = self.meson.read_text()

        with self.assertRaises(RuntimeError):
            install_overlay(self.root, self.overlay)

        self.assertEqual(dest.read_text(), 'manual work')
        self.assertEqual(self.meson.read_text(), before)
        self.assertFalse((self.arm / 'ch_emulator.c').exists())

    def test_payload(self):
        data = payload()
        words = struct.unpack('<' + 'I' * (len(data) // 4), data)
        self.assertEqual(words[:3], (0xD2A20000, 0x52806021, 0xB9003001))
        self.assertEqual(bytes((w >> 5) & 0xffff for w in words[3:-1:2]), MARKER)
        self.assertTrue(all(w == 0xB9000001 for w in words[4:-1:2]))
        self.assertEqual(words[-1], 0x14000000)
