import json
import tempfile
import unittest
from pathlib import Path
from tools.emmc_image import build


class ImageTest(unittest.TestCase):
    def test_offsets_and_no_overwrite(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / 'part.bin'
            source.write_bytes(b'A' * 512)
            manifest = root / 'layout.json'
            spec = {'size_bytes': 2048, 'segments': [{'file': 'part.bin', 'offset_bytes': 512}]}
            manifest.write_text(json.dumps(spec))
            output = root / 'out.img'
            build(manifest, output)
            self.assertEqual(output.read_bytes(), bytes(512) + b'A'*512 + bytes(1024))
            with self.assertRaises(FileExistsError):
                build(manifest, output)
            spec['segments'] *= 2
            manifest.write_text(json.dumps(spec))
            with self.assertRaises(ValueError):
                build(manifest, root / 'bad.img')
            self.assertEqual(source.read_bytes(), b'A'*512)
