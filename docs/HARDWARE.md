# THE WRLD OS on real hardware

Both editions are tested in QEMU (BIOS, 64-bit UEFI and 32-bit UEFI), VirtualBox and VMware.
This page lists what the code does for physical PCs and what to expect on each generation.
None of it has been verified on a physical machine by this project yet: a report from one
(the serial log, or `devices -p` and `lsusb` in the Command Prompt) is the most useful bug report.

## Which edition

| | `wrldos.iso` (dual, Limine) | `wrldos32.iso` / `wrldos64.iso` (single edition, Limine) |
|---|---|---|
| CPU | Pentium (i586) or later: Pentium MMX, AMD K6, VIA C3 and newer | any x86-64 CPU (checks for long mode at boot) |
| RAM | 64 MB minimum, 256 MB for the browser; uses at most 4 GB | 64 MB minimum, 512 MB+ for the Linux layer; WPE WebKit needs about 1.5 GB |
| Firmware | BIOS, 64-bit UEFI, 32-bit UEFI | BIOS, 64-bit UEFI, 32-bit UEFI (with a 64-bit CPU) |

## Booting

- **Default images:** `wrldos.iso` (dual), `wrldos32.iso` and `wrldos64.iso` all use Limine
  for BIOS and UEFI, with a 1024x768x32 Multiboot 2 handoff. `wrldos-limine.iso` is an alias of
  the main image. `wrldos-grub.iso` retains the previous GRUB dual-edition menu as an explicit
  fallback. Setup installs Limine on FAT32 system partitions (the default); NTFS installations
  keep GRUB because Limine reads only FAT12/16/32 and ISO9660.
- **BIOS:** the bootloader asks the graphics card's VBE BIOS for a linear framebuffer (any VBE 2.0
  card, about 1998 onward). The Multiboot framebuffer request is mandatory because the kernel cannot
  start its display without one. The kernel draws in 15, 16, 24 or 32-bit colour with any RGB layout.
- **UEFI:** `BOOTX64.EFI` for 64-bit firmware, `BOOTIA32.EFI` for 32-bit firmware; the firmware picks
  the one it can run. The display is the firmware's GOP framebuffer, including x64 apertures above
  4 GB. Limine is the default because GRUB 2.12 lost scanout after its UEFI handoff on a tested
  X870E/4060 Ti configuration; the same Limine image booted normally there. Secure Boot must be off
  (the loaders are not signed).
- Without any linear framebuffer the kernel stops with a message: there is no driver for VGA text or
  planar modes. The optional GRUB fallback has a forced 1024x768 entry for diagnosing firmware mode selection.
  A normal Live entry must load its root filesystem; an empty-root desktop is not treated as a boot.
- The fast-start and low-memory entries load a small core-only initrd, so the bootscreen appears
  without waiting for a several-hundred-megabyte USB read. The default first entry is the full
  Linux/WPE userland. The compatibility entries select `video=basic nosmp verbose`; `nosmp`
  keeps the other processors asleep. x2APIC is supported, so firmware that leaves it enabled
  is handled without disabling SMP.

## USB keyboards, mice and disks

- **2008 onward (xHCI, Intel 5-series and later EHCI):** the controller is taken over from the BIOS,
  Intel 7- and 8-series ports are switched to xHCI, and keyboards and mice behind EHCI's built-in hub
  use split transactions.
- **About 2000-2010 (UHCI/OHCI with EHCI):** full- and low-speed devices are handed to the companion
  controller; the BIOS hand-off stops the firmware's keyboard emulation first.
- A PS/2 keyboard and mouse always work, and laptop keyboards are usually PS/2 inside.
- Absolute pointers (tablets, some KVM switches and touchscreens) are not supported yet.

## Disks

- **IDE/PATA:** every PCI IDE controller, in compatibility mode (the legacy ports) or PCI native mode
  (most SATA controllers set to "IDE" in the BIOS, and many later PATA chips), with bus-master DMA
  when the controller has it, LBA28/LBA48 and cache flush. With no PCI IDE controller the legacy ports
  are probed anyway.
- **SATA (AHCI):** BIOS hand-off, HBA reset, COMRESET recovery, NCQ FPDMA path with legacy fallback,
  DSM TRIM and SMART health when the device reports them.
- **NVMe:** up to four polling I/O queue pairs, PRP lists, active namespace discovery, 512B-4KB
  formats, DSM deallocate, write zeroes, SMART health/wear and bounded reset/reinit.
- **SCSI:** shared discovery/capacity/sense/UNMAP/WRITE SAME core over Fusion-MPT 1.x (53C1030,
  SAS1064/1068), VMware PVSCSI, virtio-scsi (multi-queue when offered) and MegaRAID SAS MFI
  (1078/2108-class logical drives). **USB mass storage** uses BOT with multi-LUN, sense retry and
  reset recovery.
- The per-disk capability/health matrix is available in the kernel log and
  `lsblk`/`diskinfo` (`lsblk -v`), and documented in [`STORAGE.md`](STORAGE.md).
- Unsupported: RAID mode ("Intel RST" with remapped NVMe, RAID array management), SATA port
  multipliers, SAS expanders, software RAID/multipath, iSCSI/NVMe-oF, BusLogic, LSI 53C895A,
  AM53C974 and Hyper-V synthetic SCSI. Switch RAID-mode SATA controllers to AHCI. Physical
  validation of enterprise RAID/SAS controllers is still outstanding.

## Graphics, sound and network

