# AMD GCN / DCE bring-up

This document describes the current AMD GCN1..GCN4 bring-up work in THE WRLD
OS. It is **opt-in and incomplete**. The default boot remains the firmware
framebuffer with CPU rendering. No physical AMD validation has been completed.

## Status

What exists today:

- **Read-only AMD GCN probe.** The driver claims supported AMD/ATI display devices,
  maps BAR5 MMIO and reads registers without writing them. It uses a read-only Poisson
  probe and matches PCI IDs to the expected GCN generation and DCE major version.
- **Opt-in `amdgpu=validate` diagnostics.** Performs additional read-only DCE
  checks and logs/records driver state for inspection: real DCE6/8/10/11 CRTC,
  blanking/sync, plane enable/format/pitch/surface and generic modeset-plan
  validation.
- **Opt-in `amdgpu=modeset` DCE timing/plane commit.** Uses the real DCE6/8/10/11
  register layout (CRTC0 at `0x1B80`, DCP0 at `0x1A00` as AMD dword indices,
  pixel-unit `GRPH_PITCH`, red/blue swap crossbar for XBGR, master-enable and
  blank-data-enable bits, polarity 0=high/1=low) and the firmware framebuffer as
  scanout source. Before committing it snapshots every touched register; on
  failure or rollback it restores the snapshot so the firmware display can
  continue. Only the current firmware mode/surface is re-applied; arbitrary
  resolution changes need the still-missing PLL/DDI/link setup.
- **Opt-in VRAM manager (`amdgpu=mem`).** Reads `CONFIG_MEMSIZE` and
  `MC_VM_FB_LOCATION`, sizes the BAR0 VRAM aperture safely, maps 16 MiB chunks on
  demand, reserves low/top/active-scanout ranges, and allocates page-aligned
  VRAM objects for the GPU. A CPU write/read aperture self-test backs up and
  restores its scratch page. Failures leave VRAM unavailable and the fallback
  active.
- **Opt-in GART/GPUVM (`amdgpu=gtt`).** Allocates a 256 MiB context-0 GART
  8-byte-PTE table in reserved VRAM, programs the GCN GMC TLB/L2/context-0
  registers (with snapshot/rollback on failure), maps low system pages with
  valid|system|readable|writable PTEs and invalidates context 0 after changes.
  A PTE self-test allocates/maps/unmaps/verifies one page.
- **Opt-in GFX command submission (`amdgpu=cmd` or `amdgpu=ring`).** Pure PM4
  encoders for GCN1..GCN4 (`INDIRECT_BUFFER` opcode `0x32` on SI, `0x3F` on
  CIK+, `EVENT_WRITE_EOP` completion fences with the CIK+ dummy+real packet
  workaround) plus a resident VRAM ring (16 KiB), indirect buffer (256 KiB) and
  control page (4 KiB; read-pointer writeback + fence). The CP is halted, ring
  registers are programmed, unhalted and verified by a ring self-test. Each
  submission is complete only when the GPU-written fence marker is observed;
  timeout captures diagnostics, pulses `GRBM_SOFT_RESET`, reinitializes the ring
  and retries once. A failed reset/retry marks the engine wedged and pins all
  resident VRAM objects.
