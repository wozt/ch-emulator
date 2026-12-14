# M7322 display emulation

This document tracks the progressive emulation of the CHiQ U43H7L display
pipeline. The implementation is intentionally split between reusable MStar
peripheral models (`qemu-overlay/hw/arm/ch_display.c`) and the machine glue
(`ch_m7322.c`).

## Current status

Implemented and validated:

- a native QEMU graphic console for the M7322 machine;
- GOP/GWIN register observation in the non-PM RIU aperture;
- decoding of the first ARGB8888 synthetic framebuffer;
- nearest-neighbour destination scaling sufficient for early tests;
- constant/pixel alpha blending in the initial compositor;
- SDL/GTK launch integration while UART remains on the terminal or in its
  configured log;
- a headless synthetic colour-bar test validated through QEMU `screendump`.

Not yet implemented:

- panel timing, LVDS/Vx1 output, backlight and blanking;
- XC scaling/composition and video input planes;
- exact stretch-ratio arithmetic;
- all colour formats and tiled/pixel-addressing modes;
- double-buffer/FWR commit semantics;
- VSync interrupts;
- dirty-memory tracking (the current compositor is throttled instead).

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

The currently used register offsets (in 16-bit register numbers, not bytes)
come from the MStar GOP HAL family:

- control/stretch: `MIU_SEL=0x1f`, `STRCH_HSZ=0x30`, `STRCH_VSZ=0x31`,
  `STRCH_HSTR=0x32`, `STRCH_VSTR=0x34`;
- per-GWIN stride: `0x20` registers;
- GWIN: `CTRL=0`, framebuffer address low/high `1/2`, H window `4/5`,
  V window `6/8`, pitch/horizontal memory size `9`, alpha `0x0a`.

Framebuffer addresses are written in 32-byte memory units relative to the
selected MIU aperture. Horizontal positions are also in memory-access units
(8 pixels per unit at 32 bpp, 16 at 16 bpp). These details are confirmed by
the synthetic test but still need validation against live firmware traffic.

## Rendering path

```text
guest RAM / MIU -> GOP GWIN framebuffer -> minimal compositor ->
QEMU DisplaySurface -> none/SDL/GTK frontend
```

`ch_display.c` maps framebuffer memory transactionally for each rendered
scanline. It currently composites GOP2, GOP1 and GOP0 in a simple bottom-to-top
order. This is adequate for the bootlogo path but is not yet a complete XC or
panel model.

Rendering is limited to one full composition every 200 ms unless the register
signature changes. This avoids recopying a large 1080p/2160p framebuffer at
the QEMU UI refresh rate while TCG emulation is already expensive. Dirty
memory tracking is the intended replacement.

## Running

The default desktop mode opens the SDL video window and starts the standalone
GTK CHiQ remote control beside it:

```sh
./tools/start.sh
```

Headless and alternate display modes are explicit command-line options:

```sh
./tools/start.sh --headless
./tools/start.sh --gtk       # GTK window with the embedded remote strip
./tools/start.sh --no-remote # SDL video window without the external remote
```

Run `./tools/start.sh --help` for the complete option list. The serial
configuration is unchanged: use the terminal by default or set
`UART_LOG`/`SERIAL` as before. The environment-variable interface remains
available for automation (`DISPLAY_BACKEND=sdl`, `DISPLAY_BACKEND=gtk`,
`GTK_REMOTE=0`, ...), with command-line options taking precedence.

## Synthetic colour-bar test

`tests/display_test.S` is a small AArch32 program that programs GOP0/GWIN0 to
scan out a preloaded 640x480 ARGB8888 framebuffer at `0x23000000`.
`tools/smoke_display.py` assembles it, loads both images, runs QEMU headless,
requests a monitor screendump, and compares exact RGB samples:

```sh
python3 tools/smoke_display.py
# CH-EMU DISPLAY COLORBAR OK
```

The test verifies all eight colour bars without requiring an X/Wayland server.
It is the first end-to-end proof that real guest memory pixels reach QEMU's
native `DisplaySurface`.

## NJPD JPEG decoder and GE bitblt models

The bootlogo pipeline is now partly modelled end to end:

```text
eMMC boot resource -> NJPD memory JPEG ring -> decoded packed YUV422 ->
GE bitblt/colour conversion -> GOP framebuffer -> QEMU DisplaySurface
```

`ch_jpeg.c` models the NJPD transport contract used by U-Boot: MRC ring
addresses, MWC output address, write-one-clear start command and IRQ final
status. It decodes baseline JPEG with the host libjpeg and writes packed
YUV422 into guest memory. The observed stock bootlogo input is a 60082-byte
JFIF stream decoded as 1920x1088 (MCU-aligned height) into MIU memory at
`0x2ac42000`.

`ch_ge.c` models the first synchronous GE command-queue operations. It reports
an idle command queue, executes rectangle fill and bitblt commands written to
the GE0 register bank, supports nearest-neighbour scaling and the RGB565,
ARGB8888 and packed-YUV422 formats needed by the bootlogo. The observed stock
operation blits the 1920x1080 JPEG output into a packed-YUV422 framebuffer at
`0x34400000`.

Live GOP2G traffic showed that M7322 bootlogo programming uses byte addresses
in `DRAM_RBLK_L/H`, pixel units for H window coordinates and HSIZE, and a
pitch byte stride derived from HSIZE multiplied by bytes per pixel. The display
scanner and synthetic test were corrected accordingly. Older MStar 4G
documentation often describes 32-byte units, so this distinction must be kept
under review when modelling all GOP variants.

## Firmware boot observations

After widening the XIU aperture, the stock chain passes panel initialization
and reaches:

```text
[AT][MB][bootlogo begin][0]
create instance at 24622510 ...
```

The following eMMC activity is real boot-resource loading (including large
multi-block CMD18 transfers), followed by CPU-intensive decode/processing. At
the time of the first synthetic display validation no GOP direct bank had yet
been programmed by the firmware. The next display milestone is to determine
whether this is merely slow TCG decoding or a later GOP/XC status wait.

## Known uncertainties

- exact M7322 differences from nearby MStar GOP HAL implementations;
- interpretation of the alpha register and blend enable bits;
- whether HSIZE is always in 32-byte units when pixel addressing is disabled;
- output routing/mux enable bits that may suppress otherwise valid GWINs;
- interactions between direct GOP registers and force-write/shadow commits;
- real panel resolution/timing. 3840x2160 remains the physical target but is
  not assumed for framebuffer dimensions.
