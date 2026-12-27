# NVIDIA GSP firmware support

This document describes the GSP (GPU System Processor) firmware work in THE
WRLD OS. It is the driver-side loading, layout and message-queue foundation
for NVIDIA's signed GSP firmware, not a replacement firmware and not yet a
working hardware graphics driver.

## Why the firmware itself is not written from scratch

Turing and newer NVIDIA GPUs run NVIDIA's signed GSP-RM firmware on the GSP
co-processor. The GPU's secure boot chain verifies the firmware signature
(FWSEC/Booter/FMC) before allowing it to run, so a from-scratch GSP firmware
image would not be accepted by production hardware. This is the same reason
Linux Nouveau and Nova load NVIDIA's signed blobs from `linux-firmware` /
the NVIDIA driver package rather than shipping their own GSP firmware.

THE WRLD OS therefore implements the **open driver side** of that protocol:
discovering and validating the firmware files, staging them in DMA memory,
building the structures the NVIDIA booter expects, and framing the GSP RPC
messages. The signed firmware files are supplied by the user and are not in
this repository or the ISO.

## What is implemented

New files:

- `src/include/gsp.h` – wire structures and the core interface.
- `src/kernel/gsp_fw.c` – firmware bundle discovery, ELF64 and BIN container
  parsing and validation.
- `src/kernel/gsp.c` – WPR/radix3/LIBOS/shared-queue layout, RPC framing,
  registry RPC, boot-stage orchestration and diagnostics.
- `src/kernel/gsp_nouveau.c` – kernel glue for the `nouveau=gsp`,
  `nouveau=gspdiag` and `nouveau=gspbootpre` options.
- `src/kernel/gsp_hw.c` / `src/include/gsp_hw.h` – read-only GSP hardware
  preflight: reads BOOT0/BOOT1, Falcon, FB and VGA-workspace registers, checks
  the prepared WPR/FRTS layout and reports which hardware-stage hooks are
  missing. It never writes MMIO.
- `tools/gsptest.c` – host tests with a mocked GPU, DMA and synthetic
  firmware containers; built by `make check-gsp`.
- `tools/gsp-firmware.py` – validates and installs user-supplied NVIDIA GSP
  firmware bundles into the image source tree.

Supported GPU families in the chip table:

| Family | Chips | Signature section | Status in this core |
| --- | --- | --- | --- |
| Turing | TU102/TU104/TU106/TU116/TU117 | `.fwsignature_tu10x`, `.fwsignature_tu11x` | Firmware/layout/RPC core |
| Ampere GA100 | GA100 | `.fwsignature_ga100` | Firmware/layout/RPC core, no FRTS region |
| Ampere GA10x / Ada | GA102..GA107, AD102..AD107 | `.fwsignature_ga10x`, `.fwsignature_ad10x` | Firmware/layout/RPC core |
| Hopper / Blackwell | GH100, GB20x | – | Recognized, but the FSP/FMC flow is not implemented; rejected clearly |

### Firmware bundle

The loader looks for the same four files Nouveau uses, under
`nvidia/<chip>/gsp/`:

```text
gsp-<version>.bin              ELF64 with .fwimage and .fwsignature_*
bootloader-<version>.bin       BIN container with RM_RISCV_UCODE_DESC
booter_load-<version>.bin      BIN container with HS load header
booter_unload-<version>.bin    BIN container with HS load header
```

Versions tried newest first: `570.144`, `535.113.01`. A chip directory is
tried before its parent directory (for example `ad106`, then `ad102`, and
`tu104`, then `tu102`).

Search roots in the kernel are:

```text
C:\WRLD\firmware\
C:\Linux\lib\firmware\
C:\Firmware\
```

Each root is expected to contain `nvidia\<chip>\gsp\...`. The loader checks:

- ELF64 little-endian, section table and string table bounds, nonempty
  `.fwimage`, and the chip's nonempty signature section.
- BIN header bounds, version, data segment and header offsets.
- Bootloader descriptor version 1..7 and monitor code/data/manifest ranges
  inside the data segment.
- HS booter header v2 bounds, signature/meta/patch fields (the `num_sig`
  field is a file offset to the 32-bit signature count, not the count
  itself), and application/OS code/data ranges inside the data segment.

Cryptographic signature verification is **not** done by the OS; the GPU's
secure boot hardware performs that when the signed blobs are actually run.

### Staged boot layout

`gsp_prepare()` allocates DMA-accessible (below-4-GiB, identity-mapped)
buffers and fills the NVIDIA ABI structures:

- **Radix3 pages** for `.fwimage`: level 0 → level 1 → level 2 → firmware
  pages, using the rounded-up page count.
- **Signature buffer** padded to 256 bytes.
- **Bootloader copy** of the `bootloader-<ver>.bin` data segment.
- **LIBOS init arguments** with `LOGINIT`, `LOGINTR`, `LOGRM` and `RMARGS`
  regions, and page-address tables in the three log buffers.
- **Shared command/status queues**: 256 KiB each, 4 KiB elements, 63 slots,
  header-page TX/RX layout and shared PTE array (`ptes[0..128]`).
- **`GSP_ARGUMENTS_CACHED`**: the 535.113.01 (80-byte) or 570.144 (72-byte,
  `bDmemStack=1`) struct layout with queue offsets and physical addresses.
- **`GspFwWprMeta`** (256 bytes, magic `0xdc3aae21371a60b3`, revision 1) with
  the full WPR/FRTS/non-WPR-heap/bootloader/signature/VGA workspace layout.
- **FB layout**: VGA workspace address (from the GPU register or fallback),
  aligned FRTS region (1 MiB except GA100), bootloader and ELF offsets,
  aligned WPR heap and non-WPR heap.

