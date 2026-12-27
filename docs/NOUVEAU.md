# NVIDIA / Nouveau bring-up

This document describes the current NVIDIA bring-up work in THE WRLD OS. It has
three opt-in parts under the shared GPU HAL: a conservative **legacy Nouveau
scanout** stage, a pre-GSP **Pascal VRAM/VMM/PFIFO foundation**, and a **GSP
firmware** adapter. All retain the firmware/Basic Display fallback and fail
closed rather than claiming unsupported acceleration.

## Current status

What exists today:

- **Read-only NVIDIA PCI/BAR0 BOOT0/BOOT1 probe.** For a matching NVIDIA display
  adapter, the driver maps the BAR0 MMIO window and reads the two boot status
  registers (`BOOT0` and `BOOT1`) to identify and log the card and its generation.
  It does not write MMIO registers or PCI configuration space.
- **Diagnostics.** The probe reports the PCI vendor/device ID, matched generation,
  BAR0 base/mapping and the observed BOOT0/BOOT1 values, and exposes a status
  summary for `display`/diagnostic output.
- **Pre-GSP Pascal VRAM/VMM/PFIFO foundation** (`nouveau_mem.c`,
  `nouveau_cmd.c`): opt-in, Pascal GP10x-only (`nouveau=mem|vm|cmd|ring|all`).
  - `mem` discovers contiguous VRAM from PFB registers, rejects mixed/harvested
    layouts, reserves low 64 MiB / high 16 MiB, allocates page-aligned VRAM
    objects and accesses them through the BAR0 `0x700000` instance-memory window
    (with a 2 MiB cross-window read/write self-test).
  - `vm` builds a GP100 49-bit VMM page tree in VRAM using 2 MiB identity pages
    for VRAM and programs BAR1's context object (with wait timeout and previous
    `0x1704` register restore on failure).
  - `cmd`/`ring` allocates channel user/RAMFC/runlist/GPFIFO/push-buffer pages in
    VRAM, fills the gk104/gp100 RAMFC fields and VMM join, programs PFIFO/PBDMA,
    runlist 0 (channel group + channel) and channel control, then submits an
    empty GPFIFO entry self-test. Completion is only accepted when the mocked or
    real PBDMA advances GPFIFO GET to PUT; timeouts mark the channel wedged and
    pin all resident VRAM objects. The HAL does not advertise command/fence
    capability yet: no engine class, copy/clear operation or 3D backend is bound,
    so arbitrary HAL submission stays declined.
- **Host tests.** `make check-nouveau` builds and runs `build64/nouveautest`
  (probe/options/failure paths with mocked PCI/MMIO) and
  `build64/nouveaucoretest` (mocked VRAM window, PFB topology, allocator, VMM
  page-table/join contents, BAR1 rollback, RAMFC/runlist/PBDMA encoding, mocked
  GPFIFO completion/timeout/pinning). Both are also included in
  `make check-intel`.
- **GSP firmware foundation** (`gsp.c`, `gsp_fw.c`, `gsp_nouveau.c`,
  `tools/gsptest.c`, `tools/gsp-firmware.py`): opt-in firmware bundle parsing
  (ELF `.fwimage`/signature and BIN/HS/bootloader descriptors), WPR/radix3/
  LIBOS/shared-queue layout, GSP RPC framing, registry RPC, read-only
  `nouveau=gspdiag` diagnostics and a staged `nouveau=gsp` path. See
  [GSP.md](GSP.md). It loads user-supplied NVIDIA-signed blobs only.
- **Legacy stage** (`nouveau_legacy.c`, `gpu_nouveau.c`): DMA-backed framebuffer
  allocation, conservative PCRTC discovery and same-mode base-address commits
  with rollback for pre-GSP NVIDIA cards. PFIFO is discovered but raw command
  submission is declined without a configured channel/fence. No PLL/link
  training, arbitrary resolution change, 3D or fake fence is claimed.
- **GSP HAL adapter** (`gpu_gsp.c`): exposes DMA-backed memory and the existing
  firmware/RPC preparation/boot status to the shared GPU registry. Display and
  3D are not claimed until the corresponding GSP-RM RPCs are implemented.
  **Nouveau HAL adapter** (`gpu_nouveau.c`) binds when a conservative legacy
  scanout or Pascal memory/channel stage is ready; it advertises scanout/modeset
  only for the legacy stage and does not expose command/fence capabilities until
  an engine class/copy path exists.
- **Safe fallback.** The firmware framebuffer, WRLD Basic Display and all CPU
  renderers remain in charge on every boot.

What does **not** exist yet:

