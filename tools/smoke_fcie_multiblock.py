"""Reproduce the 62-sector MBoot read with Reliable Write flag."""
import os
import tempfile
from pathlib import Path
from unittest.mock import patch
from tools import smoke_mstar, smoke_m7322, smoke_fcie_ident

if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        image = Path(tmp) / 'emmc.img'
        data = bytes(512) + bytes([0x5a]) * (62 * 512)
        image.write_bytes(data)
        with patch.dict(os.environ, {'CH_EMMC_IMAGE': str(image)}), patch.object(smoke_mstar, 'payload', lambda: smoke_fcie_ident.payload(multiblock=True)), patch.object(smoke_mstar.subprocess, 'run', smoke_m7322.run):
            smoke_mstar.main(quiet=True)
        assert image.read_bytes() == data
    print('CH-EMU 0023 FCIE MULTIBLOCK OK')
