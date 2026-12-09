"""Exercise the candidate UART from the real MBoot load address."""
from tools import smoke_mstar
from unittest.mock import patch
import subprocess

def run(cmd, **kwargs):
    cmd = ['ch-emulator-m7322' if x == 'ch-emulator-mstar' else '128M' if x == '64M' else x.replace('addr=0x40000000', 'addr=0x23500000') for x in cmd]
    return original(cmd, **kwargs)

original = subprocess.run
original_payload = smoke_mstar.payload

def payload():
    return original_payload(regshift=3)
if __name__ == '__main__':
    with patch.object(smoke_mstar.subprocess, 'run', run), patch.object(smoke_mstar, 'payload', payload):
        smoke_mstar.main(quiet=True)
    print('CH-EMU 0007 M7322 MAP OK')
