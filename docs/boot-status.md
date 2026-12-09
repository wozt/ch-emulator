# 0033: stock boot status diagnostics

Observed on the local emulator: SBoot executes, ARMFW authentication fails,
OP-TEE is reported unavailable, and U-Boot reaches its console. The Linux
kernel has not been observed. The root cause is not established.

Run `python3 -m tools.boot_status logs/uart.log` with the actual local UART
log path. The tool emits fixed marker names and occurrence counts only;
zero means not observed, not successful authentication. A console marker
is not proof of a complete boot. Keep raw logs private.

The reported DRAM channel size in emulator output is not a measurement of
physical TV RAM. See memory.md for measured Linux ranges.

This change does not alter firmware, cryptography, authentication, CPU,
RAM, or peripheral behavior. Tests use synthetic text only.
