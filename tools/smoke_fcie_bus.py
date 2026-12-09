"""Exercise EXT_CSD configuration fields and DMA readback."""
from unittest.mock import patch
from tools import smoke_mstar, smoke_m7322, smoke_fcie_ident

if __name__ == '__main__':
    with patch.object(smoke_mstar, 'payload', lambda: smoke_fcie_ident.payload(ext=True, switch=True, config=True, bus=True)), patch.object(smoke_mstar.subprocess, 'run', smoke_m7322.run):
        smoke_mstar.main(quiet=True)
    print('CH-EMU 0020 FCIE BUS OK')
