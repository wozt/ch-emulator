# Milestones

1. 0001: compile the custom machine, execute a synthetic payload, observe UART.
2. Establish provenance for boot images, actual load/entry addresses, reset state,
   ARM instruction state, DDR/MIU/RIU mappings, UART registers and clocks.
3. Implement target UART and minimal reset/ROM handoff; execute unmodified
   MBoot/U-Boot bytes with traceable MMIO. Keep unknown device behavior explicit.
4. Add target eMMC controller and read-only base image plus writable overlay;
   distinguish user area, boot areas and RPMB (if captured/required).
5. Implement interrupt controller, timers and remaining boot-critical MMIO;
   boot the stock kernel and mount original root filesystems.
6. Start stock services; model multimedia and display incrementally.

Each milestone needs an observed success criterion. Do not substitute a generic
Linux boot for the stock bootloader/kernel test. No physical device interaction
is required by this repository. Keep emulation isolated from the network when
running the vendor firmware. Do not commit firmware or device-unique secrets.

## Memory validation

Confirm physical MIU capacities before
finalizing the board memory configuration.
Validate stock kernel memory discovery
against the measured Linux RAM ranges.