- **Full hardware GSP boot:** VBIOS/FWSEC-FRTS, SEC2 booter execution, GSP
  reset sequencing, GSP-RM init RPCs, and the Hopper/Blackwell FSP/FMC flow are
  not implemented. `nouveau=gsp` prepares the firmware and layout in RAM and
  stops cleanly before any hardware boot stage; `nouveau=gspdiag` is read-only
  (no MMIO writes). No physical NVIDIA validation exists.
- No full MODESET: no display mode programming, PLL/clock/link training, plane commit,
  or runtime resolution change. The legacy stage supports only a same-mode base
  commit with rollback when the PCRTC handshake is recognized.
- No 3D or gaming driver: the Pascal foundation has a host-tested VRAM
  allocator, VMM page-tree builder and minimal PFIFO/GPFIFO channel, but there
  is no engine class binding, copy/clear operation, GPU fault/recovery engine,
  broader memory-object/kind support, shader compiler or 3D backend. The
  channel self-test uses an empty GPFIFO entry and has never run on real
  silicon.
- No reclocking, power management, thermal control or HDMI audio.
- **No physical NVIDIA validation.** Only host mocks have been run. QEMU has no
  emulated NVIDIA GPU that this probe can drive, so neither host tests nor QEMU
  boots prove the probe on real silicon.
- **`nouveau=modeset` on pre-GSP cards** enables only the conservative legacy
  scanout stage. On GSP-required cards it is rejected and `nouveau=gsp` is the
  firmware path instead.

The supported scope of the probe is NVIDIA display-class adapters from **Kepler
through Blackwell**. Older NVIDIA generations and non-display (audio-only) NVIDIA
functions are not claimed.

## Hardware generations

| Generation | Representative families | Probe | Notes |
| --- | --- | --- | --- |
| Kepler | GK104, GK107, GK110, GK208 | Read-only | No firmware load; BOOT0/BOOT1 only |
| Maxwell | GM107, GM204, GM206 | Read-only | Same probe; no engine init |
| Pascal | GP100, GP104, GP106, GP107, GP108 | Read-only + opt-in GP10x VRAM/VMM/PFIFO | Host-mocked memory/channel foundation (`nouveau=mem|vm|cmd`); no engine-class/3D yet, physical validation pending |
| Volta | GV100, GV11B | Read-only | Same probe; no engine init |
| Turing | TU102, TU104, TU106, TU116, TU117 | Read-only | **Requires signed GSP firmware** for any real initialization |
| Ampere | GA100, GA102, GA103, GA104, GA106, GA107 | Read-only | **Requires GSP firmware** |
| Ada Lovelace | AD102, AD103, AD104, AD106, AD107 | Read-only | **Requires GSP firmware**; NVK/nouveau still trails proprietary drivers |
| Blackwell | GB100/GB20x consumer and data-center parts in scope | Read-only | **Requires GSP firmware**; least mature open driver support |

Turing and newer GPUs depend on NVIDIA's signed GSP (GPU System Processor)
firmware to bring up the GPU. The firmware is proprietary, has distribution and
redistribution constraints, and is not present in THE WRLD OS. A BOOT0/BOOT1
read does not require it, but any attempt to initialize engines, load PMU code,
program display, or submit commands does. The GSP foundation in
[GSP.md](GSP.md) covers the driver-side bundle loading, boot layout and RPC
framing for Turing/Ampere/Ada; the signed blobs must be supplied by the user,
and the hardware boot stages (FWSEC/SEC2/VBIOS) are still to be implemented. Kepler through Pascal use older
firmware/PMU schemes and still require substantial proprietary firmware and
engine knowledge for a real driver; they are not a shortcut to 3D support.

## Boot options

The driver is selected with `nouveau=` options in the same way as the other GPU
bring-up drivers.

