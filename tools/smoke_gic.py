"""Read GICD_TYPER, enable distributor and report through candidate UART."""
import struct
from unittest.mock import patch
from tools import smoke_m7322, smoke_mstar

original = smoke_m7322.payload

def payload():
    # r0=0x16001000; read TYPER; require ITLinesNumber=7 (256 IRQs).
    # Write GICD_CTLR=1 and read it back; hang on mismatch.
    words = [0xe3010000, 0xe3410600, 0xe5901004, 0xe201101f,
             0xe3510007, 0x1afffffe, 0xe3a01001, 0xe5801000,
             0xe5902000, 0xe3120001, 0x0afffffe]
    return struct.pack('<11I', *words) + original()

if __name__ == '__main__':
    with patch.object(smoke_mstar, 'payload', payload), patch.object(smoke_mstar.subprocess, 'run', smoke_m7322.run):
        smoke_mstar.main(quiet=True)
    print('CH-EMU 0008 GIC OK')
