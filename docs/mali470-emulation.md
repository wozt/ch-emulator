# Mali-470 register-model status

`qemu-overlay/hw/arm/ch_mali.c` is a register-level facade for the Mali-470
(Utgard family) block discovered by the stock MStar kernel driver. It is not
a GPU renderer and does not execute Mali command lists.

## Responsibility boundary

The model implements:

- the physical register windows at `0xfd340000` and the RIU mirror at
  `0x1f340000`;
- GP, three real PP cores, PP/MMU broadcast windows;
- product-ID read values expected by the stock driver;
- reset commands and reset-completion interrupt bits;
- GP/PP interrupt raw status, mask, status and clear registers;
- basic MMU page-directory alignment, paging/stall status commands and reset;
- immediate trivial completion of submitted jobs so the kernel driver can
  initialize and exercise its scheduler paths;
- level-held interrupt aggregation suitable for this TCG machine.

It deliberately does not implement:

- geometry or fragment command-list parsing;
- Mali MMU page-table walking or memory translation;
- tile rendering, shader execution or frame-buffer writes;
- exact timing, bus contention or power management;
- a replacement for the userspace GPU bridge.

Immediate job completion is therefore a documented scheduler facade, not a
claim of rendering correctness.

## Register-window layout

The stock driver uses MStar's nonlinear bank mapping. Broadcast blocks are at
`0x23000`–`0x27100` in this implementation rather than the linear Utgard
addresses often shown in public documentation.

Implemented banks:

| Block | Offset |
| --- | ---: |
| GP control | `0x0000`–`0x0097` |
| L2 control subset | around `0x1000` |
| GP MMU | `0x3000`–`0x3023` |
| PP0 MMU | `0x4000`–`0x4023` |
| PP1 MMU | `0x5000`–`0x5023` |
| PP2 MMU | `0x6000`–`0x6023` |
| PP0 | `0x8000`–`0x90ff` |
| PP1 | `0xa000`–`0xb0ff` |
| PP2 | `0xc000`–`0xd0ff` |
| PP MMU broadcast | `0x25000` |
| PP broadcast | `0x26000` |

Broadcast writes fan out to the three real PP cores. Broadcast reads use PP0
(or its MMU) as representative, matching the usual virtual-core usage in the
Utgard driver when all real cores receive identical broadcast state.

## Interrupt semantics

Interrupts are level-based. This matters because pulse-style raise/lower in a
single QEMU TCG event-loop cycle is not visible reliably to the guest GIC in
this machine. The line is raised while any enabled raw interrupt bit is set
and lowered only after the guest clears the underlying status.

GP sources are aggregated from offset `0x24` masked by `0x2c`. PP sources use
`base+0x1020` masked by `base+0x1028`. MMU sources use `base+0x14` masked by
`base+0x1c`.

Reset-command handling now preserves the interrupt mask. The Utgard kernel
driver arms reset-completion interrupts before issuing reset; zeroing the
mask along with pipeline state would make the completion interrupt impossible
to observe. This behaviour is covered by the model test.

## Job semantics

Writing the PP start bit completes the job immediately by setting
end-of-frame. Writing GP start bits sets the corresponding VS/PLBU completion
bits. This is sufficient for kernel/userspace initialization paths that need
the driver to make progress, but no rendering result exists.

Future hardware-oriented work should introduce an explicit job object model
first: command-list address capture, MMU translation, state transition,
completion timing and interrupt ordering. Rendering should only be added after
those pieces are testable independently.

## Tests

`tests/test_mali_model.py` compiles the production `ch_mali.c` into a small
host harness with QEMU types mocked. It executes the real register logic and
checks:

- GP/PP product IDs;
- MMU reset status and broadcast readback;
- level-held GP interrupt raise/clear behaviour;
- PP broadcast fan-out and broadcast clear;
- reset-completion interrupt visibility with a pre-armed interrupt mask;
- MMU page-directory alignment and paging/stall state transitions.

Run it with:

```sh
python3 -m unittest tests.test_mali_model -v
```

This is a register-model unit test. It is not a GPU correctness test and does
not validate rendering on real hardware.

## Known limitations and next steps

- No command-list execution or visual output is produced by this model.
- Product and L2 configuration values are compatibility values chosen for the
  stock driver; they are not evidence of a complete hardware implementation.
- Exact broadcast-read behaviour on real hardware needs confirmation if the
  driver ever depends on aggregate rather than representative values.
- MMU faults and page-table behaviour are not modelled.
- Power/clock/reset interactions outside the Mali register window belong to
  the M7322 platform model, not this file.

The userspace GPU bridge documented in `docs/gpu-bridge.md` remains the only
implemented host-rendered 3D path.