- **Graphics:** the firmware framebuffer on any card. Normal Limine entries now let the
  bootloader select the monitor's preferred EDID mode (with firmware fallback) instead of
  forcing 1024x768, and WRLD Basic Display offers runtime desktop sizes from 640x480 up to that
  firmware scanout by CPU nearest-neighbour scaling (aspect-preserving, letterboxed when needed;
  the GPU timing itself is not reprogrammed). The actual hardware mode can be changed at boot by
  the firmware/GRUB mode list or in VMs with a Bochs/VirtualBox/VMware adapter or VirtIO GPU;
  arbitrary hardware timing changes on real GPUs still need a vendor display driver. On Intel Gen9 integrated graphics
  (Skylake through Comet Lake, plus Apollo/Gemini Lake) the `intelgpu` driver defaults to a
  read-only PCI/BAR0/forcewake probe. Experimental opt-in stages via the kernel command line:
  `intelgpu=gtt` (display-safe GGTT allocation + PTE/GMADR self-test), `intelgpu=submit`
  (minimal Gen9 execlist no-op/fence probe with bounded reset/retry), `intelgpu=display`
  (same-mode linear primary-plane flip to a WRLD GGTT framebuffer with rollback), or
  `intelgpu=all`. `intelgpu=3d`/`3dtest`/`all` also enables a host-tested Gen9 EU/SM3
  compiler and minimal VS/PS + 2D-texture 3D backend behind `gpu3d_backend_t`; the LRC
  context programs the canonical Gen9 MOCS/L3CC tables, staging objects (including
  textures) are resident and reused, and backend init must pass a deterministic
  colour+depth self-test before any user draw is allowed (flow control, border
  addressing, mipmaps, unsupported formats/states and Gen9 LP fall back per draw to
  the CPU). Real hardware pixel validation is still pending, full runtime
  modeset is not implemented, and any failed stage leaves the firmware framebuffer and
  WRLD Basic Display in charge. Safe mode, `video=basic` and `intelgpu=off` skip it.
  Unsupported Intel generations, newer AMD/NVIDIA GPUs and all other 3D rendering keep
  the CPU-rendered Basic Display path; AMD GCN1-4 has separate opt-in
  probe/DCE/VRAM/GART/PM4 stages plus an experimental `amdgpu=3d` SM3-subset compiler and
  minimal 2D-texture 3D backend (colour+depth self-test required, fail-closed CPU
  fallback) described in `docs/AMD_GCN.md`.
  Pre-GSP NVIDIA Pascal GP10x cards have an opt-in host-mocked VRAM/VMM/PFIFO
  foundation (`nouveau=mem`, `nouveau=vm`, `nouveau=cmd`/`ring`, `nouveau=all`),
  with no bound engine class or 3D yet; Turing+ still requires signed GSP boot.
  `make check-intel` runs the driver-mock, EU/SM3 compiler, Gen9 3D state/backend
  and NVIDIA Nouveau mocks; `make check-amd` additionally covers the AMD GCN1-4
  shader/3D encoders and mocked backend. **Physical Intel/AMD/NVIDIA hardware
  validation is still required** before relying on any opt-in stage.
- **Sound:** Intel HD Audio, AC'97, C-Media CMI8738, Ensoniq AudioPCI, Sound Blaster 16, USB audio
  (class 1 and 2, stereo or a wider stream with the stereo mix in the first two channels). The
  class is detected from the streaming interface's protocol and cross-checked with the control
  header and descriptor lengths; class 3 is listed but not played. USB playback feature units are
  unmuted and set to 0 dB; class 2 clock selectors are queried for the active input. A USB audio
  device is always listed with its class name and ID (`USB Audio 2.0 via protocol (vvvv:pppp)`
  etc.) in the Sound page and Device Manager, even when its stream cannot start, with the reason
  and a retry; isochronous playback needs xHCI. Non-audio USB devices are never listed as sound
  devices. The Sound page's HDA endpoints include **Line out** and **Headphones** even when the
  codec config default reports the jack unconnected; a jack with headphones present is selected
  ahead of an unconnected Line out or fixed Speakers, and HDA connection-list ranges, selector
  indices, jack presence and converter formats are handled. HDMI/DP audio is set up on the codec
  side, but the GPU's display engine has to embed it in the signal, which needs a GPU driver.
- **Network (wired only):** Intel PRO/1000, e1000e, I217-I219, I210/I211/I350; Realtek
  RTL8111/8168/8125/8126 and RTL8139; AMD PCnet. No Wi-Fi. The RTL8125/8126 generation is
  brought up over its 64 KiB memory BAR with the Linux `r8169` MAC OCP initialisation sequence
  (legacy TX descriptors, RX VLAN offload disabled, RXDV gating, EEE/ASPM and coalescing
  setup) and refuses an adapter with only an I/O BAR. `make check-rtl8169` covers this path with
  mocked PCI/MMIO/DMA rings and descriptors plus fail-closed checks; the RTL8126 fix was added
  after a real-board "Acquiring network address..." report with traffic counters moving, and
  physical validation on that board is still pending.

## Known limits

- Kernel tasks and device interrupts run on the boot processor. Up to 128 logical processors
  are discovered from the ACPI MADT (single-socket up to 64 cores, dual-socket up to 2 x 64)
  and used as parallel compute workers for 3D; x2APIC is used when available. `nosmp` keeps
  the other processors asleep.
- 32-bit edition: memory above 4 GB is not used (no PAE), and a framebuffer or device above 4 GB
  cannot be mapped.
- Recent machines whose firmware hides the legacy timer (8254 PIT) or interrupt controller (8259
  PIC) have not been tried.
