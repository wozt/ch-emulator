# M7322 display emulation

This document describes the QEMU display pipeline independent of the userspace
GPU bridge. The implementation is split between reusable MStar peripheral
models (`qemu-overlay/hw/arm/ch_display.c`, `ch_ge.c`, `ch_jpeg.c`) and machine
glue (`ch_m7322.c`).

## Current status

Implemented and validated in emulation:

- native QEMU graphics console for the M7322 machine;
- GOP/GWIN register observation in the non-PM RIU aperture;
- GOP scanout from guest memory, including userspace MMA/IOVA translation;
- ARGB8888 and selected packed/YUV formats required by boot and stock UI paths;
- nearest-neighbour scaling and corrected MStar prescaler/stretch semantics;
- source clipping relative to programmed destination origins;
- GOP compositing order sufficient for the stock interface;
- level-held GOP vsync interrupt behaviour required by the stock DirectFB
  display-layer initialization;
- GE rectangle fill/bitblt operations, colour conversion and scaling;
- DirectFB-style alpha blending factors used by the stock UI, including
  straight-alpha and premultiplied source-over operations;
- NJPD baseline JPEG decode into guest memory for the bootlogo chain;
- SDL/GTK/headless frontend integration and a synthetic screendump test;
- stock settings-menu geometry and translucent/icon composition visibly
  improved and validated in emulation.

Still incomplete:

- panel timing, LVDS/Vx1 output, backlight and blanking behaviour;
- full XC scaling/composition and video-input plane modelling;
- exact hardware stretch/filter arithmetic beyond the currently used nearest
  neighbour approximation;
- every colour format, tiled mode, colour key and raster opcode;
- complete force-write/shadow commit semantics;
- dirty-memory tracking (composition is throttled/signature-based);
- video decoder output planes.

## Hardware register model

The public M7322 U-Boot RIU table places the direct GOP banks at logical RIU
index `0x120200`. Physical byte addresses are twice the logical RIU index and
are accessed through the non-PM window at `0x1f000000`.

| Block | Logical bank | Physical byte base |
| --- | ---: | ---: |
| GOP0 control | `0x120200` | `0x1f240400` |
| GOP0 GWIN | `0x120300` | `0x1f240600` |
| GOP1/2G control | `0x120500` | `0x1f240a00` |
| GOP1/2G GWIN | `0x120600` | `0x1f240c00` |
| GOP2/1G control | `0x120800` | `0x1f241000` |
| GOP2/1G GWIN | `0x120900` | `0x1f241200` |

Important offsets (in 16-bit register numbers, not bytes) come from the MStar
GOP HAL family:

- control/stretch: `MIU_SEL=0x1f`, `STRCH_HSZ=0x30`, `STRCH_VSZ=0x31`,
  `STRCH_HSTR=0x32`, `STRCH_VSTR=0x34`;
- per-GWIN stride: `0x20` registers;
- GWIN: `CTRL=0`, framebuffer address low/high `1/2`, H window `4/5`,
  V window `6/8`, pitch/horizontal memory size `9`, alpha `0x0a`.

Live firmware traffic showed that M7322 bootlogo programming uses byte
addresses in `DRAM_RBLK_L/H`, pixel units for H window coordinates and HSIZE,
and pitch derived from HSIZE multiplied by bytes per pixel. Older nearby MStar
documentation often describes 32-byte units; this distinction is important and
remains a compatibility risk for other GOP variants.

## Scaling and clipping semantics

On M7322, `STRCH_HSZ` and `STRCH_VSZ` describe the source-side stretch window,
while `HSTRCH`/`VSTRCH` contain fixed-point ratios in units of `0x1000`, with
values approximately `source * 0x1000 / destination`.

Observed stock runtime examples now decode correctly:

```text
GOP 1280x720 source, ratio 0x555/0x555  -> about 3840x2160 output
GOP 1920x1080 source, ratio 0x800/0x800 -> exactly 3840x2160 output
```

Source coordinates for clipping are computed relative to the programmed
destination origin rather than the clipped surface origin. This fixed the
stock settings-menu geometry: 720p and 1080p DirectFB planes now scale to the
expected UHD output positions instead of appearing cropped in a corner.

## GE raster and alpha blending

The GE model implements the dominant DirectFB blending operations observed in
real firmware traffic:

```text
dfbop=0x0100  ONE / ZERO                 copy
dfbop=0x5400  SRCALPHA / INVSRCALPHA     straight-alpha source-over
dfbop=0x5100  ONE / INVSRCALPHA          premultiplied source-over
```

ARGB8888 source decoding preserves alpha. Bitblt and rectangle primitives
evaluate blending factors against the existing destination pixel, including
coverage alpha for source-over operations. Initial handling exists for colour
alpha/modulation and XOR flags, but coverage is incomplete.

Visual validation in a stock boot showed translucent sidebar panels and
transparent icon/radio-button artwork rendering with the expected shapes.
Remaining graphical defects are localized raster/opcode gaps rather than basic
scanout geometry.

## Rendering path

```text
guest RAM / MIU/MMA -> GOP GWIN framebuffer -> compositor ->
QEMU DisplaySurface -> none/SDL/GTK frontend
```

