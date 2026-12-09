"""Exercise EXT_CSD SET_BITS/CLEAR_BITS and DMA readback."""
from unittest.mock import patch
from tools import smoke_mstar, smoke_m7322, smoke_fcie_ident

if __name__ == '__main__':
    with patch.object(smoke_mstar, 'payload', lambda: smoke_fcie_ident.payload(ext=True, switch=True)), patch.object(smoke_mstar.subprocess, 'run', smoke_m7322.run):
        smoke_mstar.main(quiet=True)
    print('CH-EMU 0018 FCIE SWITCH OK')
