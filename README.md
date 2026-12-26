# ch-emulator

Experimental full-system emulator for the CHiQ U43H7L television (MStar
MSD6886 / M7322). The project runs the original secure boot chain, Linux
kernel and large parts of the stock userspace from local firmware images in a
customized QEMU machine.

The emulator is a reverse-engineering and validation tool. It is not a
complete virtual television yet: several peripherals and middleware behaviours
remain incomplete or are represented only at the register-contract level.

## Current state

Validated in the emulator at the time of this documentation update:

- SBoot, TEE/armfw/OP-TEE chain, U-Boot and Linux kernel boot;
- stock rootfs mount and userspace startup;
- Ethernet emulation with SSH access into the guest;
- USB EHCI root hubs and a partial internal MT7668 USB Bluetooth/Wi-Fi facade;
- native-format infrared remote input through the stock driver and input stack;
- GOP/GE/DirectFB display pipeline sufficient for the stock settings UI, with
  scaling, transparency and alpha blending;
- NJPD JPEG and GE bitblt paths used by the bootlogo;
- a userspace GPU bridge that renders Chromium GLES2 content with Mesa on the
  host and presents it into DirectFB surfaces;
- a Mali-470 register facade sufficient for kernel-driver discovery and
  initialization, but not Mali command-list rendering.

Important distinctions:

- GOP/GE display composition is emulated in QEMU.
- Chromium/browser 3D rendering is performed by the **host GPU** through the
  GPU bridge; it is not native Mali-470 execution.
- The Mali-470 model accepts register traffic and completes trivial jobs so
  driver initialization can proceed; it does not render frames.
- Bluetooth HID and Wi-Fi functionality are partial research facades, not full
  radio emulation.

## Build (Debian 13)

Basic QEMU build dependencies:

```sh
sudo apt install git build-essential ninja-build pkg-config python3 python3-venv \
  libglib2.0-dev libpixman-1-dev libfdt-dev
```

Additional packages used by the full tree include an ARM cross compiler,
clang, Mesa EGL/GLES development files, SDL/GTK development files and libjpeg.
The exact package list depends on which validation paths are enabled.

Build QEMU and run the host-side test suite:

```sh
python3 tools/build.py
python3 -m unittest discover -s tests -v
```

`tools/build.py` builds the matching libslirp from the QEMU wrap into
`build/qemu/libslirp-install` when pkg-config cannot find a system slirp
development package. Without this fallback, configure succeeds but silently
produces a binary without user-mode networking (`-netdev user`, SSH
forwarding).

Build the GPU bridge separately (the guest shim and the standalone server
binary used by the integration tests; the QEMU binary already embeds the
host rendering server itself):

```sh
gpu-bridge/build.sh
python3 -m unittest tests.test_gpu_bridge -v
```

The GPU bridge integration tests use Mesa's surfaceless platform and do not
require X11 or a physical television.

## Running

For an interactive demo with the stock menus over a moving HDMI3 input
(Linux desktop, FFmpeg installed), run one of:

```sh
./tools/start.sh --sdl --hdmi3 test
./tools/start.sh --sdl --hdmi3 "/path/to/movie.mp4"
```

Select HDMI3 on the TV if it was not the last source. The launcher plugs
the input automatically. The standalone remote's HDMI3 button disconnects
or reconnects the cable; SETTINGS opens the TV menu. Under each input,
File, Capture, Test and Clear change the signal live. Use SOURCE on the
remote to select the input on the TV. File audio uses the host audio
backend when PulseAudio is available (`--silent-inputs` disables it).
Capture uses V4L2 video only. Desktop mode renders the stock UI at 1920x1080 instead of doubling
it in software. Use `--4k` to restore full panel resolution.

Use the launcher and read its built-in options:

```sh
./tools/start.sh --help
```

Common modes include SDL, GTK, headless operation and the embedded/virtual
remote control. Firmware images and private dumps are intentionally not part
of the repository; local documentation and scripts describe the expected
layout.

## Documentation map

- [docs/boot-status.md](docs/boot-status.md) — consolidated boot state and
  chronological investigation history;
- [docs/display-emulation.md](docs/display-emulation.md) — GOP/GE/DirectFB
  display pipeline;
- [docs/gpu-bridge.md](docs/gpu-bridge.md) — userspace EGL/GLES bridge,
  compatibility inventory, tests and limitations;
- [docs/mali470-emulation.md](docs/mali470-emulation.md) — Mali-470 register
  facade boundaries and tests;
- [docs/hardware-verified.md](docs/hardware-verified.md) — facts measured on
  the physical television;
- [docs/memory.md](docs/memory.md) — memory layout measurements;
- [docs/roadmap.md](docs/roadmap.md) — broader project roadmap.

## Safety and licensing

Do not commit firmware images, keys, private memory dumps or generated build
artifacts. Stock firmware validation is performed locally; host-side tests
must not be represented as validation on the physical television.

The local board files are GPL-2.0-or-later for QEMU integration. Upstream QEMU
retains its own licenses. No vendor firmware code is included in this
repository.
