# Video input emulation (HDMI / AV) — research and design

Status: M2 HDMI3 signal lock observed. See the final section for the
validated register mapping; earlier entries are a chronological research log.
This document is the foundation of the
HDMI/AV input emulation mission. User requirements (2026-01, explicit):

- **Maximum register fidelity** — model what the hardware registers really
  do, not just the visual outcome.
- **HDMI and AV/CVBS in parallel** — both input types, not one or the other.
- **Priority: live streaming** — host screen capture / live video stream as
  the injected test source (a test pattern video is only the first step).

## Measurement-protocol decode + dynamic irq model (2026-12-25 session)

Register-level facts established this session (real-TV ground truth +
utpa2k/libapiXC disassembly):

- The HDMI RX sync measurement is driven by a firmware loop that pulses
  trigger bits 2/3 at 0x2e32f8 (DVI3), writes window 0x200 to 0x2e366c,
  and acks irq bit15 at 0x2e33dc. Results are read at 0x2e366c (reads
  0x0FFF when locked), 0x2e3604 (0x21 = sync-present flags), and the
  measurement cluster 0x2e3650-0x2e37a0.
- Measurement registers are read at TWO positions 0x600 apart (mirror or
  per-port overlap): e.g. 0x2e365c/0x2e305c both read 0x2450 on the real
  TV, 0x2e37a0/0x2e31a0 both 0x8082. Both positions must be injected.
- 0x2e33dc bit0 is the measurement-done irq bit: it oscillates
  0x8000<->0x8001 on the real TV. QEMU now models it: a trigger pulse
  sets bit0, a bit15 write clears it (ch_m7322.c write hook).
- 0x2e10c8 is the central measurement control (nibbles per port);
  firmware writes 0x1111 to start measurement. Real locked value 0xDDDD.
- The scaler input-sync measurement lives in the 0x260000+ aperture
  region (canonical 0x130000): sync flags around 0x260678, vertical
  period u32 at 0x2606ec. Captured real values cluster at
  0x260544-0x260578 (0xFE byte patterns = sync-detect bitmasks).
- HDE/VDE extraction in libapiXC Hal_HDMI_GetDataInfo reads canonical
  0x1720ca + per-port bank offsets (spread bytes 0x2e4194+); bank offsets
  table values 0x1000/0x1200/0x1400. Region aliased every 0x2000 bytes.
- Frequency conversion (MIPS reference, conserved across chips):
  hfreqx10 = (count converted to millihz)/100 using the 0x51EB851F
  divide-by-100 magic; vtotal is measured in lines, hperiod is a 14-bit
  count, vperiod 13-bit, invalid when saturated (0x3fff/0x1fff).

Injection interface additions:
- "msr <hexoff> <hexval>" in /tmp/ch-vi-inject: read-override semantics
  for measurement-output registers. Writes go to backing store but reads
  return the override - required because the firmware both writes the
  measurement window and reads results on the same registers.
- msr reads are qemu-logged (rate-limited) as "ch-vi-msr:" lines.
- vi-log covers the scaler measurement region as SCMEAS.

Verification trick: backing-store vi-log read values are logged BEFORE
the msr override applies; to check what the firmware actually receives
read the register from inside the guest:
  ssh chq-emu 'busybox devmem 0x1f<hexoff> 16'

Open failure mode: the player emits EV_SIGNAL_UNSTABLE ~20 s into boot
and never re-evaluates visibly. The measurement trigger loop keeps
pulsing indefinitely - whether that is normal maintenance or a failed
validation loop is undecided. The injection file for the current
experiment is /tmp/inj-msr6.txt (copy to /tmp/ch-vi-inject).

## Hardware architecture (real m7322/monaco)

```text
HDMI Rx (TMDS decoder, HDCP, EDID/DDC) ---+
                                           v
CVBS/AV in -> video decoder (VD, VBI) -> XC scaler input pipeline
                                           |
                     input window crop -> scaling -> color space conv
                                           |
                            hardware VIDEO PLANE (real-time stream,
                            pixels never transit through DRAM)
                                           |
        mix order with GOP OSD planes (graphics) -> OP2 -> panel
```

Key facts:

- HDMI carries uncompressed video. Injecting raw frames is therefore
  semantically exact — not a shortcut.
- Real-time input video is a streaming path: it does NOT allocate frames in
  DRAM (unlike decoded video which uses MVOP memory ports). The video plane
  is a live hardware pipe inside the XC scaler.
- The guest firmware programs: detection (hotplug, EDID/DDC, sync lock,
  timing analysis), the XC input window (crop), the scaling configuration,
  the output window geometry, and the plane mixing order.

## Source inventory (validated 2026-01)

### Exact-chip kernel tree — amazon-mstar-t22

`/home/wozt/dev/chiqtvhack/analysis/sdk/amazon-mstar-t22/kernel/mstar/t22/4.9`
is the **complete Linux 4.9 kernel tree for the exact m7322/monaco SoC**
(Amazon Fire TV edition). Verified contents:

- `drivers/mstar2/drv/` — MStar driver set: bdma, fcie, gflip, gpio,
  graphic, hdmitx4vx1, iic, ir, mbx, miu, mma, mmc, mpool, pm, pwm, r2, sc,
  sem, **xc**, xiu, ...
- `drivers/mstar2/hal/m7322/` — exact-chip HAL: cpu, gflip, graphic, ir,
  mbx, miu, pm, r2, sc, sem, system, ...
- **CRITICAL FINDING**: `drivers/mstar2/drv/xc/` contains ONLY `Kconfig` —
  the XC scaler driver source is NOT in this tree. The XC/HDMI-RX logic
  ships as the proprietary `utopia2k` binary kernel module on the TV.
- `hdmitx4vx1` is the HDMI **transmitter** (Vx1 panel output link), not the
  receiver. Do not confuse.

### Where the register programming really lives — MStar userspace model

On MStar TV SoCs most video-input register programming is done **in
userspace** by libraries such as `libapiXC.so` / `libapiHDMI.so`, writing
RIU registers directly through the `/dev/utopia` mmap interface. The kernel
`utopia2k` module mostly arbitrates and maps. This is why the utopia ioctl
traces (below) capture the full picture, and why register-level fidelity is
achievable from userspace library analysis rather than kernel sources.

### Monaco-exact BSP headers and libraries — the primary source (mstar-mboot)

`analysis/sdk/mstar-mboot/MstarCore/bsp/monaco/` is the EXACT chip BSP
(documented in `vendor-docs/SDK_SOURCES.md`: monaco libapiXC.a matches the
TV's libapiXC.so to within 2/1177 symbols). Complete inventory:

Headers (`include/`):
- `apiXC.h`, `apiXC_v2.h` — scaler: input windows, scaling, video plane,
  frame muxing. THE central API.
- `drvXC_HDMI_if.h` + `_EX` + `_v2` — HDMI receiver interface (sync detect,
  timing measurement, HDCP, AVI infoframes).
- `drvDDC2BI.h` — DDC/I2C channel for EDID readout.
- `apiCEC.h` — HDMI CEC.
- `apiXC_Adc.h` + `_v2` — ADC path for component/PC/CVBS inputs.
- `drvAVD.h` — the AV decoder (CVBS digitizer: sync detect, standard
  detection PAL/NTSC/SECAM, VBI). Core of the AV input path.
- `drvVIF.h` — video interface front-end (RF/CVBS demod interface).
- `drvXC_IOPort.h` — input port muxing (which physical input feeds which
  scaler input).
- `apiXC_Auto.h`, `apiXC_ModeParse.h`, `apiXC_PCMonitor.h` — timing
  analysis / auto-adjust / mode detection.
- `apiXC_mhl.h` — MHL over HDMI.
- `drvDIP.h` — DIP (the direct input port capture path).

Static libraries (`lib/`, disassemblable exact-chip object code):
`libapiXC.a`, `libapiCEC.a`, `libapiGOP.a`, `libapiVDEC.a`, plus driver
libs (`libdrvMMIO.a` shows the RIU access pattern). No VD/VIF monaco
lib here — CVBS handling lives inside libapiXC.a/AVD on this generation.

NOTE the earlier assumption was wrong: this is where register fidelity
comes from, not the utopia UTPA2 tree (which is a LATER generation —
mustang/maserati era, no monaco). UTPA2-700 is still useful for module
structure and concepts.

Other prior RE assets documented in SDK_SOURCES.md:
- `analysis/video_decoding/HDMI3_RE.md` — our own disassembly of the TV's
  libapiXC.so/libMStarSDK.so ioctl tables (ground truth binaries).
- `analysis/sdk/mstar-6a918-napoli/` — sboot monaco port with board/chip
  headers (BD_MST176A_D01A_S_MONACO).

Sources for register semantics:

- `analysis/sdk/toysoft-mstar/Chakra3_017a0d6_20170731/core/api/` —
  userspace API sources for a related MStar generation (msAPI_*).
  Inventory in progress: need to locate XC/HDMI/VD API modules.
- `analysis/sdk/utopia/` — utopia middleware tree (check for XC/HDMI
  register programming).
- `analysis/sdk/amazon-mstar-mt9022`, `amazon-mstar-t1`, `t31` — sibling
  Amazon/MStar trees, may contain driver sources missing from t22.
- TV firmware userspace libs (tvtree): `libapiXC.so`, hdmi libs —
  disassembly as last resort / cross-check.
- Schematics: `analysis/video_display/schematics/`.

### Hardware traces (real TV, already captured)

`/home/wozt/dev/chiqtvhack/analysis/video_display/`:

- `trace_hdmi1_switch.txt` — 38,941 lines: full utopia ioctl trace of
  switching to HDMI1 on the real TV.
- `trace_hdmi_switch.txt` — 24,780 lines: another HDMI switch trace.
- `trace_full_switch.txt`, `trace_hdmi1b.txt`, `trace_str.txt`.
- These are ioctl-level (function + arguments), not register-level —
  but combined with RIU heat observation in emulation they tell the story.

### What the emulator already has

- RIU heat tracker (observes which register regions the firmware programs
  in emulation — ground truth for what a source switch does).
- Working GOP/GE scanout compositing; video input planes documented as
  missing in `docs/display-emulation.md`.
- Emulated remote control (UI navigation to switch source possible).
- GOP/graphics path validated end-to-end (GPU bridge mission).

## Proposed emulation architecture

```text
host: ffmpeg/screen-capture -> raw frames -> unix socket
   -> QEMU device: HDMI Rx model
        hotplug detect pin, EDID/DDC (I2C), TMDS sync lock,
        timing analysis (measured pixel clock / H/V totals)
   -> QEMU: XC input pipeline model
        input window crop -> scaler -> output window registers
        register-faithful: firmware programs XC registers, model
        interprets them like hardware would
   -> scanout compositor: VIDEO PLANE = current injected frame,
        geometry derived from XC registers as programmed by the guest
   -> mix with GOP OSD planes -> panel output
```

Register fidelity means: the guest's real register writes (observable in
the RIU heat tracker) drive the emulated pipeline behavior — not a shortcut
"if input == hdmi then draw video". Detection flow must also be faithful:
the guest must be able to EDID-probe, detect sync lock, measure timing, and
react to hotplug/unplug exactly as on hardware.

AV/CVBS in parallel: the VD (video decoder) digitizes CVBS with sync
detection of its own; its output enters the same XC input pipeline. Model
both frontends feeding the same scaler input.

## Prior RE synthesis (from analysis/video_decoding/HDMI3_RE.md — verified on live TV)

### Call chain for a source switch

```text
chicken UI -> TvManager::setInputSource (binder)
  -> tvos MSrv service -> libMStarSDK mapi_video_base::InputSourceSwitch()
  -> libapiXC.so MApi_XC_* wrappers -> UtopiaIoctl -> /proc/utopia
  -> utpa2k.ko (9.3 MB — ALL XC/HDMI logic inside) -> RIU registers
```

Kernel modules on TV: `utpa2k`, `kdrv_xc`, `kdrv_alg`, `mdrv_ldm`.
HDMI Rx kernel symbols: `HDMIRxOpen/Ioctl/MdbIoctl`,
`HDMIRXRegisterToUtopia`, `_Hal_tmds_GetHDMI3BankOffset` (per-port TMDS
register banks — the receiver model needs per-port bank mapping).

### Physical port map (this exact board, extracted from libsysteminfo.so)

- WebUI "hdmi 1" = MAPI 24 (HDMI2) -> XC port DVI0 (80) -> TMDS RX0
- WebUI "hdmi 2" = MAPI 25 (HDMI3) -> XC port DVI1 (81) -> TMDS RX1
- WebUI "hdmi 3" = MAPI 26 (HDMI4) -> XC port DVI3 (83) -> TMDS RX3
  (RX2 physically skipped; MAPI 23/HDMI1 unused; DVI2/HDMI_MAX disabled)
- AV enabled in inputsource_3hdmi.ini (bAVEnabled=1); VGA/YPBPR/SCART off.
- Port enum (monaco drvXC_IOPort.h): NONE=0, ANALOG0-4=1-5,
  YMUX_CVBS0-7=30-37, CMUX_CVBS0-7=50-57, DVI0-3=80-83, MVOP=100-102,
  SCALER_OP=110. CVBS input = YMUX_CVBSx (30-37) + CMUX_CVBSx pair.
- INPUT_SOURCE_TYPE: VGA=0, ATV=1, CVBS=2..9, SVIDEO=11-14, YPBPR=16-18,
  SCART=20-21, HDMI=23-26, DTV=28, DVI=29-32, STORAGE=34...

### Runtime behavior (kprobe traces on live TV)

- `/proc/utopia` ioctl is THE transport; `utopia_proc_ioctl` kprobe
  recipe documented in HDMI3_RE.md (r2 = {u32 inner_cmd, u32* params}).
- Constant polling (~800-17000 ioctls/sec) by monitor threads:
  "HDMI Monitor Ta", "MSystem::Run", "Picture Monitor" etc. Cmds seen:
  1,3,4,5,6,8,9,11,12,25,33,36,37,40,41,42,43,44,48,50,52,53,88,94,98,
  103,105,148,159,438,454,460,489,800. **The detection model must answer
  these polls plausibly** — PCMonitor (438), sync status, HDMI status.
- No inner=23 (SetInputSource) visible in normal switching — the stock
  high-level switch path is mostly inside utpa2k / uses other commands.
- hdmi without signal -> TV auto-returns to previous source after ~48 s
  (no-signal timeout). The emulated detection must therefore ASSERT a
  signal, or the UI will bounce back.
- Bare cmd-23 ioctl switches TMDS mux but freezes picture: the full
  pipeline reconfig (PCMonitor relock, timing, scaler) is required —
  evidence that detection+timing must be coherent end-to-end.

### Key ioctl command numbers (our chip, from libapiXC.so disasm)

SetInputSource=23 {src,win}, WaitInputVSync=32, SetHdmiSyncMode=33,
Mux_Init=87, Mux_SourceMonitor=88, Mux_CreatePath=89, Mux_EnablePath=91,
Mux_GetHDMIPort=98, MUX_MapInputSourceToVDYMuxPORT=99,
DisableInputSource=122, GenSpecificTiming=104, GetCaptureWindow=108,
SetPanelTiming=154, SetOutTimingMode=155, SetFreeRunTiming=156,
PCMonitor_Init=435, PCMonitor=438, PCMonitor_GetSyncStatus=440.
NOTE: header enum numbering does NOT match — use disasm values.

### CRITICAL consequence for the emulator architecture

The emulated TV runs the REAL utpa2k.ko — the proprietary detection and
pipeline logic executes in the guest. Register fidelity therefore means
modeling the HARDWARE REGISTER INTERFACE that utpa2k programs/reads:

1. HDMI Rx blocks (per-port TMDS banks): clock/sync/DE detect bits,
   timing measurement registers (H/V totals, pixel clock), audio info.
   When a stream is injected on port N, reads must report a real signal.
2. VD/AVD block for CVBS: sync detect, standard detect, line count.
3. XC scaler input pipeline: input window crop, scaling coefficients,
   output window — programmed BY the guest; the model executes them.
4. Video plane mixing position vs GOP planes.
The RIU heat tracker in emulation + the live-TV kprobe traces together
pin down exactly which registers matter.

## Register bank map and MMIO encoding (M1, validated 2026-01-24)

### The RIU aperture and the two encodings

Emulator aperture: physical base `0x1f000000`, size 4 MiB; heat offsets are
byte offsets inside it. monaco register banks are documented in
`mstar-mboot/sboot/src/monaco/include/c_riubase.h` (COMPLETE table, extracted
below). Two CPU-visible encodings of the same banks exist:

- **direct**: aperture byte = riubase byte (e.g. GOP4G_0 at 0x120200 —
  matches ch_display.c GOP_DIRECT_BASE exactly).
- **spread x2**: aperture byte = riubase byte x 2 (e.g. the GOP interrupt
  register at 0x240420 = 2 x 0x120210). The kernel mostly uses this one.

To decode a heat offset in the 0x2xxxxx range: divide by 2 and look up the
bank. Offsets in the 0x1xxxxx range are direct-encoded. Low offsets
(< 0x10000) are the PM/system domain, not spread.

### monaco banks relevant to video input (from c_riubase.h)

