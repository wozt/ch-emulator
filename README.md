# ch-emulator — 0001

Experimental full-system emulator for the CHiQ U43H7L (MStar MSD6886 / m7322).
The long-term goal is to run the original MBoot/U-Boot, Linux kernel and rootfs
from a local firmware dump. This first milestone is **not** a bootable TV.

## Build (Debian 13)

```sh
sudo apt install git build-essential ninja-build pkg-config python3 python3-venv libglib2.0-dev libpixman-1-dev libfdt-dev
python3 tools/build.py
python3 tools/smoke.py
python3 -m unittest discover -s tests -v
```

The build script checks out QEMU v9.2.4 in `vendor/qemu`, installs the local
board overlay, and builds only `aarch64-softmmu` in `build/qemu`. The default
QEMU device configuration must remain enabled. The AArch64 target is chosen
because Cortex-A53 supports both AArch64 and AArch32. The smoke payload uses
AArch64 solely to validate execution; the stock 32-bit boot chain is not yet
implemented. The selected QEMU release is an experimental baseline, not a
claim of long-term maintenance or a recommendation for running untrusted guests.

Expected smoke output: `CH-EMU 0001 OK`. No firmware is required.

## What is implemented

- QEMU machine `ch-emulator`: one Cortex-A53, synthetic RAM, polling PL011 UART.
- Generic loader for a synthetic CPU-to-UART smoke test; no stock boot support.
- No network or physical TV connection in the smoke test.
- Separate local firmware directory; no firmware, keys or dumps in Git.

See [hardware status](docs/hardware.md) and [roadmap](docs/roadmap.md).
Research source: https://github.com/wozt/ch-tv-research

The local board file is GPL-2.0-or-later for QEMU integration. No vendor code
is included. Upstream QEMU retains its own licenses.

## 0002 — AArch32 synthetic bring-up

Rebuild with `python3 tools/build.py`, then run both `python3 tools/smoke.py`
and `python3 tools/smoke32.py`. Expected new marker: `CH-EMU 0002 ARM32 OK`.
The build migrates only the exact 0001 generated board; manual edits still fail.
`tools/trace32.py` can run a local raw test image at an explicit synthetic RAM
address. It does not parse or boot MBoot containers. See docs/hardware.md.

## Current status

Stock bootloader execution has reached the
U-Boot console. Linux boot is not yet validated.

See [memory measurements](docs/memory.md)
for the confirmed stock Linux RAM layout.

