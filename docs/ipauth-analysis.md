# IP authentication analysis (MSrv_Control crash loop)

## Symptom

After `init msrv`, tvos aborts in
`mapi_system::IpSecurityAuthentication` and the system enters the
application restart loop. UART shows:

```
KeyCustomerList[1].chipid:e8
[Utopia][IPAUTH]: Wrong hash key
[Utopia][IPAUTH]: 0432210800e80000
[Utopia][IPAUTH]: MDrv_SYS_GetChipID:0
[Utopia][IPAUTH]: Wrong Chip ID
[Utopia][IPAUTH]: [Auth NG]
```

## Established facts

1. The authentication is **pure software** (MD5/AES implemented inside
   libdrvIPAUTH.so); the only hardware inputs are:
   - the chip DeviceId register `0x1F001E00` (utopia `SYS_Init`)
   - the efuse bank-2 bits read through the efuse controller
     (`HAL_SYS_QueryDolbyHashInfo`): dolby control bit [13],
     reverse bit [14], version bits.
2. All key material is the **standard MStar constants** (not customized
   per customer), identical in the shipped libs and in the public SDK:
   - HKCS table in libdrvSYS.so @0xc4dc:
     `44 10 91 68 ff 0e 4c 28 77 0e f5 57 e0 20 02 df`
   - AES key `"MSTARSEMI$DOLBY#"` in libdrvIPAUTH.so @0x5554
   - hardcoded ciphertext `65 85 68 ba cb ee 16 c7 3c 30 e8 b5 44 0b 95 3a`
   - default KeyCustomer `28 5b f7 c6 94 cf 2c 6b 8b 67 ff da e8 c0 18 45`
3. The auth inputs (`string` = customer info, `hash` = key hash) come
   from `CusInfo` (libcusinfo.so) reading `/cusdata`.
   **cusdata is fine in the emulator**: the parsed string prints
   `0432210800e80000` in the failure log, i.e. customerid=0x0432,
   modelid=0x2108, chipid=0x00e8 — a coherent keyblob. Inputs are not
   the failure cause.
4. `MDrv_SYS_GetChipID()` returns 0 in the emulator because register
   0x1E00 reads zero. The keyblob expects **0x00e8** (both from the
   parsed string and from `KeyCustomerList[1].chipid:e8`).
   Fix implemented in ch_m7322.c: offset 0x1e00 reads 0x00e8.
5. `Wrong hash key` fires *before* the chipid check. Since inputs are
   correct and keys are standard, the digest mismatch means the wrong
   KeyCustomer branch was taken: with zeroed efuse reads the driver
   uses the default key, while the real chip selects the decrypted
   dolby key (branch requires dolbycontrol==1, chiptype==1, reverse==0).
   => efuse bank-2 bit 13 (control) must read 1 in the emulator.
   Note: the vendor lib uses a `KeyCustomerList[]` array, so the exact
   selection logic differs slightly from the public SDK and the efuse
   bit emulation should be validated against the real behavior.
6. The efuse controller register sequence (bank select write to
   ~0x1F247820, data readback at ~0x1F247838/0x1F24783C) is visible in
   logs/auth-trace.log but `/dev/mem` on the real TV refuses the
   register aperture (`Bad address`), so the real efuse values cannot
   be read that way. They are not needed if the branch theory above
   holds: control=1/reverse=0 is the only consistent combination.

## Not yet validated

- chipid fix not yet build-tested
- efuse bank-2 emulation not implemented
- whether version bits matter for the assert path (they only feed
  DolbyVersionState in the SDK flow)

## Related: MMA/IOVA translation (in progress, uncommitted)

- GE corruption root cause confirmed: directfb surfaces are allocated
  in the MMA IOVA space (0x2_00000000+) and GE registers carry the low
  32 bits; the emulator wrongly treats them as MIU physical offsets.
- OP-TEE wire format is vendor-modified: msg buffers in the 0x5f9xxxxx
  secure shm region read zeros at SMC entry; live memory scan shows
  pa_list copies (scattered ion pages) + IOVA cells but the exact
  association format is undecoded. ch_mma translation machinery exists
  in ch_ge.c but never learns mappings (parser never fires).
- The kernel-overlap guard remains the active protection; boot reaches
  the msrv crash loop with it.
