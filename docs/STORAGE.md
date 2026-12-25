# Storage matrix

THE WRLD OS keeps one block-device registry (`src/kernel/blk.c`) above every
storage controller. File systems, Setup, persistence and swap continue to use
512-byte `blk_read` / `blk_write` sectors; native 512/1024/2048/4096-byte
translation and partial-block read-modify-write stay in the block layer.

This document records what the drivers actually implement. Capabilities are
advertised only after the controller/device reports them and the driver has a
real code path for them; health is only shown when telemetry was actually read.

## Shared storage layer

- **Serialization.** The kernel preempts tasks and drivers poll, so the block
  layer serializes each disk. Controllers with several namespaces or logical
  disks share one adapter lock through `blkdev.io_lock_ptr`; commands, discards
  and flushes never overlap on one controller.
- **Capability matrix.** `blk_info_t` in `src/include/disk.h` reports features
  (`flush`, `trim`, `zeroes`, `ncq`, `mq`, `lba64`, `fua`, `wcache`, `hotplug`,
  `sense`, `smart`, `rmw`, `ro`), logical/physical block size, alignment,
  queue count/depth, discard/zero limits, error/reset/retry counters, I/O
  counters, temperature, wear, serial, firmware and transport.
- **Discard and hardware zeroing.** `blk_discard()` and `blk_write_zeroes()`
  accept 512-byte-sector ranges only on whole native-block boundaries and split
  requests to the driver's limit. Unsupported operations return false rather
  than pretending data was discarded. `blk_zero()` uses hardware zeroing when
  available and falls back to ordinary writes otherwise.
- **Failure accounting.** `blk_read`/`blk_write`/`blk_flush`/discard/zero
  failures increment the disk's error counter and record the failing sector.
  A flush failure fails the write; it is never swallowed.
- **Diagnostics.** `lsblk` (alias `diskinfo`) prints capability, health,
  transport, queue, logical/physical block and I/O counter lines; `lsblk -v`
  adds real capacity and traffic. Driver probe messages remain on COM1.
- **4Kn RMW.** Each disk has its own scratch block for partial native-block
  I/O, so two 4Kn disks cannot corrupt each other's read-modify-write.
- **Range checks.** Sector arithmetic rejects wrap-around and ranges beyond the
  addressable 32-bit LBA window instead of wrapping.

## Controller matrix

| Controller / transport | Driver | Implemented path | Reported capabilities |
| --- | --- | --- | --- |
| IDE/PATA, SATA in IDE mode | `ata.c` (`atapi`) | Compatibility and PCI-native channels, bus-master DMA with PIO fallback, LBA28/LBA48, cache flush, ATAPI CD/DVD | `flush`, `lba64` where LBA48, write-cache indication, serial/firmware, PIO/DMA retry count |
| SATA AHCI | `ahci.c` (`storahci`) | BIOS hand-off, HBA reset, COMRESET/recovery, per-port bring-up, NCQ FPDMA read/write (one outstanding, tag 0), non-NCQ fallback, DSM TRIM, SMART READ DATA, SATA ATAPI | `flush`, `ncq` when host+device support it, `trim`, `smart` after valid checksum, LBA48, write cache, physical block size, serial/firmware, queue depth from IDENTIFY/CAP |
| NVMe | `nvme.c` (`stornvme`) | Admin queue, up to 4 polling I/O queue pairs, PRP lists, active-namespace list (with fallback scan), 512B-4KB formats, flush, Dataset Management deallocate, write zeroes, SMART log page, bounded reset/reinit | `flush`, `trim`/`zeroes` from ONCS, `mq` when >1 queue, LBA64, write cache from VWC, temperature/wear/critical warning from SMART, serial/firmware, queues/depth |
| SCSI core (all adapters) | `scsi.c` | INQUIRY, REPORT LUNS, VPD page 0x80 serial, VPD 0xB0 block limits, READ CAPACITY(10/16), READ/WRITE(10/16), SYNCHRONIZE CACHE, sense decode/retry, UNMAP, WRITE SAME(16) zeroing | `flush`, `sense`, `lba64`, `trim`/`zeroes` when advertised, physical block/alignment, queue depth, transport |
| LSI Fusion-MPT 1.x | `mpt.c` (`symmpi`, `lsi_sas`) | 53C1030 and SAS1064/1068 doorbell/reply FIFOs, SCSI sense capture | via SCSI core; sense, queue slots, `mpt1` transport |
| VMware PVSCSI | `pvscsi.c` (`pvscsi`) | Request/completion rings, polling with yield, SCSI sense capture | via SCSI core; sense, ring slot count, `pvscsi` transport |
| virtio-blk | `virtio.c` (`viostor`) | Modern/legacy PCI transport, multi-queue when offered, optional DISCARD/WRITE ZEROES, topology, read-only, per-request status | `flush`, `trim`, `zeroes`, `mq`, topology/alignment, read-only, queue depth |
| virtio-scsi | `virtio.c` (`vioscsi`) | Modern/legacy transport, multi-queue request virtqueues, CDB/sense sizes from config, max transfer cap, sense capture | via SCSI core; sense, queue count/depth, `virtio-scsi` transport |
| USB mass storage (BOT) | `src/usb/usb.c` (`usbstor`) | CBW/CSW, multi-LUN, request-sense retry policy, BOT reset recovery + endpoint halt clear, READ/WRITE(10/16), READ CAPACITY(16), serial VPD | `flush`, `sense`, LBA64 for large media, serial, `USB BOT` transport |
| LSI MegaRAID SAS (MFI) | `megasas.c` (`megaraid_sas`) | MFI init/reply queue, LD_GET_LIST discovery, LD SCSI pass-through to the shared SCSI core | via SCSI core; see validation status below |