VRAM size comes from the read-only `0x1183a4 << 20` register on GA10x/Ada or
the `0x100ce0` lmag/lsca encoding on Turing, unless the caller supplies
`fb_size`.

### RPC message queues

- vGPU RPC header (`header_version=0x03000000`, signature `CPRV`) and
  48-byte queue element header with XOR checksum, element count and sequence.
- Command/status ring wrapping across pages, full/empty detection and
  direction-aware read/write pointers matching the NVIDIA shared-memory
  layout.
- `gsp_rpc_transact()` sends an RPC, rings the Falcon doorbell
  (`BAR0+0x110c00`), polls for the matching reply, ignores unrelated
  events/replies, handles multi-page messages and reports RPC error status.
- `gsp_rpc_push_async()` for pre-boot configuration RPCs.
- Registry RPC builder for the three required keys:
  `RMSecBusResetEnable`, `RMForcePcieConfigSave`, `RMDevidCheckIgnore`.

## Boot options

| Option | Behavior |
| --- | --- |
| `nouveau=probe` (default) | Existing read-only PCI/BAR0 BOOT0/BOOT1 probe. No GSP loading, no MMIO writes. |
| `nouveau=gspdiag` | Loads and validates the firmware bundle, reads FB/VGA registers, prepares the complete boot layout in RAM and prints a diagnostic report. **No MMIO writes.** |
| `nouveau=gsp` | Same preparation and hardware preflight, then starts the boot-stage runner. In the current real backend it stops before the first hardware stage because VBIOS/FWSEC, GSP Falcon reset and SEC2 booter hooks are not implemented; it performs **no GPU MMIO writes** in that case. |
| `nouveau=gspbootpre` | Read-only hardware preflight (works with or without the firmware bundle): loads/validates the bundle if present, reads BOOT0/BOOT1/Falcon/FB/VGA registers, checks the WPR/FRTS layout and lists the next missing stage hook. **No MMIO writes, no GPU boot.** |
| `nouveau=modeset` | Rejected on GSP-required cards; see [NOUVEAU.md](NOUVEAU.md) for the conservative pre-GSP legacy scanout and Pascal `mem`/`vm`/`cmd` stages. |

On Fermi/Kepler/Maxwell/Pascal/Volta cards, `nouveau=gsp`/`gspdiag` reports
that GSP firmware is not required and leaves the read-only probe path.

## Firmware provisioning

The firmware files are NVIDIA-proprietary and are not downloaded or embedded
by the OS. Obtain them from a Linux installation's `linux-firmware` package or
from an NVIDIA driver package converted to the Nouveau layout, then:

```sh
python tools/gsp-firmware.py list <firmware-root>
python tools/gsp-firmware.py validate <firmware-root>
python tools/gsp-firmware.py install --from <firmware-root> --chip ad106 --version 570.144
```

`<firmware-root>` may be a directory containing `nvidia/` or the `nvidia/`
directory itself. `install` defaults to `rootfs/WRLD/firmware`, which the
build packs into the image at `C:\WRLD\firmware\nvidia\...`. Only complete,
structurally valid bundles are copied; existing files are protected unless
`--force` is given.

Alternatively copy files at runtime into `C:\WRLD\firmware\nvidia\...` or
`C:\Linux\lib\firmware\nvidia\...`.

## What still remains for real hardware boot

The following stages are not implemented in this change:

1. **VBIOS ROM parsing** to locate FWSEC/PMU ucode entries.
2. **FWsec secure-boot and FRTS stages** (FRTS carves out WPR2 in VRAM on
   Turing/Ampere/Ada; GA100 skips FRTS).
3. **GSP Falcon reset/select** register sequence and interrupt setup.
4. **SEC2 booter execution** (`booter_load`/`booter_unload` HS boot) and
   mailbox handoff with `GspFwWprMeta`.
5. **GSP-RM initialization RPCs** beyond the registry table: system info,
   static info, RM control/alloc, interrupt table, memory/BAR setup, display
   and 3D engines.
6. **Hopper/Blackwell FSP/FMC flow**.
7. **Physical validation** on real NVIDIA hardware. QEMU has no emulated
   NVIDIA GPU, so only host mocks and synthetic firmware are tested here.

`gsp_boot()` represents the missing hardware stages as `fwsec_frts`,
`falcon_reset`, `sec2_booter_load` and optional `rm_init` hooks on the backend.
Host tests provide mocks for those hooks and verify the complete stage order,
MMIO writes and RPC exchange. The real backend leaves them `NULL`, so
`nouveau=gsp` refuses the boot cleanly instead of writing registers partially,
while `nouveau=gspbootpre` logs the board/layout preflight and the next missing
stage (`FWsec-FRTS`, `GSP Falcon reset/select`, `SEC2 booter load` or
`GSP-RM init RPCs`).

## Testing

```sh
make check-gsp        # build64/gsptest (mocked; synthetic firmware)
make check-all        # includes check-gsp through check-intel
```

The host suite covers chip mapping, ELF/BIN/HS/bootloader parsing and
truncation rejection, lowest-version/chip-fallback loading, DMA/radix3/LIBOS
layout, 535/570 GSP arguments, WPR metadata, queue framing/checksum/wrap/full
conditions, registry RPC contents, RPC transaction success/event skip/timeout/
error paths, boot-stage hook ordering (FWsec/FRTS, Falcon, SEC2 booter, RM init)
and refusal without hooks, dry-run behavior, FB/VGA register decoding, and the
read-only hardware preflight (BOOT/Falcon/FB/VGA reads, layout bounds, missing
hook reporting, no writes). No test in this suite touches real NVIDIA firmware
or hardware.