| Option | Effect |
| --- | --- |
| `nouveau=off` | Decline the adapter completely. Firmware scanout, WRLD Basic Display and CPU rendering remain active. |
| `nouveau=probe` (default) | Read-only PCI match, BAR0 map, and BOOT0/BOOT1 read. No MMIO/config writes. |
| `nouveau=gspdiag` | Loads/validates a user-supplied GSP firmware bundle and prepares the boot layout in RAM, reporting sizes/WPR layout and the read-only hardware preflight. No MMIO writes. |
| `nouveau=gspbootpre` | Read-only GSP hardware preflight (with or without a firmware bundle): reads BOOT0/BOOT1/Falcon/FB/VGA registers, checks the WPR/FRTS layout and prints the next missing stage hook. No MMIO writes, no GPU boot. |
| `nouveau=gsp` | Prepares the layout, logs the preflight and enters the boot-stage runner; the current real backend stops before hardware stages because VBIOS/FWSEC, GSP Falcon reset and SEC2 booter hooks are not implemented, with no GPU MMIO writes. |
| `nouveau=modeset` | **Legacy only.** Enables the conservative same-mode PCRTC scanout stage on pre-GSP cards; rejected for GSP-required cards. No arbitrary mode/clock programming or 3D. |
| `nouveau=mem` | **Pascal GP10x only.** Opt-in VRAM discovery/allocator, reserved scanout-safe head/tail ranges and BAR0-window read/write self-test. Rejected on GSP-required/non-Pascal cards. |
| `nouveau=vm` | Implies `mem`; builds the GP100 49-bit 2 MiB-page VMM tree in VRAM and programs BAR1's context object with timeout/rollback. |
| `nouveau=cmd` / `nouveau=ring` | Implies `mem,vm`; sets up a single Pascal PFIFO/GPFIFO channel, runlist 0 and an empty-GPFIFO GET self-test. Timeout wedges the channel and pins VRAM. |
| `nouveau=all` | `mem,vm,cmd` (does not imply `modeset`, `gsp` or `validate`). |

`video=basic`/`basicdisplay`, safe mode, and the absence of a matching device also
skip the driver. Unknown options must not enable any mutating path.

## Expected logs

Exact values vary with the card and firmware. Typical lines have this shape:

```text
nouveau: 10de:1c82 NVIDIA GP107 [GeForce GTX 1050 Ti] (Pascal): BAR0 0x... mapped, BOOT0=0x... BOOT1=0x...; read-only probe
nouveau: probe complete; firmware scanout unchanged; physical validation not performed
```

With `nouveau=cmd` on a Pascal card (host-mock values shown; physical values will
differ and are not yet validated):

```text
nouveau: ... Pascal VRAM/VMM/PFIFO channel ready (physical validation pending; no 3D backend; firmware display retained)
nouveau: NVIDIA VRAM: total=...M usable=...M live_objects=5 ... selftest=passed; ...
nouveau: NVIDIA VMM: ready=1 root=... leaf_tables=...; NVIDIA VMM ready: ...
nouveau: NVIDIA PFIFO: state=ready ch=0 pbdma=1 put=1 get=1 completed=0 failed_submits=0 pinned=0 selftest=passed; ...
```

With `nouveau=modeset` on a GSP-required card:

```text
nouveau: ... requires the GSP backend; use nouveau=gsp instead of legacy modeset
```

With `nouveau=off`, the driver should be silent or log that it was disabled.
If BAR0 cannot be mapped or the adapter is unsupported, the log states the
failure and leaves the firmware framebuffer in charge. No success log should
claim modeset, 3D, or physical validation.

## Why a from-scratch Nouveau gaming driver is a large project

A working gaming driver is not a small extension of a probe. It requires, at
minimum:

1. **Firmware and boot**: VBIOS parsing, signed GSP firmware loading for Turing+,
   Falcon/PMU initialization, GSP RPC, secure-boot/HS/UCODE handshakes, and
   generation-specific reset and power-up sequences.
2. **Memory management**: VRAM allocation and placement, GART/GTT and page
   tables, BAR1/BAR3 apertures, MMU/TLB invalidation, fault handling, migration,
   and DMA/IOMMU coherency.
3. **Command submission**: FIFO/channel and context setup, pushbuffer formats,
   GPFIFO/semaphore fences, scheduling/preemption, engine reset and recovery,
   and host/guest synchronization.
4. **Shader pipeline**: translating D3D/OpenGL/Vulkan shader programs (including
   SM4/SM5/SM6 DXBC/DXIL or SPIR-V) into each generation's native ISA, with
   register allocation, resource binding, textures, samplers, and constant
   buffers. Every NVIDIA generation changes significant parts of the ISA and
   state model.
5. **Display and modeset**: PLL/clock trees, display engine, connectors, EDID,
   link training, scanout/planes, cursor, hotplug, and rollback safety. Modern
   cards add display microcontroller and GSP coordination.
6. **Power, clocks, and thermals**: PMU/GSP power states, reclocking, fan and
   thermal management, and suspend/resume.
7. **Validation**: very broad silicon coverage, generation quirks, firmware
   version differences, and long-running stability/fault testing.

Each of these is a multi-person, multi-year effort in upstream Linux nouveau/NVK,
and even then modern NVIDIA support is still maturing. THE WRLD OS currently has
the read-only probe, GSP preparation/diagnostics, conservative legacy scanout
and a host-mocked Pascal VRAM/VMM/PFIFO foundation; engine-class submission,
copy/clear, shader compilation and real 3D remain unimplemented and physically
unvalidated.

## Performance expectations