| Bank range | Block | Role |
|---|---|---|
| 0x102500-0x1025ff | ADC_ATOP | analog front-end (CVBS/YPbPr ADC) |
| 0x102600-0x1026ff | ADC_DTOP | ADC digital top |
| 0x102700-0x1027ff | HDMI | HDMI Rx control/status (port-independent?) |
| 0x101a00-0x101aff | HDMI2 | second HDMI control block |
| 0x102e00-0x1032ff | SC0-SC4 | scaler (input window, scaling, video plane) |
| 0x103500-0x1035ff | AFEC | CVBS video decoder front-end |
| 0x103600-0x1036ff | COMB | comb filter (CVBS Y/C separation) |
| 0x103700-0x1037ff | VBI | vertical blanking data |
| 0x103980-0x1039ff | PATGEN | pattern generator |
| 0x103b00-0x103fff | VE_0/1/2 | video encoder blocks |
| 0x110900-0x110aff | DVI_ATOP/DTOP/EQ/HDCP port 0 | TMDS receiver port 0 |
| 0x113200-0x1133ff | DVI_*_1 port 1 | TMDS receiver port 1 |
| 0x113400-0x1135ff | DVI_*_2 port 2 | TMDS receiver port 2 |
| 0x113700-0x1137ff | DVI_DTOP_3/EQ_3/HDCP_3 | TMDS receiver port 3 |
| 0x113600-0x1136ff | DVI_PS | TMDS power/phase shared |
| 0x110c00-0x110cff | ANA_MISC | analog misc (HPD?, input mux?) |
| 0x102b00-0x102cff | MIIC0/1/2 | I2C masters (DDC/EDID channels) |
| 0x102800-0x1028ff | GE0 | graphics engine |
| 0x101400-0x1014ff | MVOP | decoded-video memory input ports |
| 0x120200-0x120eff | GOP4G/2G/1G/GOPD | OSD planes |

Physical HDMI jack mapping (verified on live TV): jack "hdmi 1" -> RX port 0
(DVI banks 0x1109xx-0x110aff), "hdmi 2" -> RX port 1 (0x1132xx-0x1133ff),
"hdmi 3" -> RX port 3 (0x1137xx); RX2 unused.

### First heat observation in emulation (boot, 2026-01-24)

Boot-time hot registers (CH_MMIO_HEATMAP, top-8 > 10000 accesses/5s):

- GE0 (spread 0x205004/0x20501c reads ~210k, writes 0x2050d0/0x2051xx ~16k):
  graphics-engine busy polling from DirectFB rendering — noise for our
  purpose, but a good encoding anchor.
- MIIC1 (spread 0x20571c/0x205720, reads ~70k, values 0x0200/0x0002):
  heavy I2C polling — candidate for DDC/EDID or PMU; to identify.
- SEMAPH (0x203010 r/w ~16k, value 0x0002): hardware semaphore arbitration.
- NFIE0 (0x222600/04 reads ~14k): NAND controller polling.
- PCM2 (0x2c128c reads ~226k — the hottest): power/audio control polling,
  value 0x0001.
- PM domain lows 0x0242c/0x02430 (~11k).

**CRITICAL INSIGHT**: no HDMI/DVI/SC bank appears in boot heat. The heat
tracker threshold (>10000 per 5s = busy-spin loops only) cannot see the
periodic ioctl-driven detection polls (tens/sec at most). Therefore M1
needs TARGETED LOGGING of the video-input banks (all accesses, direct and
spread encodings), plus a before/after comparison around a source switch —
not just heat.

## First emulation experiment (2026-01-24) — targeted access logging

### Tooling added

`CH_VI_LOG=1` in ch_emulator.c: logs all accesses to the video-input banks
(HDMI/HDMI2, DVI0-3+DVIPS, SC, AFEC, COMB, VBI, ADC_ATOP/DTOP(+B), ANA_MISC,
MIIC, PATGEN, VE, MVOP, GOPD), decoding both direct and spread-x2 encodings
to canonical riubase bytes with bank names. Writes always logged; reads on
first access and value change only. `CH_MMIO_HEATMAP=1` as before.

### Experiment setup

Boot of the autobrowser image (TCG), WebUI control channel established via
SSH tunnel (guest TCP/3697 confirmed LISTENING — WebUIService works in
emulation). `MStarWebUIControlClient` with `set_state_changes_enabled(True)`
issues `SetInputSource("hdmi 1")` — ack `{'res': 1}`.

### Findings

1. **The firmware itself switches to HDMI3 during boot**: UART shows
   `[AutoTest][SourceChange][SetInputSourceCmd START/END]` +
   `Change Input Source to HDMI3 Done` — completes in ~3.6 s (vs ~30 s on
   real hardware — the no-signal path short-circuits).
2. **Boot-time init touches**: ADC_ATOP/DTOP (extensive calibration), COMB
   (full CVBS decoder init), VBI, VE, ANA_MISC, SC control registers,
   MIIC heavy traffic, and a few DVI0/DVI1 touches (power/reset state).
   All logged with exact register offsets and values in the experiment
   trace — the init reference dataset.
3. **CRITICAL: after the boot-time switch completes, ALL video-input bank
   activity ceases entirely** — zero accesses to DVI/HDMI banks, zero SC
   reconfiguration, even though the "HDMI Monitor" thread is running.
   The manual WebUI `SetInputSource("hdmi 1")` produced ZERO delta over
   90+ seconds and no UART reaction (boot-stage or readiness caveat noted).
4. **Conclusion: the entire HDMI input pipeline is gated on hotplug/signal
   detection.** With no signal ever present, the firmware never programs
   the receiver or the scaler input path. The detection registers cannot
   be observed by passive watching — they only activate once HPD/TMDS
   clock/sync lock are asserted. This validates the milestone order:
   M2 (detection model) is the prerequisite that unlocks observation of
   the real pipeline configuration for M3.
5. Heat note: boot-time hottest registers are GE0 (busy polling), MIIC1,
   SEMAPH, NFIE0, PCM2 — none video-input related, confirming (3).

### Consequences for M2 design

- Injection must model, per HDMI port: HPD/cable-detect visibility,
  TMDS clock detect, sync/DE lock bits, timing measurement registers
  (pixel clock, H/V totals) — in the DVI_ATOP/DTOP/EQ banks
  (0x1109xx/0x1132xx/0x1134xx/0x1137xx) plus HDMI banks
  (0x102700/0x101a00).
- Exact bit positions still unknown — candidates: disassembly of utpa2k
  (`_Hal_tmds_GetHDMI3BankOffset` confirms per-port banked layout) and
  iterative bring-up: implement plausible lock bits, watch firmware
  reaction in vi-log, refine. This iterative loop is the established
  pattern in this project.
- CVBS path: COMB/AFEC sync detection bits, same iterative approach.
- Open question: where does the firmware read cable/hotplug presence
  (GPIO? ANA_MISC? DVI_ATOP?). The boot trace MIIC1 heavy polling may be
  related (or PMU). To resolve in M2.

## utpa2k.ko disassembly facts (M2 groundwork, 2026-01-24)

The stock `utpa2k.ko` (`analysis/stock/kernel/ko/utpa2k.ko`) is NOT stripped —
full symbols, ARM 32-bit relocatable. Access pattern: RIU base variables in
BSS (`_XC_RIU_BASE` @0x40660, `_DVI_ATOP/DTOP/EQ_RIU_BASE`, `_DDC_RIU_BASE`,
`_ACE/ADC_DTOPB/CEC/DLC_RIU_BASE`...) loaded then indexed by constant byte
offsets. Relocations (objdump -r) name the base per access site.

### Established addressing facts

- `MApi_XC_EX_Set_WhiteBalance_Pattern` accesses `_XC_RIU_BASE + 0x205c40`;
  0x205c40 spread-decodes to riubase 0x102e20 = SC0 bank — consistent with
  aperture byte offsets being used directly as constants. Therefore
  `_XC_RIU_BASE` value = kernel ioremap of the physical aperture base.
- Per-port clock detection in `_Hal_tmds_GetClockValidFlag` (0x16ce2c) —
  FULLY DECODED. Port index = arg - 80 (jump table order DVI0..DVI3).
  Register layout at `_XC_RIU_BASE + 0x1c00` (aperture offset 0x1c00 in
  the low region, since `_XC_RIU_BASE` = aperture base — proven by the
  white-balance/SC0 consistency):
  - `[0x1c10]` clock-valid STATUS, one bit per port:
    bit1 (0x02) = DVI0/port80, bit2 (0x04) = DVI1/port81,
    bit3 (0x08) = DVI2/port82, bit4 (0x10) = DVI3/port83.
    THE INJECTION MODEL MUST ASSERT THESE BITS when a stream is injected.
  - `[0x1c08]` clock-detect ENABLE: firmware reads, ORs the port bit,
    writes back — enables detection per port. Store-and-ignore in model.
  - `[0x1c0c]` per-port mode/config bit: firmware clears the port bit then
    ORs 0-or-bit depending on a mode argument. Store-and-ignore.
  Low-region note: aperture low space (0x0-0xfffff) is separately organized
  from the high flat banks; heat at boot showed real low accesses
  (0x0242c/0x02430). For the emulator only the byte offset matters —
  model at the offset, logical bank irrelevant.
- `Hal_HDMI_hpd_en` (0x174850): accesses `[base + 0x1c80 + 0x1c]`, preserves
  bits 8-15 (and 0xff00 mask), sets low byte to 0xff or 0x00 depending on
  port-enable — HPD enable control bits per port, one byte each probably.
- `Hal_DVI_clk_stable_usingportc` is a STUB returning 1 — legacy dead code;
  monaco uses the `_Hal_tmds_*` layer (clock valid/stable, DE stable, SCDC
  for HDMI 2.0, error counts). Do not trust `Hal_DVI_*` legacy decodes.
- Detection function inventory for M2 (all in utpa2k.ko):
  `_Hal_tmds_GetClockValidFlag` 0x16ce2c, `_Hal_tmds_GetClockStableFlag`
  0x16cf8c, `_Hal_tmds_GetDEStableFlag` 0x16ee54,
  `_Hal_tmds_GetClockRatePort` 0x16dc9c (pixel-clock measurement),
  `_Hal_tmds_CheckScrambleStatus`, `_Hal_tmds_GetSCDCStatusFlag`,
  `_Hal_tmds_GetErrorCountStatus14/20`,
  `_Hal_tmds_GetHDMI3BankOffset` (per-port bank mapping),
  `Hal_HDMI_GetTMDSFreq` 0x17621c, `Hal_HDMI_StablePolling` 0x176850.
  CVBS/AV path: `HAL_AVD_AFEC_GetHWHsync` 0x3f8750, `HAL_AVD_COMB_*`
  (comb lock/timing detection), `HAL_AVD_GetHsyncEdge` 0x3f9c80.
- CVBS boot traffic confirmed empirically heavy in COMB/AFEC/ADC banks —
  the AV detection chain IS active at boot (channel scanning), unlike HDMI.

### Open questions to resolve first in M2

1. RESOLVED — `_XC_RIU_BASE` = aperture base: clock-valid status is at
   aperture offset 0x1c10 (see decoded layout above). Remaining unknown:
   which OTHER detection registers (clock stable, DE stable, timing
   measurement) live where — decode `_Hal_tmds_GetClockStableFlag`
   0x16cf8c, `_Hal_tmds_GetDEStableFlag` 0x16ee54,
   `_Hal_tmds_GetClockRatePort` 0x16dc9c next; same method.
2. Extract exact per-port bank offsets from `_Hal_tmds_GetHDMI3BankOffset`.
3. Pixel clock measurement: decode `_Hal_tmds_GetClockRatePort` /
   `Hal_HDMI_GetTMDSFreq` — which register bits = frequency in what units.
4. HPD direction on the sink side: does the firmware READ cable presence
   anywhere (gpio/ANA_MISC), or does it purely drive HPD out and rely on
   clock-valid as the de-facto cable detect? (ClockValid being the poll
   target suggests the latter — simplifies injection: asserting clock
   valid + stable + timing is sufficient.)
5. Where EDID lives: DDC2BI — does the firmware WRITE edid ram or read it?
   For injection, the guest is the sink; EDID content barely matters since
   WE choose the injected timing — but DDC traffic may need to not-error.

## Milestones

- M1 research (MOSTLY DONE — see findings above):
  - finish SDK inventory: locate XC/HDMI-RX/VD userspace API sources in
    Chakra3/utopia/sibling trees — what register-level documentation exists
  - extract the exact HDMI/AV switch sequence from the utopia traces
    (detection, configuration, geometry ioctls in order)
  - observe in emulation what the firmware programs (RIU heat) during a
    source switch; cross-reference with traces
- M2: detection model — hotplug/EDID/DDC/sync lock for HDMI; VD sync
  detection for CVBS — so the guest considers the source selectable
- M3: register-faithful XC video pipeline model + scanout video plane in
  the compositor
- M4: injection transport (socket) + host streaming tool (test pattern,
  ffmpeg pipe, live screen capture — live is the priority target)
- M5: end-to-end validation: video visible on HDMI and AV inputs + docs

## Open questions

- Does any SDK tree contain actual XC HAL register definitions for monaco
  (register map for input window/scaler/video plane mux)? Check
  `utopia/` tree and sibling Amazon trees next.
- Which utopia ioctls in the switch traces correspond to input window /
  scaling / plane enable? (M1 trace analysis.)
- How does the firmware decide HDMI timing parameters — does it read the
  Rx timing measurement registers, and which ones? (Needed for faithful
  timing analysis emulation.)
- CVBS path: which VD registers does monaco use; is it in the traces at
  all (the traces may only cover HDMI)?

## M2 first implementation pass (2025-12-24)

### Injection model implemented in QEMU

`ch_m7322.c` now implements the first-cut detection model:

- Injection file `/tmp/ch-vi-inject` (same poll-and-unlink pattern as the IR
  injection), lines: `hdmi1 plug|unplug`, `hdmi2 ...`, `hdmi3 ...`,
  `av|cvbs ...`.
- Plugging asserts the per-port TMDS clock-valid bit in the status register
  at aperture byte **0x1c10** (bit1=DVI0=hdmi1, bit2=DVI1=hdmi2,
  bit4=DVI3=hdmi3 — per the `_Hal_tmds_GetClockValidFlag` disassembly).
  State re-asserted every 50 ms kick tick so firmware cannot clear it.
- `av` commands accepted and logged but model nothing yet (AFEC/COMB sync
  detection registers still undecoded — next disassembly target:
  `HAL_AVD_AFEC_GetHWHsync`, `HAL_AVD_COMB_*`).
- NOT modeled yet (watch vi-log after first activation to iterate): clock
  stable/DE stable flags (`GetClockStableFlag`/`GetDEStableFlag` still
  undecoded), timing measurement registers, hotplug presence whatever it is,
  EDID/DDC (MIIC bank) — the firmware may ask for EDID over DDC once clock
  valid asserts; the MIIC bank accesses in the boot trace may tell the
  protocol.

### Remote control integration

`tools/ch_remote.py` now has an "Input injection" section: toggle buttons
HDMI1/HDMI2/HDMI3/AV writing plug/unplug events to `/tmp/ch-vi-inject`.
start.sh auto-starts the GPU bridge host server (needed by anything EGL in
the guest — without it `ch-gpu-shim: connect failed` and the mire/Chromium
fall back or fail).

### Validation status

Model compiled into qemu-system-aarch64 (2025-12-24 build). End-to-end
validation pending: boot, plug hdmi1, switch source, watch vi-log for the
detection/pipeline activation cascade. Expected first iteration questions:
does the HDMI monitor thread start polling DVI0 bank? Does XC program the
scaler window? What else does it read that we don't model yet?

### Iteration 2 (2025-12-24 evening): EV_SIGNAL_UNSTABLE reached

Decoded the remaining detection chain from utpa2k disassembly:
- `_Hal_tmds_GetClockStableFlag`: per-port 16-bit regs at aperture
  0x1d3c/0x1d08/0x1d14/0x1d20 (DVI0..DVI3); bit14 inverted — clear = stable.
- `_Hal_tmds_GetDEStableFlag`: 16-bit at 0x2e20c4 + port*0x600, bit6 set =
  DE stable (spread encoding; canonical banks at 0x171062 + port*0x300).
- `_Hal_tmds_GetClockRatePort`: 16-bit count at 0x2e0cf0/0x2e10f0 (+0x600
  stride guessed), firmware computes (count*3)>>5; 1584 = 148.5MHz = 1080p60.

QEMU model extended accordingly. Result: after switching to HDMI1 with the
model plugged in, the "Signal faible ou absent" banner DISAPPEARED (black
screen) and the player emitted **EV_SIGNAL_UNSTABLE** — the firmware signal
state machine now reacts to the model. Missing for STABLE: timing
measurement registers (H/V totals etc.) in the per-port stat banks
(canonical 0x170600-0x171e00 — vi-log banks HDMISTAT0-3 added to catch what
the firmware polls next).

### Iteration 3 (2025-12-24 late): live-iteration interface + measurement injection proven

**Infrastructure win**: `/tmp/ch-vi-inject` now accepts `raw <hexoff> <hexval>`
pokes — 16-bit values written into the RIU backing store and re-asserted
every 50 ms tick. NO REBOOT NEEDED to iterate measurement values anymore.

**Validated end-to-end**: the firmware reads the injected clock-rate count
(`read HDMISTAT0+0x078 value=0x630` = 1584) and injected timing values
(0x898 at 0x2e0cd4/0x2e0c44) — the model-to-firmware channel is proven.

