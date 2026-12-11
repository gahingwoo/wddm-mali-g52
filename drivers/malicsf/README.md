# malicsf: Mali-G610 kernel driver, Panthor uAPI (TaishanPi 4M, RK3588)

Milestone M3. A KMDF driver that gives Mesa's Panfrost the Linux Panthor
uAPI 1.7 through `\\.\MaliG52`, the same transport as the G52's `malikm`
(`include/malikm_ioctl.h`). Its VERSION names "panthor", so the shim takes
its Panthor path (`win32-compat/malikm_panthor.c`). Not a display driver.
Not board-tested.

It binds `ACPI\RKCP7410`, the device `g610probe` binds. Install one or the
other.

## What it does

- Bring-up: M1 (`g610_core.c`): firmware, MCU, global interface.
- `DEV_QUERY`: GPU, CSIF, timestamp, priorities and MMU answers, read from
  the registers and the firmware's interface.
- `VM_CREATE`/`VM_BIND`/`VM_DESTROY`/`VM_GET_STATE`: AArch64 4K page tables
  per VM. `MAP_KMD_VA` maps (mesa-patches/0089) get their VA from the driver.
  Updates to a live VM go in under LOCK, flush and UNLOCK.
- BOs: create, mmap (`IOCTL_MALIKM_MAP`), `BO_SYNC` (DC CVAC/CIVAC on
  write-back BOs), `BO_QUERY_INFO`, labels.
- Groups: each group owns one CSG slot and its VM one address space while
  it has groups. GROUP_CREATE returns EBUSY when all slots or all seven user
  address spaces are taken. Slots are not rotated (that is M5).
- `GROUP_SUBMIT`: every job goes into the queue's ring as panthor's
  instruction sequence: flush, CALL of the user stream, SYNC_ADD64 of the
  queue's seqno, ERROR_BARRIER. A job waits on the CPU for its fences.
- Syncobjs: binary and timeline, wait, transfer, query, and the shim's
  sync-file stand-in (`SYNCOBJ_EXPORT_SEQ`/`IMPORT_SEQ`).
- Tiler heaps: create and destroy. On `TILER_OOM` the driver adds a chunk.
  Past `max_chunks` it answers 0, and Mesa's exception handler renders
  incrementally.
- `LATEST_FLUSH_ID`: the register page is mapped into the process.
- Faults: a CS fault fails its job and the group goes on. A fatal CS error,
  an MMU fault or a job running past 5 s ends the group (`GROUP_GET_STATE`).
  There is no GPU reset.

The core (`csf_*.c`) has no WDK calls. `device.c` is the Windows side.

## Install

```
copy mali_csffw.bin C:\Windows\System32\drivers\
pnputil /enum-drivers            (find g610probe.inf's oemNN.inf)
pnputil /delete-driver oemNN.inf /uninstall
pnputil /add-driver malicsf.inf /install
```

Take the CI artifact `malicsf-arm64`. Test signing must be on.

## Check it

```
reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP7410" /s
```

`Up` 1 means bring-up worked. `InitResult` is 0 or a negative errno. The M1
values (`GpuId`, `GlbVersion`, `Step`, `FailStep`) are the same as
g610probe's. `CsfCsgSlots`, `CsfCsRegs` and `CsfMcuVaStart` come from the
firmware. `CsfGroupsKilled`, `CsfCsFault*`, `CsfMmuFault*` and
`CsfJobsTimedOut` show up when something fails. `Disable`=1 (DWORD) keeps
the driver off the GPU.

Then run Mesa against it: the D3D11 triangle with `GALLIUM_DRIVER=panfrost`
and the UMD from the `mesa-d3d10umd-panfrost-arm64` artifact.

## Tests without a board

`tests/g610-host` (`make run FW=...`) runs this core on Linux against the
real `mali_csffw.bin` and a simulated G610. The simulator executes command
streams with its own interpreter and models the tiler heap.

`tests/g610-host/loop.c` builds the same core as `malicsf_loop.dll`. With
`MALIKM_LOOP` set to that DLL, the shim sends its requests there instead of
to `\\.\MaliG52`. CI uses it to run Mesa's D3D11 triangle on the simulated
GPU (`mesa.yml`, `panfrost-g610-kmd`).