The desktop launcher halves UHD destination coordinates to avoid doubling
the 1080p UI on the CPU. `--4k` and headless operation keep panel geometry.
The common single ARGB8888 full-screen 1080p plane is polled at a 30 ms
minimum interval rather than 200 ms. Without video it compares guest rows
against cached bytes and updates only the changed vertical span. Register
changes invalidate the cache. Other layouts use the generic compositor.

### Live input routing

The SDL remote manages four independent producers (`--hdmi1`, `--hdmi2`,
`--hdmi3`, `--av`). Each accepts `test`, a local file, or `/dev/videoN`.
The remote's Capture menu enumerates capture-capable V4L2 nodes only.
File playback loops; Clear releases the producer and unplugs the port.
The cable button alone does not stop a producer. HDMI3 is validated on
stock firmware. HDMI1/2 FSS and PAL AV detection are experimental.

`tools/video_inputs.py` manages FFmpeg processes in a private session
directory. File PCM uses one FIFO per port, stereo S16LE at 48 kHz.
QEMU drains all four but sends only the active input to the host backend.
This does not emulate MAD, DSP volume/mute or Bluetooth audio. Use
`--silent-inputs` to disable or `CH_AUDIO_DRIVER` to select a QEMU driver.

The stock SOURCE screen needs the ARM EGL bridge. The launcher seeds
the volatile eMMC overlay only for the known libMali extent and digest,
leaving the backing image untouched. `CH_GPU_SHIM=` opts out.

`--hdmi3 test` or `--hdmi3 FILE` starts FFmpeg and attaches HDMI3 at reset.
FFmpeg publishes a 1920x1080 BGRA frame at 25 fps by atomic rename in a
private directory under `/dev/shm`. QEMU maps the latest complete frame
below the GOP planes while HDMI3 is plugged and PCMonitor polls its FSS
line-period register. A one-second virtual-time expiry approximates source
selection. This is host composition, not guest-visible scaler DMA, audio,
or exact HDMI timing. The firmware detects 1080p59.9 independently of
host presentation rate. On boot51 the animated test counter changed 125
times in a five-second 60 Hz SDL window sample; the stock picture settings
menu blended over the pattern.

`python3 tools/smoke_display.py --hdmi3` checks UHD-to-native geometry,
FSS activation and exact opaque, translucent and transparent pixel values.

## VSync and DirectFB initialization

The stock DirectFB display-layer initialization requires GOP interrupt
progress. The implementation uses level-held interrupt semantics because a
zero-width pulse can be missed in this TCG machine. With that model, the kernel
GFLIP interrupt path executes and the DirectFB layer initialization proceeds.

This validates interrupt delivery semantics, not exact panel refresh timing.
The emulated cadence is still a functional approximation.

## NJPD JPEG decoder and bootlogo chain

The bootlogo pipeline is partly modelled end to end:

```text
eMMC boot resource -> NJPD memory JPEG ring -> decoded packed YUV422 ->
GE bitblt/colour conversion -> GOP framebuffer -> QEMU DisplaySurface
```

`ch_jpeg.c` models the NJPD transport contract used by U-Boot: MRC ring
addresses, MWC output address, write-one-clear start command and IRQ final
status. It decodes baseline JPEG with host libjpeg and writes packed YUV422
into guest memory. The observed stock bootlogo input is a 60082-byte JFIF
stream decoded as 1920x1088 (MCU-aligned height).

`ch_ge.c` then models the synchronous GE operations needed to blit/convert
that image into the boot framebuffer.

## Running

The default desktop mode opens the SDL video window and starts the standalone
GTK CHiQ remote control beside it:

```sh
./tools/start.sh
```

Headless and alternate display modes are explicit command-line options:

```sh
./tools/start.sh --headless
./tools/start.sh --gtk       # GTK window with embedded remote strip
./tools/start.sh --no-remote # SDL video window without the external remote
```

Run `./tools/start.sh --help` for the complete option list.

## Synthetic colour-bar test

`tests/display_test.S` programs GOP0/GWIN0 to scan out a preloaded 640x480
ARGB8888 framebuffer at `0x23000000`. `tools/smoke_display.py` assembles it,
runs QEMU headless, requests a monitor screendump and compares exact RGB
samples:

```sh
python3 tools/smoke_display.py
# CH-EMU DISPLAY COLORBAR OK
```

The test verifies all eight colour bars without requiring an X/Wayland server.
It is a scanout test, not a validation of the complete stock composition path.

## Relationship to the GPU bridge

The GOP/GE path described here is real QEMU display emulation. The GPU bridge
in `gpu-bridge/` is different: it renders EGL/GLES application content on the
host GPU and copies the result into guest DirectFB surfaces. After that copy,
the pixels still reach the screen through the GOP/GE scanout pipeline described
here.

Do not describe host Mesa rendering as Mali-470 hardware emulation. See
`docs/gpu-bridge.md` and `docs/mali470-emulation.md` for that boundary.

## Known uncertainties

- exact M7322 differences from nearby MStar GOP HAL implementations;
- full alpha/colour-key/modulation flag matrix;
- output routing/mux bits that may suppress otherwise valid GWINs;
- interactions between direct GOP registers and force-write/shadow commits;
- exact panel timing and video-path interactions;
- performance cost of full-frame composition under TCG.
