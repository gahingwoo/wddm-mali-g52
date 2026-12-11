# g610probe: Mali-G610 M1 probe (TaishanPi 4M, RK3588)

A KMDF driver, not a display driver. It binds `ACPI\RKCP7410` and, once per
start:

1. checks that PD_GPU is on (RK3588 PMU), then reads `GPU_ID` and the feature
   registers, soft-resets the GPU and powers up L2;
2. loads `mali_csffw.bin` (arch10.8), maps its sections into the MCU's address
   space (AArch64 4K stage 1 tables, AS0), boots the MCU;
3. reads the global interface (version, CSG and CS counts), sends the global
   configuration and a `GLB_PING`, and waits for the ack and the job interrupt;
4. stops the MCU, unmaps AS0, powers L2 down and frees its memory.

Every wait has a timeout (100 ms for most steps, 1 s for MCU boot, 500 ms
for the ping). A failure fails the device start (Code 10); it never blocks
the boot.

The steps are in `g610_core.c`. They are written from mainline panthor and
io-pgtable-arm. `tests/g610-host` runs them against the real firmware and a
simulated GPU.

## Install

The firmware must be on the board first. It is not in this package (see
"Firmware licence" below).

```
copy mali_csffw.bin C:\Windows\System32\drivers\
bcdedit /set testsigning on        (once, then reboot)
pnputil /add-driver g610probe.inf /install
```

Take the CI artifact `g610probe-arm64` (`g610probe.inf`, `.sys`, `.cat`).
Get `mali_csffw.bin` from linux-firmware `arm/mali/arch10.8/`. Its sha256 is
`a27847ea11f8efb3136340c3ba8aab413ae25145eeb4a7f64ff5edd829a2405b`.

To run the probe again, reboot, or find the instance ID with
`pnputil /enum-devices /deviceid "ACPI\RKCP7410"` and run
`pnputil /restart-device "<instance ID>"`. To remove the driver, run `pnputil /enum-drivers`, find the
`oemNN.inf` whose original name is `g610probe.inf`, then run
`pnputil /delete-driver oemNN.inf /uninstall`.

## Reading the result

```
reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP7410" /s
```

Under `...\RKCP7410\<instance>\Device Parameters`:

| Value | Meaning |
|---|---|
| `Result` | 1 OK; 2 failed; 3 the MCU answered but the job interrupt never came |
| `Step`, `FailStep` | 1 ident, 2 reset, 3 L2, 4 VM, 5 firmware, 6 cache flush, 7 AS0, 8 MCU boot, 9 interfaces, 10 global config, 11 ping, 12 done |
| `Log` | the whole run as text, flushed to disk after every step |
| `InProgress` | 1 while the GPU is in use. If it is still 1 at the next start (the last run crashed the machine), the probe skips the run. Delete the value, or set `Force`=1 (DWORD), to run it again |
| `Disable` | set it to 1 (DWORD) to never touch the GPU |
| `IgnorePmu` | set it to 1 (DWORD) to go on when the PMU check says PD_GPU is off (only if you know it is on: a GPU access with the domain off is an SError) |
| `FirmwarePath` | optional REG_SZ, an NT path such as `\??\C:\fw\mali_csffw.bin`, tried before `System32\drivers` and the driver's folder |

The same lines also go to `DbgPrint`, under the IHV driver filter at error
level.

Expected on a good run, going by Linux panthor on this board
(`edge-7.3.8-dmesg.txt`). These values have not been seen under Windows yet.

```
GpuId          0xa8670005     (arch 10.8, "Mali-G610 id 0xa867 ... status 0x5")
MmuFeatures    0x2830         (48-bit VA, 40-bit PA)
ShaderPresent  0x50005, L2Present 0x1, TilerPresent 0x1
FwSections     7, FwSkippedProt 1 (the protected-mode section)
McuBootIrq     1
GlbVersion     0x1050000      (interface 1.5.0)
GroupNum, CsgStreamNum   whatever the firmware reports (at least 3 and 8)
PingAcked      1, PingIrq 1, GpuIrq 1
Result         1
```

How to read a failure:

- `PmuRepairStatus`/`PmuIdleStatus` set, no GPU access: the firmware did
  not power PD_GPU.
- `GpuId` 0 or 0xffffffff: no clock.
- `FailStep` 8 with `McuStatus` 0: the MCU never ran. Check the `As0Fault*`
  values.
- `Result` 3: the GSIV of the job line is wrong. The `Gsiv*` values are the
  three interrupts as Windows received them.

## Firmware licence

`mali_csffw.bin` comes under Arm's `LICENCE.mali-csffw-vpu`. That file was
`LICENCE.mali_csffw` until linux-firmware moved its licences to `LICENSES/`;
the text did not change. Clause 1.1(iii) allows distributing "the whole of the
Software either standalone and/or as incorporated into" Applications, meaning
software for Mali-based products. Clause 1.2 sets the conditions:

- keep Arm's copyright notices;
- ship a copy of the licence with it;
- do not use Arm's names, logos or trademarks to market the product.

So the blob may go into a release zip if it is the whole, unmodified file and
`LICENCE.mali-csffw-vpu` is next to it. The licence is revocable and subject
to export rules. One open question: the repository's name contains "Mali", a
trademark of Arm. Describing the hardware should be fine, but get advice
before using "Mali" in marketing. This is a reading of the licence text, not
legal advice. Until that is settled, this repository does not ship the blob
and CI fetches it only to test.