- **Opt-in experimental 3D shader compiler and GPU backend (`amdgpu=3d`).**
  `amdgpu_3d_isa.c` is a bounded SM3-subset compiler with generation-selected
  GCN1/2 (SI, GFX6/7) and GCN3/4 (VI, GFX8) VOP3/SOP/MUBUF/MIMG/EXP/VINTRP
  encoders. `amdgpu_3d_backend.c` builds shader/resource/sampler descriptors,
  colour/depth/raster/viewport/SPI context state and a PM4 draw batch (including
  `PKT3_CONTEXT_CONTROL`, indexed draw, EOP fence via the ring layer), stages
  colour/depth/textures/vertex/index/shader data in resident VRAM, and registers
  `gpu3d_amd_backend` in `gpu3d.c`. The backend only becomes available after a
  real GPU self-test (colour + depth triangle) succeeds; otherwise every draw
  remains on the CPU renderer.
  - Supported SM3 subset: `MOV/ADD/SUB/MUL/MAD/MIN/MAX/DP3/DP4/RCP/RSQ/EXP/LOG/FRC`
    and `TEX/TEXL`, up to two 2D RGBA8/BGRA8 textures (8_8_8_8 UNORM
    colour target, linear-aligned tiling scanned from `GB_TILE_MODE0..31`),
    nearest/bilinear sampling, D3D address modes 1..5 and transparent-black /
    opaque-black / opaque-white border colours.
  - Explicitly rejected (fail closed to CPU): flow control/compare tokens
    (`IFC/ELSE/ENDIF/SLT/SGE`), malformed/truncated/oversized streams, unknown
    constant rows, TEX project/bias controls, more than two textures, unknown
    border colours, out-of-range geometry/depth and unsupported blend states.
  - The batch assumes firmware/default `PA_SC_RASTER_CONFIG` (not reprogrammed)
    and a linear-aligned tile mode for colour/depth/textures; the GCN6-8 depth
    block does not document linear layouts, so the depth self-test may fail
    closed on real hardware. These assumptions, CP microcode behaviour, GART
    coherency and true pixel output are **not physically validated**.
- **GPU HAL adapter.** `gpu_amd.c` exposes VRAM/GART allocations, native PM4
  submission and fence waits through the shared HAL only when the corresponding
  stage is ready; `GPU_CAP_3D`/`GPU_CAP_CPU_READBACK` are advertised only after
  the AMD 3D backend self-test has passed.
- **Host tests.** Mocked-MMIO/memory/PM4 tests cover PCI ID/DCE mapping, probe
  behavior, real DCE6/8/10/11 validation/modeset, register snapshots/rollback,
  VRAM allocation/reservation/self-test, GART PTE map/unmap/self-test, PM4
  encoding, ring setup/submission/fence, timeout reset/retry and wedge/pin.
  `amdgpu_3dtest` checks exact SI/VI instruction encodings, the SM3 compiler
  subset/rejections/linkage, descriptor/state/batch PM4 encoding, linear tile
  scan and the mocked front end (fail-closed gates, staging/readback, submit
  failure pinning).

What does **not** exist yet:

- No GPU-composited 2D/desktop offload; 3D rendering uses the native CPU
  renderer unless `amdgpu=3d` is requested and the GPU self-test passes. The 3D
  path is a minimal subset, not a complete OpenGL/D3D driver.
- No display PLL/CDCLK programming, DDI link training, connector/EDID/DDC
  handling, panel power sequencing or full arbitrary-resolution modeset.
- No physical AMD GCN hardware validation; the CP microcode/ring, GART TLB and
  3D shader/state/draw paths have only been exercised against host mocks.

## Hardware scope

Supported scope is AMD **GCN1 through GCN4** with **DCE6 through DCE11**.
**DCE12 (Vega/Raven) and newer are explicitly rejected for display/modeset**
because the register layout and display programming model differ and have not
been implemented or tested. The PCI table still recognizes those IDs for
read-only probe/GCN/DCE reporting.

Unsupported or unknown AMD display devices fall back to the firmware framebuffer
with CPU rendering. Intel GPUs are handled by the separate Intel Gen9 bring-up
driver; the two drivers do not overlap.

## Boot options

The AMD driver is selected with `amdgpu=` options, in the same way as the other
GPU bring-up driver. Multiple values may be comma-separated.