### Explicitly not implemented

- Intel RST/RAID mode remapped NVMe, proprietary hardware RAID management,
  RAID create/delete, patrol/rebuild control.
- SATA port multipliers and SAS expanders (AHCI skips PMP signatures and logs
  limits instead of claiming support).
- Software multipath, software RAID, iSCSI, Fibre Channel, NVMe-oF and
  NVMe multi-path/ANA failover.
- BusLogic, LSI 53C895A/53C8xx scripting, AM53C974 and Hyper-V synthetic SCSI.
- 4Kn operating-system boot from BIOS (Setup still requires a 512-byte boot
  disk; the block layer itself can read/write 4Kn data disks).
- TCG-only validation cannot establish physical-controller quirks; real
  hardware should be checked with the serial log and `lsblk -v`.

## Health reporting rules

- **NVMe:** `BLK_F_SMART` is set only after Get Log Page SMART succeeds.
  `critical_warning` maps to warning/critical, temperature is converted from
  Kelvin only when plausible, and `percentage used` comes from the controller.
- **AHCI:** SMART READ DATA must pass the 512-byte checksum; attributes 5, 184,
  187, 197 and 198 drive the warning state and attribute 194 supplies the
  temperature. A failed SMART command leaves health `unknown`, never `ok`.
- **SCSI/PVSCSI/MPT/virtio-scsi:** sense data is copied by the adapter and
  decoded by the SCSI core; a flush only treats CHECK CONDITION as "no cache"
  when sense says ILLEGAL REQUEST/INVALID COMMAND. Health stays `unknown`
  unless a real health source is added.
- **USB BOT:** sense-aware retries, BOT reset recovery and capacity commands
  are real transfers; health stays `unknown` unless a real health source is
  added.

## Validation status

- **Host-side checks:** `make check-storage` builds and runs
  `tools/storagetest.c`; the current suite reports **47 checks, 0 failures**
  covering range/overflow handling, 4Kn RMW preservation, flush-failure
  propagation, discard/zero splitting and alignment, capability/health
  formatting, statistics and unplug behavior. The ISO build script runs this
  gate before building the kernel/ISO.
- **ISO boot:** quick QEMU boot validation passed on both `wrldos64.iso` and
  `wrldos32.iso` for the build containing this storage change.
- **Emulated controller matrix (64-bit ISO, QEMU/TCG):** each configuration
  booted to the Win32 subsystem with no panic/fault/exception and detected its
  disk:
  - IDE/PATA disk (`if=ide,index=0`)
  - AHCI port 0 disk (`q35`, `ide-hd` on the built-in AHCI)
  - NVMe namespace (`nvme`, serial `TESTNVME`; 4 I/O queues x 64 entries,
    SMART read `ok`)
  - virtio-blk (`virtio-blk-pci,num-queues=4`)
  - virtio-scsi (`virtio-scsi-pci,num_queues=4`; 4 request queues)
  - LSI SAS1068 (`mptsas1068`), VMware PVSCSI (`pvscsi`)
  - LSI MegaRAID SAS 1078 (`megasas`) and SAS 2108 (`megasas-gen2`) logical
    drive target 0
  - USB mass storage behind xHCI (`usb-storage`)
- The matrix proves emulated discovery, identification/command bring-up and a
  clean boot with each adapter. It is not a full filesystem stress test of
  every controller path; NCQ data traffic, discard/zeroing, reset recovery,
  hotplug and multi-LUN behavior beyond what the host tests and probes cover
  still deserve targeted testing.
- **Physical storage hardware validation is outstanding.** No claim of
  real-silicon enterprise RAID/SAS firmware compatibility should be inferred
  from emulated probes alone.