Clock-rate port order corrected: DVI0 reads 0x2e0cf0 (stride 0x400), not
0x2e10f0 as first guessed.

**Firmware behavior once detection is asserted** (hdmi1 plug + switch):
- polls the measurement region: within-bank reads at canonical 0x1706xx,
  aperture offsets 0x2e0c28/44/48/4c/54/94/98/a0/a4/c8/cc/d4/d14/1c/d60/68/
  6c/70/80 (DVI0 bank; canonical 0x170600 base)
- writes massive receiver config (82k+ writes — measurement windows like
  0xffff/0x3fff, thresholds) — the pipeline IS activating
- emits EV_SIGNAL_UNSTABLE (not no-signal): the state machine is one step
  from lock
- some measurement registers are read then written back by the firmware
  (copy/latch semantics) — the pump re-asserts every tick so model values
  win the race most of the time

**Next iteration**: decode the utpa2k timing-measurement function that
consumes these offsets (search movw constants 0xc28/0xc44/0xc48/0xc4c/0xcc8
with movt #0x2e in .text) to learn exact semantics: H/V total units, sync
frequency counts, lock bits. The bank-offset tables at .LANCHOR0 (+0x38
entries, port-indexed) in `_Hal_tmds_GetHDMI3BankOffset`/`GetHDMI2BankOffset`/
`GetDTOPBankOffset`/`GetComboPHY0Offset` hold the exact per-port bank bases —
extraction unfinished (relocations ambiguous, values 0xbb8/0x7530 unclear).
Candidate 1080p60 values tried so far without lock: htotal 2200 (0x898) /
vtotal 1125 (0x465) scattered across 0x2e0c44/48/4c/c8/cc/d4/28/54.
Note: raw poke values are parsed as HEX (0x898 not 2200).

### Operational gotchas learned
- pgrep -f self-match trap: use `ps aux | grep qemu-system-aarch64 | grep -v
  grep` and kill ALL qemu pids before rebooting; stale instances steal the
  monitor socket, SSH port and inject files (twice caused phantom results).
- The vi-log only logs reads on VALUE CHANGE — polling loops are invisible
  after the first read, which is exactly right for watching measurement.

### Iteration 4 (2025-12-24 night): measurement state machine observed

Detection-cycle read sequence after unplug/replug (DVI0 bank unless noted):
1. DE stable (0x2e20c4): 0x0 → 0x40 — model assert confirmed visible to fw
2. clock rate (0x2e0cf0): 0x0 → 0x630 — model assert confirmed
3. measurement region reads with values NOT written by the model:
   0x2e0c94=0xacc→0xac8, 0x2e0db8=0xff0/0xf00, 0x2e0dcc/d0=0xe0e→0x707
   (mirror pairs spaced exactly 0x400), 0x2e2e14=0x8000, 0x2e2d48=0x80
   — these are firmware-managed measurement window/config values being
   read back; the changing values suggest continuous re-measurement cycles
4. firmware scans other ports' areas too (0x2e2xxx = DVI1/2/3 territory)

Key architecture facts decoded this round:
- PCMonitor (MApi_XC_PCMonitor_EX_*: Get_HFreqx10/VFreqx10/Vtotal/
  InvalidTimingDetect) is the input timing measurement layer. For HDMI
  inputs the measurement happens in the HDMI Rx banks (the HDMISTAT reads),
  NOT the scaler — analog inputs use a different path.
- Results flow through a shared SRAM struct (XC resource private +0x540/
  +0x590) filled by a sampler, copied out by MDrv_XC_PCMonitor_GetStatus.
- TMDS error-count functions exist: _Hal_tmds_GetErrorCountStatus14/20,
  _Hal_tmds_SetErrorCountStatus, _Hal_tmds_ResetClockDetect — stability
  criteria likely include low error counts (zero in emulation = good).
- utopia hdmi drv tree only has hdmitx (TX) sources — no Rx semantics there.
  The big interpretation logic is _MApi_XC_PCMonitor_Offline_Detect
  (0x1028 bytes at 0xb7180) — the conversion/counting semantics key for
  next session.
- The injected totals (0x898/0x465 at 0x2e0c44/48/4c/c8/cc/d4) are consumed
  but do not lock: those offsets are NOT the hot measurement outputs —
  the hot ones are 0x2e0c94/0x2e0db8/0x2e0dcc per the poll sequence.

### Next-session concrete steps
1. Disassemble _MApi_XC_PCMonitor_Offline_Detect (0xb7180) — extract the
   timing interpretation: which counts mean H/V total, units, thresholds.
2. Identify which offsets are pure hardware measure outputs vs firmware
   config (cross-reference writes in the vi-log).
3. Alternative shortcut: read real measurement values on the REAL TV
   (read-only SSH allowed) with a real 1080p60 source plugged — ground
   truth for every register at once. Needs user to plug something in.
4. Then inject coherent 1080p60 values at the right offsets → EV_SIGNAL_STABLE
   → the XC scaler config writes that follow reveal M3 pipeline geometry.

## Session 2026-12-24 (evening): real-TV ground truth access unlocked

### Real-TV RIU access (READ-ONLY, validated)

- RIU physical base on real hardware = **0x1F000000** (NOT 0x20000000 —
  that is DRAM on real hw; 0x20000000 is an emulator-only fiction).
  Aperture byte offsets used in the emulator add directly onto 0x1F000000:
  e.g. clkvalid aperture byte 0x1c10 -> physical 0x1f001c10.
- Unmapped RIU holes read back **0xDEADBEEF** — useful signature to tell
  "register exists but zero" from "no such register".
- `busybox devmem` works on the TV via tvctl.py sh; /dev/mem accessible.
- TV busybox has NO `seq` — use while loops; transfer scripts base64-encoded
  (quoting is mangled through tvctl layers otherwise).
- ssh to emulator guest: key auth only, `ssh chq-emu` (config added to
  ~/.ssh/config, key ~/.ssh/tv_chiq_key).

### Ground-truth snapshot: logs/hdmistat0-realtv-nosignal.txt

Full 256-word dump of HDMISTAT0 bank (0x2e0c00-0x2e0fff) on the real TV
with no signal. Findings:

- Emulator firmware receiver config MATCHES real TV almost exactly
  (0x2e0c00=0x80, c28=0x40, c2c=0xffff, c30=0x3fff, c68/6c/70=0x9a,
  c94=0xac8, c98=0xa0a, ca0=0x3a83 ...). The receiver programming model
  in emulation is therefore correct — only measurement outputs are missing.
- Config mismatch: 0x2e0c44/48/4c read 0x30 on real TV but emulator
  firmware wrote 0x0 — meaning the emulator firmware stopped one config
  stage earlier OR hardware auto-set bits; investigate.
- Measurement-output candidates (zero without signal AND polled by the
  firmware in measurement phase): **0x2e0c54, 0x2e0d68, 0x2e0d70, 0x2e0d80**
  plus the known clock-rate count at 0x2e0cf0. On real TV these are all
  zero without a signal; with an active source they must carry the timing
  counts. THE decisive experiment: plug any active HDMI source into the
  real TV (no input switch needed) and re-dump — the diff reveals both
  WHICH registers and the exact VALUES/units for a known timing.

### utopia hdmi module = dead end for Rx measurement

UTPA2-700.0.x modules/hdmi/drv only covers cec/hdcp/hdmitx/mhl — the HDMI
Rx measurement path is proprietary (utpa2k/libapiXC) in all available
trees. HAL exists only for sibling chips without the Rx measure block.
Decoding must come from real-TV capture or libapiXC.so disassembly.

### Operational notes

- vi-log lines go into the QEMU -D log (logs/sboot-trace.log), not a
  separate file; CH_VI_LOG env var only enables them.
- With hdmi1 plugged from boot, firmware reads clkrate (0x630 = our
  injected 148.5MHz) and reaches EV_SIGNAL_UNSTABLE during boot itself.

## Session 2026-12-24 (late): measurement loop decoded, DVI3 bank mapping

### Input selection pitfall (IMPORTANT)

The AUTO_TEST boot sequence switches to **HDMI3** and stays there. Input
switching via injected keys did NOT work in headless boot7 (no
"Change Input Source" in UART), and WebUIService was wedged (TCP accepts
but never completes the websocket handshake — boot-dependent). Therefore:
**inject on hdmi3, not hdmi1** — the player only evaluates the SELECTED
input. hdmi1 injection still triggers the monitor thread (clkrate reads)
but no player events.

### Measurement state machine (decoded from live vi-log, DVI3)

The firmware continuously runs this loop on the active port:
```
write 0x2e3608 = 0          ; control clear
write 0x2e32f8 = 4          ; measure trigger bit2 pulse
write 0x2e32f8 = 0
write 0x2e32f8 = 8          ; measure trigger bit3 pulse
write 0x2e32f8 = 0
write 0x2e33dc = 0x8000     ; done/irq ack (periodic)
```
Measurement RESULT registers are read but the vi-log only logs reads on
value change — repeated polls of zeros are invisible.

### DVI3 = DVI0 + 0x2600 (empirical bank mapping)

Measurement-bank registers for DVI3 are at the DVI0 aperture offset
+ 0x2600, SAME low byte: e.g. DVI0 0x2e0c54 <-> DVI3 0x2e3254, confirmed
by matching low bytes in the firmware's polling set. Measurement-result
candidates polled on DVI3 (all reading 0 without modeled values):
0x2e3248, 0x2e324c, 0x2e3254, 0x2e3278, 0x2e3284, 0x2e32e8, 0x2e3400,
0x2e3414, 0x2e3798. Injected 1080p60 test values WERE consumed (firmware
read 0x465 at 0x2e3798) but no STABLE lock yet — exact semantics/units
still unknown. Also observed: 0x2e3264 read 0x20 (firmware-set status).

### Next steps (in order)

1. USER ACTION: plug any active HDMI source into the real TV (no input
   switch needed) then re-run /tmp/dumpstat.sh on the TV + the DVI3-range
   equivalent — diff vs hdmistat0-realtv-nosignal.txt reveals exact
   measurement registers AND real values/units in one shot.
2. Alternatively decode the measurement interpretation in libapiXC.so
   (PCMonitor/GetTiming path) — expensive.
3. Once EV_SIGNAL_STABLE: observe scaler XC window config -> M3.

## Session 2026-12-24 (night): measurement protocol fully decoded

### The measurement cycle (exact sequence, from vi-log interleaving)

Continuously repeated on the active port (DVI3 offsets shown):
```
write 0x2e3608 = 0     ; measure unit control clear
write 0x2e32f8 = 4     ; pulse bit2
write 0x2e32f8 = 0
write 0x2e32f8 = 8     ; pulse bit3
write 0x2e32f8 = 0
write 0x2e366c = 0x200 ; measurement window/reference = 512 (units unknown)
read  0x2e366c         ; read back
read  0x2e32c4         ; DE stable status
read  0x2e3798         ; measurement result count (ZERO without signal)
write 0x2e33dc = 0x8000 ; irq/done ack (periodically)
```
Also observed: reads at 0x2e10c8 alternating 0x1111/0 — firmware-written
config self-clearing — possibly a second measurement channel or status.

### Established facts

- 0x2e366c is a firmware-written PARAMETER (0x200=512), NOT a result.
  WARNING: raw-poke reassertion must not override firmware-written config
  registers — it breaks the measurement. (0x200 reasserted = harmless.)
- Measurement result candidates that the firmware NEVER writes:
  0x2e3798 (reads 0 no-signal on real TV), 0x2e3604 (0x21 on real TV),
  0x2e3004 (0). The vtotal-ish count is probably 0x2e3798.
- Injecting small count values (177/400/512/800 at 0x2e366c — mistake —
  and 1125 at 0x2e3798) did NOT produce STABLE. Units still unknown.
- PCMonitor state machine decoded in utpa2k: _MApi_XC_PCMonitor_Exe loops
  MApi_XC_PCMonitor_U2 (0xb8974) up to 40x, calls GetStatus/Update_
  TimingCount/SyncLoss/MDrv_DVI_HF_adjust_internal/MDrv_SC_Check_IP_Gen_
  Timing. The struct-copy layer means HDMI input measurement fills the
  struct elsewhere — the SC (scaler) sync measurement unit is likely
  involved (MDrv_SC_Check_IP_Gen_Timing) — measurement results may live
  in the SC bank rather than the HDMI receiver bank!
- libapiXC.so has full dynamic symbols (3534) — all _Hal_tmds_* present
  in userspace; MDrv_HDMI_GetTimingInfo is a thin ioctl wrapper (cmds
  31/37/38/61) — real work kernel-side in HDMIRxIoctl (utpa2k 0xbf6e4).

### THE decisive experiment remains the real-TV capture

Plug active HDMI source into real TV, re-run /tmp/dumpstat.sh, diff.
Everything else is inference. Alternatively: disassemble HDMIRxIoctl
cmd-31 handler in utpa2k for the exact conversion formula.

### Bank structure refined (two groups, different strides)

- Group A (receiver config), stride 0x400/port: DVI0=0x2e0c00,
  DVI1=0x2e1000, DVI2=0x2e1400, DVI3=0x2e1800. Same low-byte layout
  (config regs 0x94=0xac8, 0x98=0xa0a, 0xa0=0x3a83, 0xc8=0x1111...).
- Group B (measurement/de-stable), stride 0x600/port: DVI0=0x2e2000,
  DVI1=0x2e2600, DVI2=0x2e2c00, DVI3=0x2e3200. The measurement loop
  trigger/results live here (active port DVI3: 0x2e32f8 triggers,
  0x2e366c window param, 0x2e3798 result candidate).
- The alternating 0x1111 reads at 0x2e10c8 are in group-A port1 space —
  likely cross-port polling or a per-port measurement-start nibble mask
  (0x1111 = one bit per port?). Unresolved.

## Session 2025-12-25 (early): GROUND TRUTH CAPTURED with active signal

User plugged an active HDMI source into the real TV's HDMI3 and the TV
is on that input. Full measurement-bank dump archived at
logs/hdmib3-realtv-signal.txt (256 words, 0x2e3200-0x2e35ff, WITH signal).

### Model-breaking discoveries

- **clkvalid 0x1c10 reads 0x0 on real hardware EVEN WITH ACTIVE SIGNAL** —
  the clock-valid decode is wrong or that register is irrelevant to the
  detection path. Yet asserting bits there in emulation did make the
  firmware react — the reaction may come through a different mechanism.
  RE-DECODE NEEDED.
- clkrate candidates 0x2e18f0/0x2e32f0 read 0 with signal — the clockrate
  register locations in the model are wrong too.
- DE-stable real value with signal = 0x541 (bits 0,6,8,10) — no-signal
  was 0x511 (bits 0,4,8,10): bit6 set, bit4 CLEARS with signal.
  Our injection was 0x551 — wrong bit4.
- 0x2e3798 reads ZERO even with signal — it is NOT the measurement
  result register despite being read in the measurement loop.
- 0x2e366c on real hw reads 0xFFF sometimes, 0 in capture — inconsistent,
  phase-dependent. In emulation firmware writes 0x200 there.

### Key nonzero values with signal (measurement bank DVI3)

0x2e323c=0x81C5, 0x2e3240=0x38A(906), 0x2e3244=0x715(1813),
0x2e3248=0xF02A, 0x2e324c=0x2C80(11392), 0x2e3254=0x403, 0x2e3258=0x231,
0x2e3260=0x444, 0x2e3264=0xA8(168), 0x2e3270=0x707(1799),
0x2e3278=0x1D48(7496), 0x2e327c=0x71F(1823), 0x2e32c8=0x210,
0x2e32d4=0xBBB0, 0x2e32e8=0x502, 0x2e32ec=0xBF13, error/equalizer
counters at 0x2e3308-0x2e334c, 0x2e3380=0x200.
Note cluster ~1800 (0x707/0x715/0x71F) — suspiciously close to a line
count or period measurement for the source timing (TBD which timing the
source emits — unknown, likely 1080p60 or 2160p).

### Firmware behavior discovery

The measurement loop STOPS after repeated failure — the middleware backs
off (no more trigger pulses in the log tail, only idle heartbeats).
Replugging does not reliably restart it. Iteration must either reboot
or find the re-arm mechanism. ALSO: wholesale-injecting the real capture
(35 nonzero regs) did NOT produce STABLE — probably because measurement
control regs need their dynamic cycle (trigger pulses), static values
alone don't emulate the measurement handshake.

### Next session plan

1. Compare capture vs emulator poll set register-by-register; identify
   which nonzero real values are measurement OUTPUTS vs static config
   (cross-ref with no-signal baseline where available).
2. Re-decode clock-valid: with signal present, find which register/bit
   differs from no-signal in group-A banks too (dump group A with signal
   — script already on TV as /tmp/dumpa3.sh, output /tmp/hdmia3-signal.txt
   may already exist — CHECK FIRST).
3. Model the measurement handshake dynamically in QEMU (respond to
   trigger pulses with plausible counts) rather than static values.

- Group-A dump with signal (0x2e1800-0x2e1bff, supposed DVI3 config by
  stride-0x400 theory): ALL ZEROS — the stride-0x400 group theory is
  WRONG. Config for DVI3 lives in the 0x600-stride group after all
  (0x2e3200+). Archived at logs/hdmia3-realtv-signal.txt anyway.

Update end of session: with the full injection set (/tmp/inj-msr6.txt)
the firmware reads all injected measurement registers (verified via
ch-vi-msr logging: 0x2e3604/0x2e366c hot, plus 0x2e40xx/0x2e60xx HDE
region, 0x2600d4/d8 scaler sync, 0x2e10c8 central control) yet the
player still emits EV_SIGNAL_UNSTABLE once ~20 s into boot and never
visibly re-evaluates. The trigger loop keeps pulsing indefinitely.

Next-step hypotheses, ranked:
1. Transient measurement values: all injected values are steady-state
   captures. During active measurement (the first second after plug)
   the real hardware may produce different/transitional values the
   validation logic requires seeing. Capture on the real TV DURING a
   re-detection cycle (switch input away and back to HDMI3 while
   dumping registers rapidly). Requires the TV to be displaying HDMI3.
2. The kernel PCMonitor FSM (_MApi_XC_PCMonitor_Exe, utpa2k 0x132bb0)
   stability validation has not been decoded - it is the authority on
   what "stable" requires. ~4 KB of ARM asm.
3. The player evaluation at 20 s may latch before the driver init
   completes (TCG is slow); re-evaluation triggers (input switch via
   the WebUI control channel) have not been retried since the full
   injection set exists.
4. cpu interrupt line: the irq STATUS bit is modeled but the actual
   interrupt signal towards the CPU is not - if the measurement FSM is
   interrupt-driven rather than polling, it never fires. Check how the
   HDMI irq is wired in ch_m7322.c vs the real irq number in the kernel
   (grep utpa2k for request_irq in the hdmi/dvi init).

## Session 2025-12-25 (late) — scaler sync measurement cluster decoded by pure RE

### Exact register map for scaler sync measurement (from libapiXC.so monaco disassembly)

Decoded `Hal_SC_ip_get_sync_flag` (0x4214d0b4), `Hal_SC_ip_get_horizontalPeriod` (0x4214d710),
`HAL_SC_ip_get_verticalperiod` (0x42159788), `MDrv_XC_ip_get_sync_status` (0x42100824):

- **sync flag byte: halfword at byte offset 0x260678** (low byte used). Bit mapping into
  the PCMonitor state byte: reg bit0 -> state bit0, reg bit1 -> state bit1,
  reg bit3 (0x8) -> state bit4 (sync stable/locked).
- **hperiod: 0x260680**, 14 bits masked (ubfx #0,#14). Valid range: >= 0xc8 (199),
  sentinel error value 0x1fff.
- **vperiod: 0x2606ec low 16 bits, 0x2606f0 high** — measured in LINES. Sentinel 0x3fff,
  error if < 9-10. For 1080p: 1125 lines (0x465).
- DVI irq status registers (from utpa2k `Hal_DVI_irq_info`): port param 0x51 -> byte
  0x2e0b00, 0x52 -> 0x2e0f00, 0x53 (DVI3) -> **0x2e1300**, default -> 0x2e0700.
  Real TV values with active HDMI3: 0x2e1300=0xFF00 (static), 0x2e0700=0xFF2C,
  0x2e0b00=0xFF6C.

### Critical behavioral finding: validation path is HDMI-Rx-side, NOT scaler-side

boot18 experiment: injected coherent 1080p60 scaler sync measurement
(0x260678=0xFF, 0x260680=0x898 hperiod=2200, 0x2606ec=0x465 vperiod=1125).
vi-log shows the firmware NEVER READS any of these registers before or after the
EV_SIGNAL_UNSTABLE evaluation (~boot+22s). The scaler sync path is not the active
validation path at evaluation time. Validation must use the HDMI receiver measurement
(HDMISTAT bank registers / tmds measurement path).

### Measurement cycle DOES complete in emulation

vi-log loop analysis: the firmware cycle is write 0x2e10c8=0xDDDD (start) ->
write 0x2e3608=0 -> pulse 0x2e32f8=4/0/8/0 -> write window 0x2e366c=0x200 ->
write irq acks 0x8000 to all four ports (0x2e21dc/27dc/2ddc/33dc) ->
read 0x2e10c8 -> write 0x2e10c8=0xCCCC (end). NO measurement result reads inside
the cycle — pure write sequence. The cycle repeats indefinitely.

### msr mechanism verified working

- guest devmem confirms forced reads: 0x1f260414 reads 0xC010 with msr active.
- msr values latched at injection-file consumption; file consumed once per tick.
- injection timing is fine: msr lines are applied before first firmware access.

### Open questions for next session

1. Which HDMISTAT registers does the validation actually READ? The hot reads
   (0x2e3604=0x21 injected, 0x2e366c, irq regs) are known but their bit-level
   semantics are not. Decode the monaco tmds status path:
   `Hal_HDMI_GetDataInfo` register constants 0x20ca/0x2162/0x2164 (14-bit masked)
   at per-port bank offsets (HDMI3 table {0x1200,0x1400,0,0x300}).
2. NEVER captured from real TV: 0x260600-0x260700 range (scaler sync cluster)
   and the DVI3 measurement region DURING ACTIVE DISPLAY of HDMI3. Previous
   captures may be idle-state garbage if TV was not displaying HDMI3.
3. Why does the player never re-evaluate after the initial UNSTABLE verdict?
   Timer or event? Re-plug cycles do not trigger re-evaluation.
4. objdump full dump of libapiXC.so: /tmp/libapixc.asm (14MB, regenerable in 2min).
   All HAL functions have symbols (@@Base suffix).

### Tool state

- injection file: /tmp/inj-msr8.txt (125+ lines incl. SCMEAS cluster + irq regs +
  scaler sync guess). Copy to /tmp/ch-vi-inject before boot.
- boot18 running with full injection; still EV_SIGNAL_UNSTABLE.

## Session 2025-12-25 (final) — HDMI-Rx-side validation path decoded from utpa2k.ko

### Clock stable detection (the actual HDMI-side validation gate)

`_Hal_tmds_GetClockStableFlag` (utpa2k 0x16cf8c), called by `Hal_DVI_clklose_det` <-
`MDrv_HDMI_dvi_clock_detect` (0xc74e4):

- jump table indexed by (port - 0x50), reads halfwords at riu+0x2e0000-based byte offsets:
  **0x2e1d08, 0x2e1d14, 0x2e1d20** (one per port group) and **0x2e1cfc** (0x1cc0+60)
- **bit 14 (0x4000), inverted logic** (eor 0x4000 then ubfx bit14): stable when the
  raw bit is CLEAR (verify polarity against real hardware before trusting)
- NOTE: firmware never reads these offsets in current emulation boots — either the
  middleware path differs or detection never reaches this stage.

### DVI irq status registers (kernel `Hal_DVI_irq_info` 0x1752ec)
port 0x51 -> byte 0x2e0b00, 0x52 -> 0x2e0f00, 0x53 (DVI3) -> 0x2e1300, default -> 0x2e0700.
`mdrv_dvi_reset_U2` polls these (polling not CPU-irq). QEMU has NO qemu_irq wired for
DVI/HDMI — if any part of validation is interrupt-driven it can never fire. Untested.

### Key files for next session
- /tmp/libapixc.asm — full libapiXC.so monaco disassembly WITH symbols (regenerate:
  arm-linux-gnueabihf-objdump -d analysis/stock/mslib/utopia/libapiXC.so)
- /tmp/utpa2k-full.asm — full kernel utopia disassembly with symbols
- logs/hdmim3-realtv-signal.txt — real DVI3 measurement zone 0x2e3200-0x2e37fc with
  active signal. ALL 18 nonzero regs are injected in /tmp/inj-msr8.txt.
- NEVER captured: 0x2e1c00-0x2e1e00 (clock stable flags), 0x2e0a00-0x2e1400 (irq status
  detail), 0x260600-0x260700 (scaler sync cluster) — all with HDMI3 DISPLAYED.

### Verdict on static injection approach
All real captured measurement values are consumed by the firmware, measurement cycle
completes, yet EV_SIGNAL_UNSTABLE at ~boot+22s and no re-evaluation ever. Either:
(a) validation needs interrupt delivery (no irq wired in QEMU),
(b) validation needs dynamic/transient values (measurement-done bit transitions),
(c) the active validation path reads registers never captured (0x2e1cxx/0x2e1dxx clock
    stable region is the prime suspect — bit14 flags).
Next session should capture 0x2e1c00-0x2e1e00 on real TV OR decode the middleware
player's signal-detect caller chain up from EV_SIGNAL_UNSTABLE emission.

## Session 2025-12-25 (evening) — irq wired, MSR table bug fixed, extraction running

### THE bug of the session: CH_VI_MSR_MAX=128 silently truncated 224-entry injection
All prior injection experiments are INVALID — entries beyond 128 were silently dropped
(including clock-stable flags and half the measurement zone). Fixed to 512.
Now verified in guest: all injected values readable (0x1cfc=0xF8AF, 0x1d20=0x8027,
0x2e6378=0x786, 0x2e6944=0x7F10...).

### Clock stable flags — decoded AND working
- `_Hal_tmds_GetClockStableFlag` reads LOW RIU banks (NOT 0x2exxxx!): phys 0x1F001D08/
  0x1F001D14/0x1F001D20/0x1F001CFC, bit 14. DVI3 uses 0x1D20 (real TV: 0x8027, bit14
  clear = no clock loss). Base symbol: `_XC_RIU_BASE` (relocation-verified).
- clklose logic: `clocklose = raw bit14` (after double inversion).
- Kernel confirmed reading 0x1d20 in emulation -> correct 0x8027. STILL flaps.

### irq 42 (scaler) — wired and firing
- Real TV: irq 42 "scaler, (null)" 11.8M hits. Emulation: was ZERO — never wired.
- Implemented: fires on measurement trigger pulses (drop-then-raise edge, lowered on
  ack). boot22: 334k hits — the irq model works.
- `_mdrv_HDMI_CheckPacketReceiveProc` exists in kernel — interrupt-driven detection chain
  confirmed. Packet receive count derives from GetDataInfo types 2/3 (canonical 0x2162/0x2164).

### Measurement zone 0x2e6300-0x2e7000 captured (real TV, active HDMI3)
logs/… 60 nonzero regs — mirror pairs confirmed (0x2e68xx/0x2e6cxx stride 0x400,
0x2e40xx/0x2e64xx stride 0x2400). All injected. Counter candidates: 0x2e6378=0x786,
0x2e6940=0xA80, 0x2e6944=0x7F10, 0x2e6944 mirror 0x2e6d44.

### Consumption map (boot22, msr reads)
- 0x260278 -> 3 read ~1189 times — HOTTEST register, scaler region, purpose unknown
- clock stable flags all read (~120x each)
- 0x2e6740 -> 0x401 read 99x
- measurement extraction reads happen but rarely logged (rate-limited logging)

### Current state: STILL EV_SIGNAL_UNSTABLE + TMDS flap loop
Everything register-static is now correctly injected and consumed. The flap loop
(stable power on -> unstable power down, 10ms cadence) persists. Open theories:
1. timing validation cross-check fails on something subtle (values real but the
   validation window expects them to appear in specific sequence),
2. packet receive count never increments (HDMI packets never flow — static values
   may not emulate a LIVE stream; the count CHANGE is what's monitored),
3. some still-unidentified register in the validation path reads zero.

### Next session priorities
1. Decode the timing validation function (the verdict) — follow callers of
   Hal_HDMI_GetTimingInfo upward to the detect task; identify exact pass/fail logic.
2. Investigate 0x260278 semantics (scaler bank, hot-polled).
3. Consider dynamic model: packet count incrementing, measurement counters that
   refresh per trigger cycle rather than static.


## Session 2026-12-25 (evening) — THE FLAP IS DEAD: edge-latch root cause + full SDK source located

### Root cause of the TMDS clock stable/unstable flapping — FIXED

`_Hal_tmds_GetClockValidFlag` (utpa2k 0x16ce2c, confirmed against SDK source
`mhal_hdmi.c`) is an **edge-transition latch** mechanism, not a level flag:

- latch status at aperture byte **0x1c10** (bit1=DVI0, bit2=DVI1, bit3=DVI2,
  bit4=DVI3) — set by hardware ONCE when the TMDS clock changes state
- clear register at **0x1c08**: writing a 1 bit clears the matching latch bit
- arm/edge-select at **0x1c0c**: bit=1 watches for clock-becomes-stable,
  bit=0 for becomes-unstable; the power-control state machine toggles it
- `_Hal_tmds_PowerControlHandler` alternates: power-on when (valid(FALSE) ||
  stable-flag), power-down when valid(TRUE). A permanently-set latch makes
  the machine toggle power down/up every 10 ms — the exact flap observed.

QEMU model bug: the clkvalid bit was re-asserted every kick tick, so the
firmware's clear could never stick. Fixed in ch_m7322.c: latch bit set
one-shot on plug/unplug transitions only, writes to 0x1c08 clear the latch
(write-1-to-clear), plug state tracked separately (ch_hdmi_plugged_mask).
Result: **flaps=0 across a whole boot**, and an unplug/replug cycle produces
exactly one power-down/power-on pair per edge — identical to the real TV.

### Clock-rate measurement register corrected (monaco, from disassembly)

`_Hal_tmds_GetClockRatePort` (0x16dc9c): rate = (count*3)>>5; count registers
at **0x2e04f0/0x2e08f0/0x2e0cf0/0x2e10f0** for DVI0..DVI3 (stride 0x400).
DVI3 = **0x2e10f0** (the old model used 0x2e18f0 — wrong). count 1584 (0x630)
yields 148.5 MHz = 1080p60. With the count injected the AutoEQ phase now
STARTS (first time ever): dmesg shows "TMDS auto EQ not done finish port 3".

### AutoEQ done flag (monaco, from disassembly 0x16f450)

bit7 of **0x2e1300** for DVI3 (per-port irq-status-style register, stride:
DVI0 +0x300 region — same register family as Hal_DVI_irq_info: DVI1 +0x700,
DVI2 +0xf00, DVI3 +0x1300). Firmware clears it via bit15 writes to +4
(0x2e1304). Injected msr 2e1300=0xFF00 reads correctly in the guest, yet the
EQ wait still timed out in boot27 — UNRESOLVED, needs the trigger-side
analysis: `_Hal_tmds_AutoEQFunctionTrigger` may gate on more status bits.

### THE SDK SOURCE IS LOCAL — end of blind disassembly

`chiqtvhack/analysis/sdk/utopia/UTPA2-700.0.x/` contains the full C source of
the detection stack (sibling chip M7621, same logic, different bank
addresses — use for LOGIC, verify addresses in the monaco binary):

- `modules/xc/hal/M7621/xc/mhal_hdmi.c` — power control, clock detect, EQ
  state machines, all TMDS polling (Hal_HDMI_StablePolling master)
- `modules/xc/drv/xc/mdrv_hdmi.c` — kernel polling task, packet receive,
  HDCP checks
- `modules/xc/drv/xc/mdrv_sc_ip.c` — MDrv_XC_ip_get_sync_status: the sync
  verdict construction (hperiod/vtotal/clock-detect gates)
- `modules/xc/api/xc/apiXC_PCMonitor.c` — THE middleware verdict machine:
  _MApi_XC_PCMonitor_DetectSync -> MDrv_XC_GetSyncStatus -> XC_MD_SYNC_LOSS
- `modules/xc/hal/M7621/xc/mhal_ip.c` — scaler measurement accessors:
  hperiod = REG_SC_BK01_20_L, vtotal = REG_SC_BK01_1F_L (main window),
  sync detect status bits 0/1/3

### The remaining chain to the lock (middleware verdict)

The player EV_SIGNAL_UNSTABLE is emitted by the middleware PCMonitor. Its
inputs: (1) XC_MD_SYNC_LOSS must be clear — requires dvi_clock_detect false
(now satisfied) AND valid hperiod/vtotal from the SCALER measurement block
(SC bank 01 regs 0x1F/0x20); (2) the scaler measurement unit must be muxed
to the hdmi input — the middleware configures this when it starts monitoring.
Next session: implement/trace the scaler measurement registers in QEMU
(the SC banked register file mapping for monaco) using the source as spec.

### Verified port-mapping jump tables (monaco, decoded from raw table bytes)

    AutoEQDone: DVI3 -> 0x2e1300 bit7        ClkStable: DVI3 -> 0x1d20 bit14 inv
    ClkValid:   DVI3 -> 0x1c10 bit4          ClkRate:   DVI3 -> 0x2e10f0

All confirmed correct against the injected values (devmem reads in guest:
0x2e1300=0xFF00, 0x2e10f0=0x0630). OPEN MYSTERY: despite bit7 reading set,
the AutoEQ wait still timed out once at boot ("not done finish", printed
14.5s in). The kernel read path for 0x2e1300 must be re-examined — either
the read does not hit the msr override in that context, or the EQ trigger
sequence clears the backing store in a way that interacts with the read.
Note the irq count was very low in boot27 (552) — the measurement trigger
loop may not be running continuously, which changes which irq-status bits
the EQ logic sees. NEXT: trace a live EQ wait cycle with the vi-log fixed
(CH_VI_LOG propagation through start.sh is broken — qemu_log output never
lands in the boot log; use --trace-log or fix the env plumbing).

## Session 2026-12-25 (late) — verdict path fully decoded, banking myth busted

### Monaco scaler measurement is DIRECT-MAPPED (no bank window)

Disassembly proof (utpa2k): Hal_SC_ip_get_horizontalPeriod (0x17874c) reads
**0x260680** directly (ubfx 14 bits); Hal_SC_ip_get_sync_detect_status
(0x178274) reads **0x260678** and takes the HIGH byte. No bank-select write
anywhere near. The M7621-style banked window (bank select at 0x260000,
256-byte window) is a legacy scheme — a bank-aware read model was added in
ch_m7322.c but is probably unnecessary for monaco (kept, harmless).

Verdict inputs (MDrv_XC_ip_get_sync_status, from SDK source):
- sync detect byte at 0x260678 hi-byte: bit0=vsync-present, bit1=hsync, bit3=interlace
- hperiod 0x260680: loss if == 0x3FFF-mask or < 10
- vtotal 0x2606ec: loss if == mask or < 200
- XC_MD_SYNC_LOSS if MDrv_HDMI_dvi_clock_detect (now satisfied)
All injected in boot28 (0x260678=0xFF, 0x260680=0x898, 0x2606ec=0x465) —
verdict STILL unstable. Measurement zone coverage verified complete vs the
real-TV capture (0x2e6404/08/0c read zero on real TV too — not a gap).

### KEY OPEN QUESTION — is hdmi3 ever SELECTED in the middleware?

The player emits EV_SIGNAL_UNSTABLE once at ~20s and NEVER re-evaluates —
not even on a hot unplug/replug cycle (verified boot28). The middleware
PCMonitor only measures the input it has SELECTED; nothing in the boot flow
selects hdmi3 (the TV would boot to its last/default source). The kernel-side
hdmi rx detection now runs perfectly (that is receiver-autonomous), but the
scaler measurement chain only activates when the middleware routes the input
to the scaler. NEXT SESSION: use the IR injection / GTK remote to send the
hdmi3 source-select key and watch the full evaluation light up. This is
very probably the final missing piece — the emulator must be DRIVEN like
the real TV: select the input after boot.

### vi-log plumbing fixed recipe

start.sh routes qemu -D to --trace-log file; CH_VI_LOG=1 env + 
`--trace-log=/tmp/vilogX.log` captures everything. boot27/28 logs in /tmp.

## Session 2026-12-25 (final segment) — input-selection experiment prep

### IR/remote injection mechanics (verified working in boot29)

- IR injection: write scancode `0x40bfXX` to `/tmp/ch-ir-inject` — the FIFO
  gets consumed (vi-log shows fifo reads at 0x7b60). SOURCE key = 0x14.
- The real remote is BLUETOOTH (mtkrc) — `/tmp/ch-bt-hid-inject` with HID
  usages is the alternate path (ch_remote.py --bluetooth). The middleware
  may listen to BT only — if IR keys produce no reaction, use BT.
- Boot29 showed the UI compositing 1920x1080 frames (middleware alive) but
  no obvious reaction to two SOURCE presses — inconclusive: boot may have
  been too early / BT-only input / source menu needs navigation.

### NEXT SESSION exact plan

1. Fresh boot; wait for full middleware init (~3 min TCG)
2. Test input reaction: inject keys BOTH ways (ir then bt) — check boot log
   for input-key handling (middleware logs key events in plaintext)
3. If the source menu opens: navigate with down/ok to hdmi3. If keys dead:
   investigate the mtkrc input path in the middleware (who reads the HID)
4. ALTERNATIVE stronger path: find the boot-input config — the TV boots to
   the last-used input stored in the config partition/database; if hdmi3
   can be set as boot input, the middleware selects it automatically with
   no key navigation at all. Look in the guest: /config or the tvos
   database for the input-source setting (factory menu / persist props).
5. Once hdmi3 is selected: watch the scaler measurement chain light up in
   the vi-log (hperiod/vtotal reads at 0x260680/0x2606ec — already injected)
   and the PCMonitor verdict — expect EV_SIGNAL_STABLE.

### Remaining unexplained (non-blocking)

- AutoEQ "not done finish" despite bit7 of 0x2e1300 reading set — the
  monaco EQ state machine is NEWER than the M7621 source ("extend" states
  on real TV) — decode the monaco version if EQ turns out to matter.
- The real TV reads scaler measurement regs as ZERO even while displaying
  hdmi3 — consistent with measurement being active only during detection
  or a monaco measurement-enable bit we have not identified. In emulation
  the values are injected statically, which is fine either way.

## Session 2026-12-25 (continuation) — THE MISSING CLOCK-STABLE FLAGS + input selection solved

### CRITICAL FIX: clock-stable flags were never in the injection file

All the "clock-stable injection" tests of previous sessions were done by hand
at runtime and NEVER persisted to /tmp/inj-msr9.txt. Every fresh boot ran
without them — the HDMI RX clock-stable verdict gate always read zero.
Now persisted:
    msr 1d20 8027
    msr 1cfc F8AF
    msr 1d08 CFFE
    msr 1d14 F1DF
Verified live in guest: devmem 0x1f001d20 -> 0x8027.

### Input selection is NOT the blocker (boot30 proof)

- IR injection format: write ONLY the command byte (e.g. "14" for SOURCE),
  NOT the full scancode. Keys reach the middleware (volume key produced an
  AudioManager event).
- boot30 log: "[AUTO_TEST] Change Input Source to HDMI3 Done [16156]" and
  InputSource_ChangeAudioSource enInputSourceType 25 — and the SDK headers
  confirm E_HALSYS_INPUT_SOURCE_HDMI3 = 25. The middleware selected HDMI3
  (boot config or key navigation), so PCMonitor/arming was active.
- The QEMU monitor screendump works (socket /tmp/ch-emulator-monitor.sock,
  "screendump /tmp/x.ppm") BUT the screen is BLACK even with middleware up:
  the composer scanout is not emulated yet (M3) — blind navigation only.

### New observations (boot30, input=hdmi3, clock-stable missing)

- The middleware polls 0x260278 continuously (1543 reads) — the real hot
  sync/input-status register (oracle value 0x0003 = injected). The classic
  measurement regs 0x260678/680/6ec were read only ONCE — validation ran
  once and did not pass (clock-stable was zero at that time!).
- Repeating config writes: 0x260014=0x800 / 0x260018=0xd000 alternating.
- irq42 scaler fired only 309 times then went FLAT — heartbeat (20 Hz in
  kick timer) stops being delivered or is masked. Real TV: millions of
  hits continuous. UNRESOLVED — watch in boot31: does it stop, when, why.
  Note: irq is edge-triggered; qemu pulse 0-1-0 in one tick may coalesce.
- EV_SIGNAL_UNSTABLE persisted in boot30 BUT the clock-stable flags were
  missing the whole boot — the validation ran once with zero flags and the
  player may have latched. boot31 is the first clean test with everything.

### boot31 = first boot with complete injection from power-on

178 msr entries including clock-stable flags. Watch:
1. irq42 count over time (flat-line? when?)
2. EV_SIGNAL_STABLE / EV_SIGNAL_UNSTABLE in the boot log
3. whether input boots to hdmi3 directly (persisted config) or needs keys
4. TMDS/EQ kernel messages

## Session 2026-12-25 (part 3) — scaler irq-status register decoded; dynamic model

### 0x260278 is the scaler IRQ STATUS register (not a measurement!)

Evidence: the firmware reads 0x260278 then writes 0 to 0x2601fc in a tight
loop — classic irq read-status / ack-clear pattern. Static injection of the
oracle value 0x0003 made the irq bits impossible to clear: the handler
cleared, the bits stayed set, irq storm, and Linux DISABLED irq42 after a
few hundred hits ("irq nobody cared" logic). That explains irq42 going
flat at 309/25 hits in every boot.

Fix implemented in ch_m7322.c (copied to vendor/qemu/hw/arm/ before build):
- ch_sc_irq_status dynamic byte at 0x260278/79, re-asserted to 0x3 every
  kick tick (vsync-ish), write-to-zero at 0x2601fc-0x260200 clears it.
- The msr table entry "msr 260278 3" is dead (dynamic check runs first).
- Build: cp overlay to vendor/qemu/hw/arm/ch_m7322.c, then
  cd build/qemu && ninja qemu-system-aarch64.

### HDMI sync verdict chain fully decoded from source (MDrv_XC_ip_get_sync_status)

For HDMI/DVI inputs the verdict is:
1. detect-status byte (0x260678): bit0/bit1 = vsync/hsync POLARITY,
   bit3 = interlace — NOT sync presence!
2. hperiod (0x260680): HSYNC_LOSS if == mask or < 10 — 0x898 is fine
3. vtotal (0x2606ec): VSYNC_LOSS if == mask or < 200 — 0x465 is fine
4. **the decisive HDMI gate: MDrv_HDMI_dvi_clock_detect(port) — TRUE means
   SYNC_LOSS.** This is the clock-stable bit14-inverted flag chain
   (0x1d20 for port3) — NOW INJECTED in inj-msr9.txt (was missing!).
HDMI needs MD_TIMING_STABLE_COUNT=120 consecutive stable polls (~vsync
rate!) — any wobble in measurement resets the counter.

### Boot31 facts

- Input hdmi3 auto-selected at boot (persisted guest config — no keys
  needed). "[AUTO_TEST] Change Input Source to HDMI3 Done [15817]"
- 0x1f001d20 reads 0x8027 live — clock-stable injected correctly from boot
- The middleware NEVER reads 0x260678/680/6ec in normal operation — the
  PCMonitor measurement validation runs rarely or is gated upstream
- irq42 was flat at 25 (pre-fix). boot32 tests the clearable-irq model.

### Open questions for next session

1. boot32 results: does irq42 now count continuously? does validation
   proceed (watch for repeated reads of 0x260678+ or EV_SIGNAL_STABLE)?
2. If validation still absent: find what gates PCMonitor start for HDMI —
   possibly the kernel HDMI detection state (AutoEQ "not done" mystery)
   or the middleware waiting on a packet-flow/interrupt condition.
3. The DVI/HDMI/HDCP interrupt E_INT_IRQ_DVI_HDMI_HDCP (monaco irq number
   TBD) is NOT wired in QEMU — interrupt-driven hdmi detection path.

## Session 2026-12-25 (part 3 end) — irq decode CORRECTED

IMPORTANT CORRECTION: the read/clear irq hypothesis is wrong as stated.
boot32 evidence: 768 writes to 0x2601fc but only 2 reads of 0x260278.
The 0x2601fc writes are a standalone config loop, NOT irq acks. The
"1107 reads of 0x26027x" earlier matched the awk prefix loosely — verify
exact offsets before trusting. The clearable-irq model in the binary is
harmless but probably irrelevant. irq42 still flat at 535 in boot32.

Next session priorities (in order):
1. Extract the EXACT offsets read in the 0x260xxx range from a vilog
   (awk on the full off= field, not prefix) — identify what the middleware
   really polls.
2. Decode the 0x2601fc write loop purpose in the monaco binary.
3. The middleware never runs the measurement validation reads — find the
   gate in the middleware (tvos binary) that starts PCMonitor for hdmi:
   likely waiting on kernel hdmi state. The "HDMI Monitor Task" thread
   in the boot log is the suspect — find what it waits for.
4. AutoEQ "not done finish" mystery from boot27 still unexplained — the
   monaco EQ state machine differs from M7621 source.

## Session 2026-12-25 (part 4) — AutoEQ gate PASSED, DE-stable identified

### AutoEQ done bit decoded and passed (HUGE)

- M7621 source: EQ-done = bit7 of COMBO_PHY1_P3_40. Monaco reg 0x2e1300.
- THE INJECTED VALUE WAS WRONG: 0xFF00 has bit7 CLEAR! The real-TV capture
  caught the POST-ACK state (hardware clears bit7 after the firmware acks).
- Fix: msr 2e1300 FF80 (bit7 set) — now in inj-msr9.txt.
- VERIFIED in boot33 vi-log: read 0x2e1300 -> 0xff80 then the firmware
  writes the ack bit15 to **0x2e1304** (monaco ack at +4, not +2 like
  M7621). AutoEQ WAIT_DONE -> CHECK_STABLE transition confirmed — first
  time ever the EQ state machine passes.

### DE-stable register identified: 0x2e3360

- Signature: same register read 5x consecutively (ucStableCount=5) after
  each EQ ack — 0x2e3360 in the HDMISTAT3 zone, 4 cycles observed.
- M7621 logic: bit6 must read SET for DE stable.
- TRAP: the firmware WRITES its config to the same register (0xfc00/0xfd00,
  bit6 clear) — a raw injection loses the race (backing store overwritten
  between kick ticks). Must use an msr override that preserves bit6.
- Hot-injected msr 2e3360 FC40 in boot33 but the detection cycle had gone
  quiescent — needs a fresh boot. NOW PERSISTED in inj-msr9.txt (the raw
  FC03 line was replaced).
- NEXT: fresh boot and watch CHECK_STABLE -> CHECK_DONE, then whatever
  gates after (the post-EQ sequence reads 0x2e4700 HDMIMEAS zone and
  measurement results — map what comes next if it stalls again).

### Ack-order detail for next analysis

After the EQ ack the sequence also acks 0x2e3300 (write 0x8000 then 0) —
another status register in the DVI3 block. Unknown role; watch it.

### Boot lifecycle note

Detection cycles are finite: after N failed cycles the hdmi polling goes
quiescent (reads stop, only the 0x2e*1dc/0x2e*dc 0x8000 writes continue).
Hot injections must land EARLY or the machine stops re-checking. Prefer
persisting to inj-msr9.txt + fresh boot over hot injection.

## Session 2026-12-25 (part 5) — DE-stable passing; detection completes cycles

### Verified state (boot33/34)

- EQ-done (0x2e1300=FF80) + DE-stable (0x2e3360=FC40 msr override) BOTH
  injected from boot — the kernel detection now runs full cycles:
  EQ trigger -> done -> ack at 0x2e1304 -> DE 5x-check passes -> proceeds
  to measurement-phase reads (0x2e47xx zone, 0x2e3604=0x21, clock-rate
  0x2e10f0=0x630, clock-stable 0x1d08/14/20/1cfc all correct).
- After cycles finish, detection goes quiescent (only irq-ack writes
  remain). A hot unplug/replug RE-TRIGGERS full detection — reliable way
  to force re-evaluation without rebooting.
- CAREFUL: `echo ... > /tmp/ch-vi-inject` WIPES the msr table for the
  running boot — always append (>>) or rewrite the full file.

### Current wall (boot34)

- Verdict still EV_SIGNAL_UNSTABLE. All kernel-side gates we know pass.
- The middleware reads the scaler measurement regs (0x260678/680) only a
  handful of times after replug — PCMonitor is NOT continuously polling.
  Either the middleware monitor task gates on something else, or it uses
  a different validation path than the utopia PCMonitor.
- HDMI Monitor Task (mapi thread in tvos) starts after the input switch —
  its logic is the next RE target: find what it polls and what it waits
  for. Strings in tvos binary + the utopia ioctl interface.
- Suspects remaining: (a) packet-flow dynamics — real stream counters
  increment; static injection may fail the "count change" check in
  _mdrv_HDMI_CheckPacketReceiveProc; (b) the DVI/HDMI/HDCP cpu interrupt
  never fires in QEMU; (c) middleware-specific status bits not yet
  identified.

### Method note

The seq of a detection cycle is fully observable in the vi-log —
use /tmp/eqseq.py for compressed traces. msr log lines are rate-limited
(1/64) — multiply counts.

## Session 2026-12-25 (part 6) — three subagent reports: two hypotheses eliminated

### ELIMINATED: cpu interrupt hypothesis

E_INT_IRQ_DVI_HDMI_HDCP = hwirq 52 (SPI 52 / linux irq 84) is ONLY an
HDCP2.2 fast-path (_mdrv_HDCP_IsrHandler). Detection is 100% polling-task
driven (10ms _mdrv_HDMI_PollingTask). No need to wire it in QEMU.

### ELIMINATED: packet-flow dynamics hypothesis

Packet reception (REG_HDMI_DUAL_0_01_L = W1C latch, bit3=AVI etc.) does
NOT feed bTimingStableFlag — orthogonal to the verdict. Only AVI bit3 has
a downstream consumer (YUV420 switching). No dynamic counters needed.

### CONFIRMED: middleware polls PCMonitor continuously (subagent 3)

- The "HDMI Monitor Task" issues MApi_XC_PCMonitor (utopia cmd 438) every
  ~30ms — full ioctl sequence captured in
  analysis/video_decoding/trace_full_switch.txt and HDMI3_RE.md
- verdict enum: STABLE_NOSYNC=0, STABLE_SYNC=1, UNSTABLE=2
- kernel needs HDMIStableCount consecutive good reads (customer ini = 4!)
- EV_SIGNAL_UNSTABLE = 0x20001023 decoded (ENUM_SIGNAL_UNSTABLE)
- hdmi3 = mux port DVI3 = 83 (E_MUX_INPUTPORT DVI0..3 = 80..83)
- debug lever: utlog.so LD_PRELOAD recipe in HDMI3_RE.md (on real TV)

### Oracle values re-verified on working real TV (2026-12-25)

- 0x2e3604 = 0x0021 — matches injection, confirmed correct
- 0x2e3360 = 0xFC03 — BIT6 CLEAR on the working TV! Either monaco's
  DE-stable logic differs from M7621 (which requires bit6 SET) or
  0x2e3360 is not (only) the DE register. We inject FC40 (bit6 set).
- 0x2e1300 = 0xFF00 (post-ack, bit7 clear — as decoded)
- bit14-clear-everywhere clock-stable test: NO verdict change

### THE decisive next step (everything else is exhausted)

Disassemble MDrv_XC_PCMonitor / MApi_XC_PCMonitor in the monaco utpa2k.ko
(/home/wozt/dev/chiqtvhack/analysis/stock/kernel/ko/utpa2k.ko) — kallsyms
names in analysis/stock/kernel/kallsyms.txt (MApi_XC_PCMonitor,
MDrv_XC_GetSyncStatus, MDrv_XC_PCMonitor_*). Trace EXACTLY which registers
the monaco PCMonitor reads for DVI/HDMI inputs and what bit patterns gate
STABLE_SYNC. The polling loop visible in the vilog (0x2e3604, 0x1dxx,
0x2e10f0 repeating) is probably the hdmi-rx 10ms task, NOT the PCMonitor —
determine whether PCMonitor measurement reads even happen kernel-side.

## Session 2026-12-25 (part 7) — PCMonitor flow fully decoded; the SyncLoss gate

### Monaco PCMonitor exact verdict chain (utpa2k.ko disassembly + M7621 source)

MApi_XC_PCMonitor_U2 per-poll flow:
1. Hal_SC_Check_IP_Gen_Timing — byte at phys **0x205C40 bit0**: SET = scaler
   generates own timing -> return early, NEVER measures. Emulation reads 0
   (correct — real TV also 0). PASSES.
2. rate-limit: skip if no timing-change flag and < PC_POLLING_COUNTER ms
3. HDMI pixel-repetition check reads MDrv_HDMI_avi_infoframe_info(BYTE_5)
   — needs AVI packet reception (hdmi rx packet path)
4. KEY GATE: `MDrv_XC_PCMonitor_SyncLoss` (0x10be7c) — reads kernel state
   bytes (resource struct +0x55f/+0x5af) fed by the hdmi rx detection.
   DetectSync (the scaler measurement at 0x260678/680/6ec) ONLY runs when
   SyncLoss returns TRUE. **In emulation ZERO scaler reads ever happen —
   either SyncLoss never true, or the kernel state machine believes sync
   is already present/stable and never enters measurement.**
5. MHal_XC_InputSrcToPCMonitorSrc @ 0x1b04cc — src mapping (verify src25
   mapping — HDMI3_RE.md notes mention 25->DVI1(81), 26->DVI3(83) in one
   board mux table; but empirically the kernel detection uses DVI3-zone
   registers (0x2e3360, acks 0x2e33dc) so hdmi3=DVI3 seems confirmed).

### Port mapping RESOLVED definitively (jump table disassembly)

_Hal_tmds_GetClockStableFlag: port-80 = index; DVI0->0x1cfc, DVI1->0x1d08,
DVI2->0x1d14, DVI3->**0x1d20**. Bit14 inverted (eor 0x4000). hdmi3=port83
reads 0x1d20 — injected correctly (0x8027, bit14 clear = stable).

### Hal_DVI_ChannelPhaseStatus / HF_adjust (subagent suspect)

Hal_DVI_HF_adjust @ 0x175290, Hal_DVI_ChannelPhaseStatus @ 0x1751f8 —
reads 0x2e2004/0x2e200c region (channel phase). MDrv_DVI_HF_adjust_internal
@ 0xc8214 has printks ("channel status !!!"). Run per-iteration in the
PCMonitor exe loop BEFORE measurement — if phase never done, measurement
never starts. NOT yet verified whether this gates in practice.

### Real-TV DVI3 zone oracle captured: /tmp/dvi3zone.txt

88 nonzero registers 0x2e3000-0x2e3800 from the working TV. 18 were missing
from injection — appended to /tmp/ch-vi-inject runtime (NOT yet persisted —
merge /tmp/inj-dvi3zone.txt into inj-msr9.txt next session, but beware
dynamic regs: 0x2e3308/0c/10 look like live counters FFFF/FFFE/FFFD).
Result: no change — scaler measurement still never fires.

### Established this session (subagents)

- Detection needs NO cpu interrupt (HDCP-only irq) — hypothesis eliminated
- Packet reception is ORTHOGONAL to timing verdict — dynamics not needed
  EXCEPT AVI byte5 pixel-repetition read in PCMonitor flow (item 3 above)
- Middleware polls MApi_XC_PCMonitor (ioctl 438) every 30ms — verified
  present in emulation because the 0x205c40 read appears in the vilog
- hdmi stable count needed: only 4 consecutive (customer ini)

### NEXT SESSION — exact plan

1. Disassemble MDrv_XC_PCMonitor_SyncLoss (0x10be7c, 0xc4 bytes) fully:
   which state byte decides, and trace WHO WRITES it (xref the +0x55f/+0x5af
   struct offsets — probably the hdmi rx stable polling or the mux/source
   setup). That is the exact gate keeping measurement off.
2. Alternatively read apiXC_PCMonitor.c SyncLoss logic in the M7621 source
   — the struct fields have names there (pXCResourcePrivate etc).
3. Check AVI packet injection: the pixel-rep check reads avi infoframe
   byte5 — if the hdmi rx packet path returns garbage/missing, the FSM
   may loop in the pixel-rep detect. The packet content registers are in
   the hdmi rx packet RAM — never injected (subagent 1 has the addresses:
   0x1730xx M7621 — monaco equivalents TBD).

## Session 2026-12-25 (part 8) — SMOKING GUN: PCMonitor is NOT being polled

0x205c40 (the FIRST read of every MApi_XC_PCMonitor_U2 call) appears exactly
ONCE in the entire boot34 vi-log (line 50351 of 315782). If the middleware
polled every 30ms like on the real TV there would be thousands. **The
middleware HDMI Monitor Task is not running its poll loop in emulation.**

Therefore the entire missing-measurement mystery is upstream: the monitor
thread either never starts polling, or blocks before the loop, or skips
cmd 438 because an earlier ioctl in its sequence reports no-cable.

### Hypotheses for why the monitor doesn't poll (ordered)

1. **5V/cable detection via GPIO**: the middleware may gate hdmi monitoring
   on the per-port 5V GPIO state (Hal_HDMI_Set5VDetectGPIOSelect exists —
   GPIO pins not RIU). In emulation GPIO reads are zero — no cable — the
   monitor idles. CHECK: which GPIOs, how the middleware reads them
   (/dev/gpio? utopia?), force them in QEMU.
2. **The monitor thread blocks in an early ioctl** (cmd 454 precedes 438
   in the real-TV sequence — unidentified). If it is a wait-event ioctl
   (vsync/interrupt-driven) it never returns in emulation.
3. **Kernel hotplug event missing**: the kernel never signals hdmi plug
   to userspace — middleware waits for plug before monitoring.

### Key facts for next session

- The repeating vilog loop (0x2e3604, 0x1dxx clock regs, 0x2e10f0) is the
  KERNEL hdmi rx 10ms polling task — it is healthy and passes all gates.
- The middleware DOES perform ioctls at input-switch time (the one 0x205c40
  read + the input switch sequence) — then goes silent.
- Real-TV reference: analysis/video_display/trace_full_switch.txt has the
  exact 30ms ioctl loop: 454, 438, 800, 48, 43, 43, 25, 98, 33, 489, 8,
  460, 36, 42, 44, 40x5, 94, 52, 53, 41, 37, 37, 8, 103, 105, 148
- FIRST DIAGNOSTIC: identify cmd 454 in the utopia ioctl table (utpa2k.ko
  ioctl dispatch — find the cmd table) — it is the gatekeeper before 438.
- Also: check whether the middleware monitor task even exists as a thread
  in the emulated guest: ps -T on the tvos process, look for
  "HDMI Monitor Ta" thread name — if missing, it crashed or never started.

## Session 2025-12-25 (late) — BREAKTHROUGH: the middleware DOES poll; earlier "no polling" was a measurement artifact

### The monitor thread is alive and polling at 30ms
strace (static ARM strace 4.10, deployed to /home/chiq/strace in the guest —
rebuilt from strace-4.10 with arm-linux-gnueabihf-gcc -static; 6.x cross-build
is broken by mpers header generation) attached to the "HDMI Monitor Ta" thread
(TID varies per boot; find via /proc/<tvos-pid>/task/*/comm) shows:
- ~100 ioctl(16=/proc/utopia, _IOC(RW,0x55,0x03,0x08)) per second, in groups
  of THREE per ~30ms iteration (three rotating payload addresses,
  probably three different utopia commands)
- unfiltered captures are misleading: the ioctls dominate so heavily that
  the rare nanosleep/clock_gettime lines are all that appeared in short
  truncated captures — always use -e trace filters and count lines, never
  eyeball head of file.
- CONCLUSION: the premise "the middleware never calls PCMonitor" is FALSE
  for boot36. The middleware actively polls utopia at the same 30ms cadence
  as the real TV. The question is now what those three utopia commands are
  and what their kernel-side register effects decide.

### Hot registers in vi-log during active monitoring (boot36)
- 0x20fd90 (3593 hits), 0x200000, 0x201454, 0x2021b2, 0x2015bd, 0x207eb0
- per-port DVI status poll, stride 0x600 over the four ports:
  0x2e21dc (DVI0), 0x2e27dc (DVI1), 0x2e2ddc (DVI2), 0x2e33dc (DVI3)
  ~1100 reads each in the tail of the log.
- ORACLE real-TV-with-signal: 0x2e33dc = 0x8000; our injection forces 0x0001
  there (msr 2e33dc 1 — origin of this entry unclear, verify!) while the
  unplugged DVI2 port naturally reads 0x8000 in the guest. Bit15 semantics
  unknown; the mismatch injected-value vs oracle-value is suspicious and
  must be re-examined — possibly the 0x0001 injection is actively wrong.

### Inject file mechanics (correcting a long-standing operational error)
QEMU UNLINKS /tmp/ch-vi-inject after reading it (one-shot command channel).
msr/raw entries persist in QEMU memory for the whole boot once loaded.
Writing a plug/unplug-only file does NOT erase msr entries — the "entries
erased" incident in an earlier session was a misdiagnosis. Correct workflow:
full msr file once at boot; plug/unplug one-liners anytime after.

### Tooling now available
- /home/chiq/strace static ARM binary works in the guest (ptrace of the
  emulated tvos is safe — the no-ptrace rule is real-TV-only).
- Thread states visible via /proc/1329/task (or current tvos pid):
  "HDMI Monitor Ta" exists, 74 threads in tvos.
- busybox `timeout` syntax differs: no -s flag support observed —
  use background+sleep+kill pattern instead.

### Open questions for next session (in priority order)
1. Decode the three utopia commands in the monitor loop: read tvos memory
   at the payload addresses (0xb4b108a0/0868/0850 in boot36 — they rotate;
   re-find per boot) via /proc/pid/mem or qemu gdbstub, first u32 is
   probably the utopia cmd id (88=SourceMonitor? 438? 440? 454?).
2. Reconcile 0x2e*dc bit15 oracle-vs-injection mismatch.
3. Diff remaining hot registers (0x20fd90 etc.) against the real TV.
4. NOW that polling is proven active, the failure is downstream inside the
   kernel-side verdict logic again — resume register-level analysis of what
   the poll reads vs oracle values.

### Utopia ioctl payload decode (boot37)
- fd 16 = /proc/utopia, ioctl = _IOWR(0x55,3,8) = UTOPIA_IOCTL_IoctlMODULE
- payload struct = { u32 cmd, void* pArg } (utopia.c: sIOCTLArg.u32Cmd/pArg)
- HDMI Monitor thread: 3 ioctls per ~30ms iteration, stable payload addresses
  in thread stack (boot37: 0xb67f9850/0868/08a0). At-rest memory contents:
  - 0x...850: cmd candidate 0x320 (800), pArg 0xb67f9860
  - 0x...868: cmd candidate 1, pArg implausible — possibly mid-reuse
  - 0x...8a0: first u32 0x01c9c380 — doesn't look like a cmd; struct reuse
    or post-ioctl overwrite makes at-rest reading unreliable for this slot
- method note: /proc/pid/mem readable as root in guest via memread tool
  (/tmp/memread.c, static arm, 20 lines). Guest rootfs is NOT persistent
  across boots: strace/memread must be re-pushed each boot.

### Hot-register diff guest vs real TV (same instant-ish, hdmi3)
reg            guest     realTV    note
2e*dc ports0-2 0x8000    0x0000    bit15 set in guest on unpopulated ports
2e33dc (dvi3)  0x0001    0/0x0001  matches-ish; fluctuates on real TV too
2e3360         0xFC40    0xFC03    REAL TV HAS BIT6 CLEAR — questions the
                                   de-stable bit6 decode, or TV had no signal
                                   at sample time. bits 0-1 set on real TV.
2e10f0         0x0630    0x04E0    clock count 1584 (injected) vs 1248 (real)
2e3604         0x0021    0x0021    matches
201454         0x0000    0xFFFF    diverges
WARNING: real-TV sample conditions uncontrolled (unknown if signal was
actually fed at sample time). Before next comparison, confirm the TV is
verifiably locked to a signal (ideally compare against a known-good capture
procedure: plug confirmed source, wait for stable picture, then sample).

## Session 2025-12-26 — the monitor loop fully decoded (tools + symbols breakthrough)

### THE THREE MONITOR COMMANDS (ground truth, captured at syscall entry)
Custom ptrace tracer `utrace` (/tmp/utrace.c, static arm) catches the exact
payload at ioctl entry — no more racy at-rest memory reads. The HDMI Monitor
thread loop, every ~30ms, forever:
1. cmd **454** — HDMI-module ioctl (kernel-internal user found in
   MDrv_HDMI_Func_Caps region); exact role TBD
2. cmd **438** = MApi_XC_PCMonitor — the main timing-detect call, CONFIRMED
   being issued at 30ms (the "monitor never polls" theory is dead for good)
3. cmd **800** — unidentified, same unified XC numbering
Payload format: {u32 cmd, void* pArg} — args structs at pArg (unread so far).

### PCMonitor kernel flow (utpa2k.ko, full annotated disassembly cached at
### /tmp/utpa-dis.txt — 54MB, objdump -dr, symbols+relocations)
MApi_XC_PCMonitor_U2 @ file 0xb8974:
- FSS enabled && window==2 → OFFLINE measurement path (b9400):
  MDrv_XC_PCMonitor_Offline @ 0xb86f0 — for HDMI the measurement is
  HDMI-rx/DE-based, NOT scaler-measurement-based. This explains why
  0x260678/260680 read ZERO even on the REAL LOCKED TV — the scaler
  measurement registers are simply not part of the HDMI verdict path.
  ALL scaler-measurement injection (260678/260680/2606ec/2606f0) is probably
  irrelevant for HDMI — candidate for removal from inj-msr9.txt.
- main path gates in order: IsFSSEnabled → PCMonitor_GetStatus (cached) →
  MDrv_SC_Check_IP_Gen_Timing (0x205c40 bit0, nonzero = early return at
  b8e98) → source-match check → Restart (re-arm) on mismatch → measurement
  at most every ~29ms (MsOS_GetSystemTime delta gate).
- MDrv_HDMI_avi_infoframe_info + MDrv_XC_GetHdmiSyncMode appear in the flow —
  HDMI-mode detection matters downstream.

### THE MIDDLEWARE ITSELF HAS SYMBOLS
libmsrv_common.so (in guest /mslib, host copy /tmp/tvroot-x/mslib/):
- `_ZN16MSrv_HDMI_Player17monitorThreadFuncEPv` — thread trampoline
- **`_ZN16MSrv_HDMI_Player10PlayerMainEv` — THE monitor loop state machine**,
  full C++ logic with vtable calls and filter_log narration strings.
  Object state bytes: [r4+#0x88], [r4+#0xc4], [r4+#0xcc]; handler object at
  [r4+#0x8c] with vtable entries +20/+24/+28 called each loop.
- annotated disassembly cached at /tmp/msrv-dis.txt (objdump -dr, 10MB)
- strings narrate everything: "HDMI Monitor Task", PlayerMain, etc.
NEXT: reverse PlayerMain methodically — what the vtable+20/24/28 calls are,
what the cmp r5,#1 branch means (r5 = signal status candidate), and where
EV_SIGNAL_STABLE/UNSTABLE get emitted.

### Tooling (all static ARM binaries in /tmp, RE-PUSH EACH BOOT — rootfs
### is non-persistent)
- /tmp/strace-4.10/strace — works in guest
- /tmp/memread.c — dump /proc/pid/mem (raw binary to stdout)
- /tmp/utrace.c — ptrace ioctl-payload tracer (utopia magic 0x55 filter)
- /tmp/ucap.sh + /tmp/cmdprobe.sh — guest-side automation
WARNING: ptrace attach is INVASIVE — boot38's TVService wedged after utrace
detach (probably). Treat traced boots as disposable; capture fast and early.

### Controlled oracle (TV locked on hdmi3, signal present, user-confirmed)
1f2e33dc=0x0001  1f2e1300=0xFF00  1f2e3360=0xFC03(BIT6 CLEAR!)  1f2e3604=0x0021
1f2e10f0=0x04E0(1248)  1f205c40=0  260678/260680/2606ec=0 (!!)  201454=0xFFFF
2e21dc/2e27dc/2e2ddc=0x0000 (unpopulated; guest reads 0x8000 — divergence)
1f1d20/1f1c10=0xBEEF — those low offsets are NOT RIU-main on the real chip
(probably PM domain at a different physical base — devmem 0x1f00xxxx is the
wrong base for them; oracle capture impossible via that path).
### Open high-value questions (ordered)
1. What are cmds 454 and 800? (XC unified numbering; not in the M7621 SDK
   enum which maxes at 293 — monaco is much newer. Approach: find the XC
   cmd dispatch table in utpa2k.ko — probably {cmd,fp} pairs not a cmp
   switch, or the middleware wrappers in libmsrv with symbols)
2. PlayerMain reverse: the vtable+20/24/28 methods on [r4+0x8c] — almost
   certainly IsSyncStable-type queries; the branch structure decides events
3. The offline HDMI measurement: which rx registers must satisfy what —
   MDrv_XC_PCMonitor_Offline @ 0xb86f0 + the hot 0x2e*dc per-port regs
4. Why do unpopulated ports read 0x8000 in guest vs 0x0000 on real TV —
   backing-store init or firmware write difference?
5. clock count 2e10f0: real=1248 vs injected 1584 — depends on source
   format; check what the firmware validates

### CMD IDENTIFICATION — SOLVED (from libapiXC.so userspace wrappers with
### exported symbols; annotated disassembly cached at /tmp/apixc-dis.txt)
- cmd **438** = `MApi_XC_PCMonitor` — wrapper at 421e0d50 loads 438 into r1
  (also MApi_XC_PCMonitor_EX variant). CONFIRMED.
- cmd **800** = `MDrv_HDMI_Ctrl` — generic HDMI control multiplexer:
  ctrl-id is the FIRST u32 of the args struct (r0 of the wrapper packed at
  sp[0]), sub-ids < 0x500 go through utopia cmd 800; the actual operation
  the monitor polls is determined by that ctrl-id — READ IT LIVE next boot
  (pArg for cmd800 in the monitor loop → first u32 = ctrl id).
- cmd **454** = HDMI-module function (only users: MDrv_HDMI_Func_Caps and
  MDrv_HDMI_EX_Func_Caps load 454) — in the monitor loop its ctrl/args must
  also be read live; likely a polling-status query.
- NOTE: `mov r1, #800` uses ARM rotated-immediate (not movw) — grep for
  `mov\s+r1, #N` forms too when hunting cmd constants.

### Methodology gold (proven this session)
- static ARM binaries build in seconds with arm-linux-gnueabihf-gcc -static:
  memread.c (20 lines), utrace.c (~90 lines ptrace tracer) — the payloads
  AT SYSCALL ENTRY are reliable, at-rest memory is not.
- the userspace libs have EXPORTED SYMBOLS — libapiXC.so has 3319 .text
  symbols; libmsrv_common.so has the full MSrv_HDMI_Player C++ class.
  No need to reverse blind: objdump -dr and read the names.
- disassembly caches (regenerate if lost):
  /tmp/utpa-dis.txt — utpa2k.ko (kernel utopia), 54MB
  /tmp/msrv-dis.txt — libmsrv_common.so (middleware), 10MB
  /tmp/apixc-dis.txt — libapiXC.so (userspace XC api), 11MB
  regeneration: arm-linux-gnueabihf-objdump -dr --no-show-raw-insn

## Session: monitor ioctl args captured at entry + offline/cable-detect chain decoded (boot39/40)

### BREAKTHROUGH: ioctl args captured at syscall entry (utrace2, boot40)

utrace2 (ptrace, dumps 16 bytes of args memory at exact ioctl entry) single-pass capture,
TID of "HDMI Monitor Ta" = 1482, tvos pid 1351. Three commands per ~30ms iteration:

- **cmd 438 = MApi_XC_PCMonitor**: args `{00000019, 0, 0, 00216d40}` — first u32 = 0x19 = 25 = INPUT
  SOURCE HDMI3 CONFIRMED. Second u32 = **window = 0** (NOT 2!) — the PCMonitor runs the MAIN path,
  not the offline-window path. Must reconcile with zero scaler reads: even in main path, HDMI
  measurement may be rx-DE-based, or measurement never reached due to earlier gate.
- **cmd 800 = MDrv_HDMI_Ctrl**: args `{00000000, ptr, 00000001, ...}` — **ctrl-id = 0**, sub-structure
  pointer, flag 1. ctrl-0 is a per-port status query (decode in mhal_hdmi.c MDrv_HDMI_Ctrl switch).
- **cmd 454**: args `{43160000, 00216d40, 4313bc8c, <varies>}` — first three constant, 4th uninitialized
  scratch. Constants look like pointers/floats — role still unknown, called less frequently.

### ptrace lethality confirmed — HeartBeatMonitor watchdog

tvos dies after REPEATED ptrace attach/detach cycles (boot38/39 both wedged with
"Waiting for service mstar.TVService" after 2 utrace passes; ONE pass survived in boot39 —
memreads after first utrace still worked). tvos has a "HeartBeatMonito" watchdog thread that
kills the process when a ptraced thread stalls too long. PROTOCOL: exactly ONE utrace2 pass
per boot, capture everything in 3 seconds, never re-attach. tvos vanishes entirely from ps
when dead (not just frozen).

### Per-port register map decoded (SDK mhal_hdmi.c)

- Port stride in DVI/HDCP register files: `dwBKOffset = 0x300 * portIdx` WORDS = 0x600 bytes —
  matches observed hot regs 0x2e21dc/27dc/2ddc/33dc (ports 0-3, same register offset 0xdc).
- COMBO_PHY register files use a DIFFERENT stride: 0x200 words per port (BK 0x170200/0400/0600/0800).
- The 0x2e*dc hot registers are read ~1100x each per boot at 30ms cadence — the footprint of the
  monitor's HDMI status polling (probably via MDrv_HDMI_Ctrl ctrl-0 or cmd 454).

### Cable-detect chain decoded (mhal_offline.c — full file mapped)

`Hal_XC_GetOffLineDetection` dispatches per input type. For DVI3:
`Hal_XC_GetOffLineOfDVI3` reads **REG_PM_SLEEP_48_L bits 15:14** — returns 1 (cable present) when
NOT both set. PM_SLEEP bank = 0x0E00 → byte address bank*0x200 = 0x1C0000; REG_PM_SLEEP_48_L =
base+0x90 → **byte 0x1C0090** (bits 15:14 in high byte 0x1C0091). Analog path uses offline H/V
cnts (0x3fff/0x7ff = no signal).
**CRITICAL OBSERVATION: ZERO traffic at 0x1c00xx in vilog40** — either the PM domain is accessed
via a different bus in monaco, or byte-address conversion wrong, or cable-detect short-circuited
by config. UNVERIFIED — top candidate for next session: where does the firmware read the HDMI
5V/cable status in emulation?

### mhal_offline.c function map (M7621, 614 lines)

Hal_XC_GetOffLineOfH/V (analog hcnt/vcnt), GetOffLineOfDVI0-3 (PM_SLEEP 3F/42/45/48 bits 15:14),
GetOffLineOfStorage (UHC usb), Hal_XC_OffLineInit/Exit, Hal_XC_GetOffLineDetection dispatcher.

### Boot40 state

Monitor thread confirmed active, PCMonitor called with src=25 continuously, injection fully loaded.
Verdict still unstable. vilog40 hot regs: 0x20b319 (1749), 0x2e*dc family (1100 each), 0x205720/20571d
(902 each, byte-paired reads of one 16-bit reg), 0x20fd90, 0x2e3604 (208 — the DE-stable reg).

### Next session priorities (ordered)

1. Decode MDrv_HDMI_Ctrl ctrl-id 0 in mhal_hdmi.c — which registers/bits it reads per port; check
   those bits in guest vs oracle (the 0x2e*dc family). THIS is likely the real verdict input.
2. Resolve the window=0 vs offline-path question: read monaco MApi_XC_PCMonitor_U2 flow for
   window==0 + HDMI input — find where measurement values actually come from.
3. The PM cable-detect mystery: trace how stock firmware reads hdmi 5V in emulation (0x1c00xx
   absent from vi-log — find the real access path).
4. cmd 454 role (args constants 43160000/00216d40 — possibly float/pointer constants).

### BREAKTHROUGH: the kernel HDMI polling loop fully decoded (Hal_HDMI_StablePolling)

mhal_hdmi.c:6608 — `Hal_HDMI_StablePolling` iterates ALL FOUR DVI ports every call (explains
the 0x2e*dc 30ms polling of all ports with stride 0x600). Per port, in order:

1. `_Hal_tmds_PowerControlHandler(port, pollingInfo)` — power state machine (when not IRQ mode)
2. `_Hal_tmds_PowerSavingProc` — power saving
3. **GATE: `_Hal_tmds_GetClockStableFlag(port)`** — if TRUE → `_Hal_tmds_CheckHDMI20Status(port, info)`
   which is where `bTimingStableFlag` gets SET. If clock unstable → bTimingStableFlag CLEARED.
4. `_Hal_tmds_AutoEQFunctionProc(port, info)` — the AutoEQ machine (already passing in emulation)

Per-port state struct: `stHDMIPollingInfo[port]` with fields bTimingStableFlag, bHDMIModeFlag,
bYUV420Flag, bNoInputFlag, ucSourceVersion, ucHDCPState, bIsRepeater (HDMI_RX_RESOURCE_PRIVATE
in mdrv_hdmi.c). THE VERDICT BIT IS `bTimingStableFlag` — everything downstream reads it.

NEXT SESSION — the precise final targets, in order:
1. `_Hal_tmds_CheckHDMI20Status` in mhal_hdmi.c — where bTimingStableFlag is set; which registers
   and criteria. THESE become the injection targets. This is the last kernel gate.
2. `_Hal_tmds_PowerControlHandler` — verify power state machine reaches active state in emulation
   (if port stays powered-down, nothing else runs — candidate for silent failure!)
3. How PCMonitor (xc side) consumes bTimingStableFlag — the xc/hdmi interface glue.
Anchors: mhal_hdmi.c lines 6608 (loop), grep anchors in /tmp/anchors.txt.

### FINAL VERDICT MECHANISM decoded (_Hal_tmds_CheckHDMI20Status, mhal_hdmi.c)

HDMI 1.4 path (the one that matters for 1080p):
1. `usClockCount = _Hal_tmds_GetClockRatePort(port)` — read EVERY poll
2. **If clock count CHANGES by more than ±2 between polls → bTimingStableFlag = FALSE** —
   the clock count register must return a STABLE value across reads! Oracle: 0x2e10f0=0x04E0.
   INJECTION REQUIREMENT: clock count registers must be static (no wobble!) or the verdict
   self-clears forever. Check current injection doesn't wobble these.
3. If bTimingStableFlag clear: EQ bandwidth setting, AutoEQ trigger if usClockCount > 140
   (0x04E0 = 1248 >> probably scaled; threshold compare on raw count), then bTimingStableFlag = TRUE.
4. HDMI 2.0 path: scramble status checking instead.
5. `_Hal_tmds_GetDEStableFlag(port, 1)` read at entry — used in tail of function (truncated,
   finish reading next session — lines after the AutoEQ trigger block, ~4564 more lines in file).

THE REMAINING CHAIN (next session): who reads bTimingStableFlag on the xc side — grep mdrv_hdmi.c/
mapi_xc for bTimingStableFlag consumers; confirm PCMonitor offline measurement uses it. Then verify
clock count registers in the guest read stable values matching oracle 0x04E0.

## BREAKTHROUGH: complete middleware verdict chain decoded end-to-end (boot40 session)

### The full chain, every layer identified

```
MSrv_Player::noSignalCheck_Handler (libmsrv_common.so 0x44b14b70)
  └─ vtable+0x34 → MSrv_HDMI_Player::IsSignalStable (0x44af1328)
       reads byte[this+0x8a] — must be 1; byte[this+0x3c] must be nonzero;
       byte[this+0xcc]==1 enables extra EDID-version vs source-version compare
       (GetHdmiEdidVersionBySource vs mapi_hdmi_video::GetHdmiSourceVersion — must match)
  byte[0x8a] written by MSrv_HDMI_Player::PlayerMain at 0x44af2728:
       r0 = vtable+0xb8(this, vtable+20(mapi_obj_at_[r4+0x8c])())
       — mapi object method +20 is the sync query → MApi_XC_PCMonitor ioctl 438
kernel: MApi_XC_PCMonitor_U2 (apiXC_PCMonitor.c:1286)
  gates: MDrv_SC_Check_IP_Gen_Timing (205c40 bit0 — passes, reads 0)
         bInputTimingChange / PC_POLLING_COUNTER debounce
  → MDrv_XC_PCMonitor_SyncLoss (reads cached u8SyncStatus XC_MD_SYNC_LOSS bit)
  → _MApi_XC_PCMonitor_DetectSync → MDrv_XC_GetSyncStatus (mvideo.c:2791)
  → MDrv_XC_ip_get_sync_status(hdmi port) ← THE VERDICT COMPUTE, monaco utpa2k.ko 0x1032d4-ish
```

### Decoded IsSignalStable logic (0x44af1328, exact)

- byte[0x3c]==0 → return 0 (unstable)
- byte[0x8a]!=1 → return that byte (caller treats !=1 as unstable)
- byte[0xcc]!=1 → return 1 STABLE (skips version check!)
- else compare GetHdmiEdidVersionBySource(src) vs GetHdmiSourceVersion(src):
  equal → return 1 STABLE; mismatch → log + return 0
- dword[0xb8]∈{3,4} → forced mismatch path (logs, returns 0) — meaning unclear, probably DVI/HDMI mode states

### Verified this session: ALL measurement registers read correct locked-oracle values in guest

0x2e366c=0x0FFF, 0x2e3604=0x21, 0x2e10c8=0xDDDD, 0x2e365c/305c=0x2450, 0x2e37a0/31a0=0x8082,
sync-detect 0x260544=0xFA etc — all correct. Clock count 0x2e10f0=0x630 stable across 2290 reads.
CONCLUSION: measurement-value injection is COMPLETE. The failure is in the verdict computation
reading some NOT-yet-injected register, or a status bit computed from registers not in our set.

### Log evidence in boot40

`Detect >>>>>>>>>>>>>>>> Signal unLocked!!!` then `PostEvent_SignalUnlock(25, 0)` — emitted from
MSrv_Player.cpp logic (strings at rodata 0x14e994/0x14e9c0). The detection RUNS and concludes
unlocked — the IsSignalStable byte[0x8a] never becomes 1, i.e. the mapi vtable+20 query
(PCMonitor result) never reaches STABLE state.

### The one remaining question

MDrv_XC_ip_get_sync_status HDMI branch: which exact bit/register fails. Since measurement values
are all correct, suspects: (a) a status bit we don't inject in the 0x2605xx-0x2607xx window,
(b) the HDMI rx sync-present path — verify what monaco actually reads (utpa2k.ko 0x1032d4+)
vs the M7621 reference. NEXT SESSION: diff the exact registers read inside
MDrv_XC_ip_get_sync_status in monaco disassembly against injection coverage — the vi-log already
shows which ones the firmware reads (0x205720/20571d byte-pair 902x = NEW SUSPECT, unidentified).

## Session: verdict chain completed + EDID version negotiation suspect identified (boot41)

### Oracle dynamics captured (locked TV, two snapshots 4s apart)

OSCILLATING registers (live measurement): 0x2e3340/44/48 (values change every sample:
9304→F104→F904 etc). STATIC on locked TV: 0x2e33dc=0x0001 (bit15 CLEAR — the earlier
"oscillates 0x8000<->0x8001" note was WRONG/transient), 0x2e3604=0x21, 0x2e366c=0x0FFF,
0x2e3360=0xFC03, 0x2e10f0=0x04E0, 0x2e3054=0x7F30, 0x2e3058=0x7674, 0x2e3660=0x80,
0x2e3664=0x800, 0x2e3668=0x3, 0x205720=0x6.
**0x2e10f0 oracle = 0x04E0 but we injected 0x630 — FIXED in inj-msr10.**

### Monaco verdict compute fully decoded (utpa2k.ko)

MDrv_XC_ip_get_sync_status (0x1051e8): sync-detect bits 0/1/3 from Hal_SC_ip_get_sync_detect_status
(= HIGH BYTE of 0x260678 for non-main windows; main window goes through MHal_XC_FSS_BankTransfer —
bank-translated canonical 0x13xxxx read!), hperiod invalid (0x3fff or <=9) → bit2, vtotal invalid
(0x1fff or <=199 = 0xc7) → bit3, MDrv_HDMI_dvi_clock_detect nonzero → bits 2+3 forced.
XC_MD bits: bit0/1 = vsync/hsync polarity (harmless), bit2/3 = HSYNC/VSYNC LOSS — either set →
sync loss. vtotal reg = 0x26067c (NOT injected before — but reads 0 on real locked TV too, and
real TV locks — so for HDMI the scaler-measurement path must be irrelevant/bypassed).
CRITICAL: real locked TV reads 0x260678/67c/680 = 0x0000 consistently (8 samples) — scaler
measurement genuinely INACTIVE for HDMI on real hardware. Verdict cannot depend on it.

### Injection corrected to exact oracle (inj-msr10.txt)

11 mismatches fixed: 2e3360 FC40→FC03 (bit6 was NEVER set on locked TV — M7621 DE-stable-bit6
decode does not match monaco reality), 2e3660/64/68, 2e305c/2e365c 2450→2440, timing regs.
boot41 with corrected injection: still unLocked — static values are not the (only) issue.

### MAJOR: middleware object chain fully resolved

PlayerMain verdict query object at [this+0x8c] = mapi_interface_TV::Get_mapi_signalprocess(src)
— the signalprocess interface, vtable+20/+24/+28 called per loop iteration.

### PRIME SUSPECT: DetectHDMISourceVersion EDID-negotiation state machine

MSrv_HDMI_Player::DetectHDMISourceVersion (0x44af19c0) drives dword[this+0xb8] through states
0/1/2/3/4/5 — the HDMI EDID auto-switching negotiation (1.4 vs 2.0). In IsSignalStable,
[0xb8]∈{3,4} → ALWAYS return 0 (by design during renegotiation). State transitions:
- byte[0x8a]!=0 → state 2; version compare equal → 0; mismatch → doEDIDSwitching(1) → state 4
- timeout path → state 5; plug status via mapi_specificprocess_hdmi::getPlugInOutStatus
If the kernel never reports a usable HDMI source version (ucSourceVersion stuck NOT_SURE
because scramble/HDMI2.0 detection bits aren't emulated) OR the EDID in emulation doesn't
match what the rx detects, the negotiation loops forever in states 3/4/5 and IsSignalStable
can NEVER return stable — INDEPENDENT of all register-level measurement correctness.
NEXT SESSION: (1) find who writes ucSourceVersion in kernel polling (besides NOT_SURE reset),
(2) determine what GetHdmiEdidVersionBySource reads in emulation (EDID content — qemu has NO
edid model in ch_m7322.c!), (3) read the PlayerMain calls to DetectHDMISourceVersion and the
doEDIDSwitching semantics — possibly the verdict can pass if EDID version == detected version
consistently. Also unresolved hot regs: 0x20b319 (1749 reads/boot), 0x20fd90.

## Session: kernel narration achieved — power oscillation artifact identified (boot42)

### Methodological breakthrough: kernel TMDS debug narration

`echo '8 4 1 8' > /proc/sys/kernel/printk` in the guest enables the MHAL_HDMIRX_MSG_INFO
messages on serial — the kernel HDMI state machine narrates itself ("** TMDS clock stable
power on port 3" etc). All message strings confirmed present in utpa2k.ko. NO ptrace needed —
the boot survives. This is now the primary observability channel.

### Key facts established

1. **Source version resolves: "TMDS source type HDMI 1.4 port 3" prints** — the kernel version
   detection works in emulation; ucSourceVersion=HDMI14 is set.
2. **Clock power-on only happens after a physical plug TRANSITION** — at boot with hdmi3
   pre-plugged there is no edge, the valid latch never fires, the rx port never powers on.
   (QEMU sets clkvalid_mask only on plug/unplug transitions — correct hardware semantics,
   but it means boot-time detection of an always-connected source needs the unplug/plug cycle.
   NOTE: real hardware behaves the same way — TV booted with source already connected relies
   on the same edge... hmm — actually real TV handles boot-with-source fine, so maybe the
   clock-valid latch in real hardware also asserts at power-up of the rx. INVESTIGATE.)
3. **OSCILLATION ARTIFACT**: after each power-on, "clock unstable power down" fires ~1s later,
   then power-on again — a perpetual ~1s power cycle. Real TV dmesg shows ZERO TMDS messages
   at steady state — no oscillation on real hardware. The oscillation resets
   ucSourceVersion=NOT_SURE and bTimingStableFlag=FALSE on EVERY cycle — the PCMonitor
   stability counter (needs 120 consecutive stable polls) can never complete. **This
   oscillation is the prime verdict killer.**
4. Monaco clock-valid latch confirmed at 0x1c10 bit4 (DVI3), clear via write bit to 0x1c08 —
   matches QEMU model addresses. In steady state the latch reads 0 in BOTH guest and oracle.
5. **vi-log is blind to the PM region (0x1c00xx)** — aperture coverage gap, "zero traffic"
   observations in earlier sessions were artifacts. The firmware DOES access PM constantly.
6. QEMU clock table (ch_m7322.c:3059-3062): DVI3 clock count at **0x2e18f0** NOT 0x2e10f0
   (that's DVI1/hdmi2!). Injection may target the wrong port's clock count.
7. QEMU dynamic model writes de_stable bit6 (0x40) when plugged — conflicts with msr FC03
   override; the interplay needs review.

### The remaining unknown: why the latch re-fires ~1s after power-on

Candidates: (a) the firmware's read-modify-write clear at 0x1c08 doesn't clear bit4 in QEMU
(the hook maths `value << ((offset-0x1c08)*8)` — verify 16-bit write semantics), (b) the
re-arm write (to ~0x1c0a?) in QEMU has side effects, (c) the phy power-cycle in the power-on
path retriggers detection in real hardware and the emulator incorrectly mimics it somehow,
(d) the latch edge logic in the inject poll re-fires. NEXT SESSION: add temporary QEMU
logging of every 0x1c08/0x1c0a/0x1c10 access (widen vi-log aperture to PM region!) — one boot
with full PM visibility will answer everything. ALSO: extend the aperture BEFORE anything
else — flying blind in PM is the root observability problem.

## Session 2026-12-26 — clock-detect process model + display/browser findings

### Clock-valid latch mechanism fully decoded (monaco disassembly)

`_Hal_tmds_GetClockValidFlag(port, bCheckClockStable)` at utpa2k 0x16ce2c:
- port index = port - 0x50; bits: DVI0=bit1, DVI1=bit2, DVI2=bit3, DVI3=bit4
  of the 16-bit latch at aperture 0x1c10. QEMU port bits were correct.
- If latch bit clear: early return 0, NOTHING else written.
- If set: RMW on 0x1c08 (`ldrh`/`orr` portbit/`strh`) = write-to-clear, then
  RMW on 0x1c0c: clears port bit, then sets it only if called with
  bCheckClockStable=FALSE. So 0x1c0c bit SET = unstable-detect context,
  clear = stable-detect. Arming writes happen ONLY when consuming a bit.
- Returns 1 whenever the bit was set regardless of the stable/unstable mode —
  the same physical bit serves both power-up and power-down paths.

`_Hal_tmds_PowerControlHandler` (0x176730): per-port state stride 0x20;
byte[port*32]=powered flag. Powered → check unstable (valid or r8 force) →
power down: PowerDownControl x2, ClearEDRVaildFlag, ResetClockDetect, printk
LC47. Powered-down → check stable → power up: SetHDCPWindowEnd,
Hal_DVI_Software_Reset(0xe0), HDCP encryption check, AutoEQ enable, printk
LC48. Called from Hal_HDMI_StablePolling per port with r2=1 when clock-stable
flag reads stable, r2=r7(stableflag) otherwise.

`_Hal_tmds_ResetClockDetect` (0x16d414): pulses bits 0x1111 in the per-port
clock-detect control register 0x2e08c8 + port*0x400 (DVI3 traffic observed at
0x2e10c8 — the firmware's port->register mapping does NOT follow naive order;
the QEMU port table using 0x2e18xx for hdmi3 is probably wrong).

### QEMU model change (in tree now)

Real hardware clock detection is a PROCESS: after ResetClockDetect the
detector re-runs and completes ~150ms later, re-asserting the latch bit if
the clock is present. This one-shot completion — not continuous re-assert —
lets the power machine recover a powered-down port without oscillating.
Implemented: writes to 0x2e*c8 with bits 0x1111 schedule a one-shot latch
re-completion for plugged ports (150ms virtual); plug/unplug still edge the
latch directly. Trace lines `ch-vi: clkdet wr` / `ch-vi: pm wr` /
`clock detect re-completed` now log the whole PM/clkdet traffic.

### Observed boot44 with the model (evidence, still partial)

- 0x1c08 clear writes accumulate to 0x1e because the firmware RMW READS back
  the last written value from the backing store — 0x1c08 should read-as-zero
  (write-only clear register). Harmless but wrong; fix pending.
- After replug: continuous 2Hz loop consume(0x1c08) -> arm(0x1c0c=0) ->
  reset(0x2e10c8 pulse) -> re-complete. 0x1c0c ALWAYS written 0 — every
  consumption is the power-UP path (bCheckClockStable=TRUE). The 0x2e10c8
  reset writes (476 in a minute) are probably routine clock-measurement
  re-arming in steady state, not power-down recovery — meaning the power
  state may be stably ON and the loop benign. UNVERIFIED: need kernel printk
  or power-state register evidence next session.
- 0x2e14c8/0x2e18c8 never written — confirms register blocks are not in
  naive port order for hdmi3.

### Input/display findings (user-facing)

- **/dev/uinput exists but irserv starts before the uinput module loads**:
  boot log shows `open /dev/uinput: No such device`. irserv never retries —
  keys decoded (keycode visible in /tmp/irserv_key) but never reach the UI.
  Workaround per boot: `killall irserv; (/home/chiq/irserv &)`.
- **SrafBrowser autostarts and composites an opaque black/alpha surface over
  the whole TV UI** — the "black screen when opening the source menu" the
  user saw. Respawned by APPMGR (bigbang). Disabled persistently in the
  emulated eMMC: `[SrafBrowserEngine]` -> `//[DISABLED-SrafBrowserEngine]`
  in /Customer/app.cfg (backup /tmp/app.cfg.bak in guest).
- Guest `reboot` does NOT work in the emulator — machine hangs after
  "Requesting system reboot" (reset mechanism unimplemented). Restart qemu.
- Display garbage (noise bands) during early boot is normal: the scanout
  reads uninitialized framebuffer memory before the firmware sets up planes.
- IR injection: write `0x40bf14` (NEC scancode, SOURCE key = keycode 79) to
  /tmp/ch-ir-inject; file is consumed one-shot. ssh:
  `ssh -i ~/.ssh/tv_chiq_key -p 2222 root@127.0.0.1` (password auth denied).

### NEXT SESSION — durable browser-disable fix (not yet applied)

/Customer is mounted from /dev/shm (volatile copy made at boot) — guest-side
edits NEVER persist, even across warm reboots. The durable fix must be
host-side: locate the customer ext4 partition inside firmware/emmc-stock.img
(offsets are in the manifest used by tools/emmc_image.py), patch app.cfg with
debugfs (comment out [SrafBrowserEngine] as `//[DISABLED-SrafBrowserEngine]`,
rebuilt/tested image variants exist — emmc-autobrowser-test.img shows the
naming pattern; check whether start.sh default should change or the stock
image should be repacked). Runtime whack-a-mole (kill browser) does NOT work:
APPMGR respawns it within seconds, and killing bigbang cascades badly.

### Boot47 oscillation hypothesis (DISPROVED by boots 48-49 below)

Kernel printk evidence (printk 8 4 1 8, no ptrace needed): continuous
"clock unstable power down port 3" / "clock stable power on port 3" loop at
~2-5Hz, WITH AutoEQ progression in between (clock rate correctly detected
148MHz). The power-down is NOT latch-driven: all 768 latch consumptions in
the trace write 0x1c0c=0 (bCheckClockStable=TRUE = power-up path only), so
the power-down path never consumes a bit — it fires via the FORCE parameter
instead. Hal_HDMI_StablePolling calls PowerControlHandler(port, state, 1)
when _Hal_tmds_GetClockStableFlag returns NONZERO, and the handler
power-downs unconditionally when r8!=0 even with no latch edge. Sense
decode: GetClockStableFlag = eor(bit14, 0x4000) ubfx14 — returns 1 (forcing
power-down) when hardware bit14 is CLEAR. QEMU read it as 0 forever ->
forced power-down every poll -> perpetual oscillation. Fix: model bit14 SET
at 0x1d08/14/20/3c for plugged ports (hw status output, firmware writes
must not clear it), cleared when unplugged. NOTE: earlier session note
"bit14 clear reads stable" was WRONG — inverted.

### Browser disable: PATCHED in both eMMC images (durable)

emmc-stock.img + emmc-autobrowser-test.img: all copies of the app.cfg
section header `[SrafBrowserEngine]` overwritten in place with same-length
comment bytes `//[DISABLED]SrafBrs` (5 and 6 copies incl. journal/backup).
Byte backup in /tmp/appcfg-patch-backup.bin (host /tmp, regenerate if lost).
Verified boot47: browser-count 0, real TV UI fully visible.

## M2 HDMI3 lock — 2026-12-26, boots 48-50

### Power and latch: corrected interpretation

The power handler labels in the boot44/47 notes were **reversed**. Verify
the relocations in `utpa2k.ko` with `readelf -rW` and the strings with
`readelf -p .rodata.str1.4`, not by guessing from the helper names:

- `0x1767bc` references `.LC47` at `0x23a80`, **stable power on**.
  This branch writes state byte 0, consumes with `0x1c0c` bit 4 set and
  calls ResetClockDetect. The reset is not another physical edge.
- `0x176824` references `.LC48` at `0x23aa8`, **unstable power down**.
  This branch writes state byte 1 and consumes with bit 4 clear.
- `GetClockStableFlag` at `0x16cf8c` returns 1 for **bit 14 clear**.
  `Hal_DVI_clklose_det` at `0x1752b0` inverts it again. DVI0..3 offsets
  are `0x1cfc`, `0x1d08`, `0x1d14`, `0x1d20`. Apply the live bit on read
  after `msr` overrides. DVI3 clock count is `0x2e10f0` (1584 -> 148 MHz),
  not `0x2e18f0`; `GetClockRatePort` starts at `0x16dc9c`.

Boot48 forced bit 14 set while plugged. Zero power downs alone was a
false positive: repeated power ons, no EQ until unplug, power down on
replug. The 150 ms timer also re-triggered HDMI3 on other ports' resets.
Boot49 removed that timer and corrected the polarity: exactly one latch
consumption on plug, `0x1c08=0x10` (clear strobe reads zero), `0x1c0c=0x10`,
then one `0x2e10c8` reset pulse. Power on at guest 47.166 s, HDMI 1.4,
AutoEQ complete at 50.585 s, no power down. The old loop was **not benign**.

### Main-window measurements and verdict

`MHal_XC_FSS_BankTransfer` (`0x1b0598`, C8 case `0x1b0718`) maps HDMI3 to
bank **0xc8**, outside the old SCMEAS trace range. Aperture offset =
`0x260000 + (0xc8 << 9) + 2 * (reg & 0xff)`. Boot49 probed the FSS
candidate banks: only `0x279078/7c/80` were read. Neither `0x26027c/280`
nor `0x26067c/680` fixed the verdict. Do not confuse `0x260278` with
the HDMI3 sync status.

| Aperture | Value (decimal unless marked) | Meaning |
| --- | ---: | --- |
| `0x279078` | `0x0300` | positive H/V, progressive |
| `0x27907c` | 1125 | total lines |
| `0x279080` | 178 | 12 MHz ticks per line, not 2200 pixels |
| `0x279048/50` | 41 / 1120 | V start/end inclusive |
| `0x27904c/54` | 96 / 1055 | H start/end inclusive, two pixels per unit |

Boot49: sync registers alone gave `PostEvent_SignalLock(25, 0)` but
2200 ticks and empty DE gave 2x1 at 4.8 Hz. With the table above,
`BW Window:0` reports 1920x1080 progressive, `Vfreq=599`, followed by
unmute. This is input detection, not video delivery or audio emulation.

Non-stopping verification: locate the little-endian vptr `0x45ea9da0`
(`MSrv_HDMI_Player_Customer` vtable + 8) in the guest tvos heap using
`tools/memread.c`, not ptrace. Check source `+0x44=25`. Boot49 object
`0xee2368` (address varies): `+0x3c=1`, `+0x8a` changed 0 -> 1,
`+0xb8=0`, `+0xcc=0`. The signalprocess object at `+0x8c` changed its
cached status at `+0x0c` from 0 to 1. No EDID workaround required.
The UART prints `[AT][HDMI] Signal Stable Time`, `Signal Locked!!!` and
`PostEvent_SignalLock(25, 0)`, not a literal `EV_SIGNAL_STABLE` string.
`libplayerimplservice.so` has the `EV_SIGNAL_UNSTABLE` log only.

### Boot50 regression check (built-in model, no msr/raw file)

Start a fresh QEMU with `DISPLAY=:0 bash tools/start.sh --sdl`, select HDMI3
and wait for `PostEvent_SignalUnlock(25, 0)`. Send one command at a time,
waiting for the corresponding UART event before sending the next:

```sh
echo 'hdmi3 plug' > /tmp/ch-vi-inject    # PostEvent_SignalLock(25, 0)
echo 'hdmi3 unplug' > /tmp/ch-vi-inject  # PostEvent_SignalUnlock(25, 0)
echo 'hdmi3 plug' > /tmp/ch-vi-inject    # PostEvent_SignalLock(25, 0)
```

Both locks reported `u16VFreqx10=599`, `u16Vtotal=1125`, `u8SyncStatus=3`
and unmute. The trace showed exactly one `0x1c08=0x10` per transition;
`0x1c0c` followed `0x10 -> 0 -> 0x10`. Evidence: `/tmp/ch-m2-50.log`
and `/tmp/ch-m2-50.trace` on the host. SSH banner timed out on this boot;
the kernel EQ and window checks above are from boot49.