| Option | Effect |
| --- | --- |
| `amdgpu=off` | Disable the AMD driver completely. Firmware scanout and CPU rendering remain in use. |
| `amdgpu=probe` (default behavior) | Read-only BAR5 probe and PCI ID/DCE identification. No register writes. |
| `amdgpu=validate` | Read-only DCE diagnostics on top of the probe. No register writes, allocation or modeset. |
| `amdgpu=modeset` | Experimental DCE same-mode timing/primary-plane commit reusing the firmware framebuffer, with snapshot and rollback. |
| `amdgpu=mem` | Opt-in VRAM probe/allocation stage with reserved scanout range and CPU aperture self-test. |
| `amdgpu=gtt` | Implies `mem`; additionally initializes GART/GPUVM context 0 and its PTE table in VRAM. |
| `amdgpu=cmd` / `amdgpu=ring` | Implies `mem`; additionally initializes the GCN GFX ring and runs the PM4 self-test. |
| `amdgpu=3d` | Implies `probe,mem,cmd`; additionally requests the experimental GCN SM3 compiler/3D backend and runs its GPU colour+depth self-test during GPU HAL init. Failure leaves the CPU renderer active. |
| `amdgpu=all` | `mem,gtt,cmd,validate` (does not imply the experimental `modeset` or `3d`). |

The default (no option, or probe only) is intentionally conservative: probe and
diagnostics may be run first, while memory/command/modeset stages require an
explicit opt-in. A failed memory probe skips GART/command stages; every stage
fails closed and leaves CPU/Basic Display fallback active.

## Troubleshooting

- **No display change with `amdgpu=modeset`:** mode setting is experimental and
  same-mode only. Check the kernel log/validation output for the DCE version and
  the rollback message. If the commit failed, the snapshot should have restored
  the firmware state; a reboot returns to the default firmware framebuffer path.
- **`amdgpu=mem`/`gtt`/`cmd` fails:** check the `AMD VRAM:`, `AMD GART:` and
  `AMD CMD:` diagnostic lines. Common causes are unreadable GMC/scanout
  registers, BAR0 sizing failure, insufficient usable VRAM, or a CP that does
  not execute the ring self-test. The path leaves the firmware display and CPU
  fallback in charge.
- **Black screen or corruption:** boot with `amdgpu=off` to bypass the driver
  entirely. There is no 3D acceleration or PLL/link reconfiguration in this
  path, so unexpected output usually indicates an unsupported DCE layout or a
  register commit that did not complete.
- **DCE12 or newer device:** the driver reports it as unsupported and leaves the
  firmware framebuffer active. This is expected.
- **`amdgpu=3d` stays on CPU fallback:** inspect the `AMD 3D:` and `AMD 3D
  self-test:` lines from the GPU HAL diagnostics. A missing linear-aligned
  `GB_TILE_MODE` entry, unsupported DCE12/Vega, missing VRAM/ring stage, failed
  self-test, shader subset rejection or a submit timeout all keep CPU rendering
  active (and pin staging VRAM after an unconfirmed submit). This is expected
  until physical validation is complete.
- **Collect diagnostics:** boot with `amdgpu=validate` (or `amdgpu=all`) and
  inspect the driver's status output and kernel log before trying
  `amdgpu=modeset`.

## Host tests

Build and run the mocked host tests:

```sh
make check-amd          # AMD probe + DCE + VRAM/GART/PM4 tests
make check-intel        # includes the AMD host tests alongside Intel/modeset tests
make check-shaders      # includes the AMD host tests in the broader shader/hardware list
```

The test binaries are `build64/amdgputest` (34 checks),
`build64/amdgpu_dcetest` (41 checks, DCE6/8/10/11),
`build64/amdgpu_coretest` (89 checks, VRAM/GART/PM4/ring/reset/wedge) and
`build64/amdgpu_3dtest` (117 checks, GCN1-4 shader encodings/compiler/3D
state/PM4 and mocked backend front end). `amdgpu_coretest` is linked `-no-pie`
so its static low-address GART backing mock remains below the 1 TiB DMA limit
on PIE-default toolchains.
Passing these tests validates host-side logic with mocked hardware only; it
does **not** constitute physical AMD hardware validation.

## Validation caveat

Physical AMD GCN validation has not been completed. The probe, diagnostics,
DCE modeset, VRAM/GART manager, PM4 ring and experimental 3D shader/state/draw
stages have only been exercised through host tests with mocked MMIO/memory and,
where applicable, emulator testing. Treat `amdgpu=modeset`, `gtt`, `cmd` and
`3d` as experimental and expect to boot with `amdgpu=off` if a machine
misbehaves.