**A claimed 100x speedup is not realistic and has not been achieved.** No GPU
acceleration exists in this path, so the honest comparison today is a read-only
probe against the firmware framebuffer and CPU rendering.

Even mature open-source NVIDIA stacks are not automatically faster than the
proprietary driver. On modern Ada (RTX 40-series) hardware, Linux nouveau/NVK
generally trails NVIDIA's proprietary driver in gaming and compute workloads,
sometimes by a large margin, because of GSP/firmware integration, reclocking,
memory management, shader compiler maturity, and missing optimizations. A new
from-scratch driver should expect the same reality: it starts far behind both.

If the project later pursues measurable acceleration, use an evidence-based
approach:

1. **Baselines first.** Record frame times and FPS (minimum, average, and
   1%/0.1% low), plus CPU time and GPU utilization, for fixed test scenes and
   workloads on the same machine, resolution, settings, and firmware. Keep raw
   logs and run repeated trials. A single demo frame time is not a benchmark.
2. **GPU workload offload.** Measure specific stages separately:
   - command submission (batch construction, channel/fence overhead);
   - memory management (allocation, upload/readback, cache behavior);
   - shader compiler (compile time and generated code quality);
   - draw execution versus CPU fallback.
   Report per-workload speedups only where a real GPU path exists and is
   correctness-checked against the CPU reference.
3. **Reclocking and power management via GSP.** Only after firmware bring-up,
   measure the effect of supported power states and clocks. Without GSP-managed
   clocks, a modern card may run at low/unsafe states and appear far slower; do
   not report performance from an unvalidated clock/power configuration.
4. **Bug-finding checklist.** Before trusting any performance number, verify:
   - no silent fallback to CPU for the measured path;
   - no GPU faults/timeouts/wedges in the kernel log;
   - correct rendered pixels against a known-good reference;
   - stable results across repeated runs and cold/warm boots;
   - the same test on at least one real machine with serial logging;
   - no claimed speedup without before/after command lines and raw measurements.

Do not describe a result as a "100x speedup", or extrapolate from host mocks,
QEMU, or unvalidated hardware.

## Validation and testing checklist

Host tests (mocked PCI/MMIO/VRAM and a mocked channel processor only):

```sh
make check-nouveau     # build64/nouveautest + build64/nouveaucoretest
make check-intel       # includes check-nouveau alongside the other GPU host tests
```

`nouveautest` covers device matching, generation classification,
BOOT0/BOOT1 decoding, BAR0 mapping failures, `nouveau=off`, rejection of
`nouveau=modeset`, and new option/stage gating. `nouveaucoretest` covers PFB
topology/mixed-memory rejection, VRAM allocation/window access, GP100 VMM
PDE/PTE contents and BAR1 rollback, RAMFC/runlist/PBDMA register encoding,
mocked GPFIFO GET completion and timeout/wedge/pinning.

Physical NVIDIA validation for the Pascal foundation is outstanding and must
cover at least: BAR0 instance-window coherency/write ordering, PFB topology and
memory-size decoding on the target GP10x board, BAR1 VMM acceptance, PFIFO/
PBDMA runlist programming, whether an empty GPFIFO entry is accepted as a
scheduler no-op, GPFIFO GET progression, and timeout/fault recovery. QEMU does
not emulate a usable NVIDIA GPU, so host mocks and QEMU boots do not prove any
of these.

Physical NVIDIA testing (not yet performed):

1. Record the machine, GPU model, PCI ID (`lspci -nn`, `10de:xxxx`), VBIOS/firmware
   version, boot method (BIOS/UEFI, Limine/GRUB), and connector.
2. Boot with serial logging and capture the baseline (no option / default probe).
3. Confirm the kernel log shows the read-only probe line with BAR0 and
   BOOT0/BOOT1 values and that the display/firmware framebuffer is unchanged.
4. Confirm `nouveau=off` declines the device and boots normally.
5. Confirm `nouveau=modeset` is explicitly rejected and does not write GPU
   registers or disturb scanout.
6. Repeat over cold/warm boots and at least one Turing-or-newer and one
   Kepler/Maxwell/Pascal card if available.
7. Record results and do not mark physical validation complete without captured
   logs and a recovery path (power-cycle or `nouveau=off`/`video=basic`).

See [VALIDATION.md](VALIDATION.md) for the host/QEMU validation runner and its
three validation levels, and [PHYSICAL_GPU_VALIDATION.md](PHYSICAL_GPU_VALIDATION.md)
for the physical GPU capture methodology and reporting discipline. Those
documents currently focus on Intel Gen9; NVIDIA physical validation requires
its own recorded runs following the same evidence standard. No physical NVIDIA
validation has been completed.
