KirinUfsDxe 2.0 is a standalone Kirin 980 UFS storage driver, based on
SamsungPkg's `Drivers/UfsDxe` direct Block I/O design and UPIU layout in
`Include/Library/UfsHostBridge.h`. Each enabled ordinary LUN gets Block I/O,
Disk Info and a vendor-controller/UFS messaging device path. yale's Disk I/O,
partition and FAT drivers expose the existing filesystem and EFI boot files.
RPMB and the UFS Device well-known LUN are not exposed as ordinary disks.

The driver lives entirely in HiSiliconPkg. It publishes no UFS host-controller
or platform protocol and uses no generic Mu UFS/SCSI driver. The earlier
`Ufs-Query.patch` and `Ufs-Handoff.patch` have been removed, their changes to
Mu_Basecore reversed, and their build-script entries removed. SamsungPkg is
also unchanged; its source is the basis for this separate Kirin implementation.

The source files have these roles:

| File | Purpose |
| --- | --- |
| `KirinUfsDxe.c` | LUN discovery, capacity, Block I/O, Disk Info and device paths |
| `KirinUfsTransport.c` | Serialized NOP, read-only queries, SCSI and DMA |
| `KirinUfsDevice.c` | Validate inherited initialization and activate a sleeping device |
| `KirinUfsPlatform.c` | The link handoff and Kirin recovery used by the working 1.6 driver |

The device tree maps UFSHCI at `0xFF3C0000` (128 KiB) and UFS SYSCTRL at
`0xFF3E0000` (4 KiB), configured through the two HiSiliconPkg PCDs in yale.dsc.
Power, clocks and PHY firmware must already be configured by the bootloader.
The driver requires a stable UFSHCI 2.1 controller with HCE and UIC-ready set.
It drains inherited request lists before installing its own descriptors.

The working Kirin behavior is retained: an active link is reused; Hibern8 is
exited even with HCS.DP clear when both TX/RX lane states agree. If startup
is needed, the Kirin 980 kernel's `CONFIG_SCSI_UFS_CANCER` settings are used.
Completed startup failures allow one M-PHY attribute restoration, then one
UIC DME_RESET/DME_ENABLE UniPro recovery, guarded by the inherited firmware
handshake. Commands stop after an in-flight UIC timeout. The driver never
cycles HCE, asserts physical device reset, loads PHY firmware or programs the
analog CR port. The negotiated link mode and reference-clock configuration
are preserved. Auto-Hibern8 and interrupt aggregation are disabled for polling.

After a valid NOP exchange, the driver polls fDeviceInit without setting it.
The common 64-byte device descriptor must have a valid type/length and 1–8 LUs.
INQUIRY to LU0 checks whether the inherited device is ready. The observed
TARGET FAILURE/CHECK CONDITION with sense `02/04/02` triggers REQUEST SENSE
on `D0`, then START STOP UNIT on `D0` with POWER CONDITION=ACTIVE
(`1B 00 00 00 10 00`). Successful INQUIRY is required afterward. UNIT ATTENTION
is retried up to three attempts. Other failures remain errors. This sequence
is based on the working 1.6 driver and Kirin's `ufshcd_set_dev_pwr_mode`.

Samsung's Exynos register programming, calibration, CT values and descriptor
byte units are replaced with the Kirin controller's standard UFSHCI format:
CT=1, offsets and response lengths in DWORDs, PRDT length in entries, SIMPLE
SCSI tasks, and DD=0/no PRDT for NOP/query commands. Completion requires OCS=0,
the correct transaction type and matching task tag. SCSI also checks the LUN,
response code, target status, sense lengths and residual counts. The reported
`response=01/status=02` preserves sense data for recovery instead of treating
it as an unreadable response. Failed commands do not copy DMA data to callers.

The transport uses one slot and a 512 KiB transfer buffer, with the complete
32-entry request-list page allocated. NonCoherentDmaLib supplies uncached common
buffers and DMA addresses; this FDT has no UFS IOMMU. Data is copied through
the aligned common buffer, so callers may use unaligned buffers. This adds a
copy to each transfer and avoids DMA into caller-owned memory. I/O is serialized
at TPL_NOTIFY. Transfers split at 512 KiB and use READ/WRITE(16) when needed
for 64-bit LBAs. READ CAPACITY(16) supports capacities beyond READ CAPACITY(10).
Ranges and lengths are checked before submission. FlushBlocks uses SYNCHRONIZE
CACHE; Reset uses TEST UNIT READY while preserving the inherited hardware.

All transfer waits are bounded. A timeout or fatal controller indication marks
the host failed and stops queues; descriptors are not reused afterward. DMA
memory is retained if queue shutdown cannot be confirmed. ExitBootServices
stops owned queues and prevents further Block I/O, retaining HCE and PHY state.

With the existing build tools prepared, build from the Mu-Silicium root:

```sh
python3 build_uefi.py -d yale -r DEBUG
```

For an incremental build:

```sh
python3 Platforms/Huawei/yalePkg/DeviceBuild.py TARGET=DEBUG ENABLE_SECUREBOOT=0 FD_BASE=0xbc000000 FD_SIZE=0x200000 FD_BLOCKS=0x200 DEVICE_MODEL=0
```

Use TARGET=RELEASE for the release image. DEBUG identifies itself as
`Kirin UFS: standalone driver 2.0 (Samsung Block I/O design)`, reports device
activation and prints `LUx Block I/O installed` with each discovered capacity.
If storage does not appear, capture the `Kirin UFS` diagnostics. The 1.6 driver
was confirmed working on yale; this standalone implementation needs a device
boot test.

Run the tests from the same directory:

```sh
ASAN_OPTIONS=detect_leaks=0 python3 Silicon/HiSilicon/HiSiliconPkg/Drivers/KirinUfsDxe/Tests/run_tests.py
```

The tests compile the real standalone driver with simulated MMIO, DMA and UFS
responses, using AddressSanitizer and UndefinedBehaviorSanitizer. Platform tests
cover the original probe state, active/Hibern8 links, recovery, timeouts and
firmware guards, and reject physical-reset/HCE/SRAM/CR-port writes. Transport
and Block I/O tests use DMA addresses distinct from CPU addresses, validate
Kirin descriptor units, reproduce the observed sense response and activation,
exercise malformed completions, bounded retries, DMA allocation/map failures,
timeouts, pinned DMA buffers, unaligned/chunked reads and writes, range checks,
64-bit media, cache flush, protocol publication and ExitBootServices. No generic
Mu UFS driver is compiled into these tests. LeakSanitizer is disabled for ptrace
sandbox compatibility; address and undefined-behavior checks remain active.
