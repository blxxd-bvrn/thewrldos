# Intel Gen9 GPU bring-up (WRLD Basic GPU, stage 1)

`src/kernel/intelgpu.c` is the first bare-metal physical-GPU backend in the
WRLD Basic GPU approach — an optional vendor driver alongside the universal
WRLD Basic Display firmware-framebuffer fallback.
It targets **Intel Gen9 integrated graphics** — Skylake, Kaby Lake, Coffee Lake,
Whiskey Lake, Amber Lake, Comet Lake, and the Gen9 LP Apollo/Gemini Lake parts —
and is deliberately limited to a safe, verifiable first step. It does **not** make
3D rendering run on the GPU yet; WRLD Basic Display, the firmware framebuffer and
the CPU renderers remain the active display/render paths.

## What stage 1 does

On boot, if the display adapter is the firmware output (`boot_adapter()`), the
driver is not disabled by `video=basic`/`basicdisplay` or safe mode, and the PCI
device matches a table of known Gen9 Intel display IDs:

1. **PCI identification** — vendor `8086`, class `03` (display), and an exact
   device ID from the Gen9 table (93 IDs, grouped by family and GT tier). Unknown
   Intel IDs (for example Gen10/Gen11+) and non-Intel devices are left alone.
2. **BAR0 mapping** — decodes the 64-bit GTTMMADR BAR with `pci_bar64()`, enables
   memory decode and maps 16 MiB with `paging_map_mmio()` (uncached; the x64
   edition supports BARs above 4 GiB). A missing, I/O or unmappable BAR fails
   the probe. `video=basic` and safe mode never reach this point.
3. **Render forcewake** — requests `FORCEWAKE_RENDER_GEN9` (`0x0A278`, kernel
   request bit 0), waits for a stale ack to clear, polls
   `FORCEWAKE_ACK_RENDER_GEN9` (`0x00D84`) with a 50 ms tick timeout and a hard
   poll limit, treats an all-ones read as dead MMIO, and releases the domain
   afterwards (also bounded). A timeout clears only the request this driver
   wrote.
4. **Read-only diagnostics** — while render forcewake is held, reads the RCS
   (`base 0x2000`) `RING_TAIL`, `RING_HEAD`, `RING_START`, `RING_CTL`,
   `RING_MI_MODE` and `RING_MODE_GEN7` registers and logs them.
5. **Claim and report** — on success the device is claimed as `intelgpu`
   (`Intel <family> <GT> graphics (Gen9 bring-up)`), Device Manager explains
   that only MMIO/forcewake are active, and `display` prints the BAR, forcewake
   and ring readback. On any failure the probe logs the reason and the adapter
   is claimed by `WRLD Basic Display` exactly as before.

## What stage 1 deliberately does not do

- No **display-engine writes**, modesets, page flips, hardware cursor or audio
  embedding. The firmware GOP/VESA framebuffer stays live.
- No **GTT PTE writes** (the 8 MiB GTT half at BAR0 + `0x800000` is never
  touched), no **ring register writes**, no batch/context/state submission, no
  GPU resets. Every write is confined to `FORCEWAKE_RENDER_GEN9`; every access
  is confined to the MMIO half below 8 MiB. The host mock enforces both rules.
- No **3D acceleration**: the Intel backend is not registered in `gpu3d.c`, so
  `gpu3d_available()` stays false and all WRLD 3D/OpenGL/Direct3D draws use the
  existing CPU/multi-core paths. Control Panel's GPU accelerator description
  says so when the bring-up driver is active.
- No high-memory or IOMMU/DMA remapping work, no GuC/HuC firmware loading.

## Why this order

Writing a global GTT PTE or submitting an execlist context on a machine whose
firmware display is still scanning out could overwrite a live display mapping
or hang the render engine. This stage proves that the adapter is present, the
MMIO BAR is reachable and the GT wake handshake works, with timeouts at every
wait and no change to state the display or boot depends on. Unsupported or
misbehaving hardware therefore keeps a working screen and CPU renderer.

## Validation

- `make check-intel` runs `tools/intelgputest.c` against the real
  `src/kernel/intelgpu.c` with mocked PCI/MMIO/time: 38 checks cover Gen9 ID
  matching and family names, 64-bit BAR handling, 16 MiB mapping, forcewake
  request/release, stale-ack, missing-ack, dead-MMIO and release timeouts,
  invalid/zero/unmappable BARs, unsupported IDs, diagnostics and the
  “no writes outside `FORCEWAKE_RENDER_GEN9`, no access in the GTT half” rule.
- `build64/svgatest` (included in `make check-shaders`) checks the `video.c`
  integration: an Intel boot adapter is claimed only when the probe succeeds;
  probe failure, safe mode and `video=basic` keep `WRLD Basic Display`.
- The changed kernel files compile warning-free for both editions with the
  kernel flags (`x86_64` and `i686`), and the full dual-edition ISO build
  includes the driver.

**Not validated on physical Intel hardware yet.** QEMU cannot emulate a Gen9
Intel iGPU and the build environment has no passthrough Intel GPU. The host
mock proves sequence, bounds and fallback logic, not silicon behaviour; the
first real-laptop boot should be treated as a bring-up test and its kernel log
(`intelgpu:` lines and `display`) reported.

## Next stages

1. **Display-safe GTT allocation** — read the active plane/cursor surface
   bases, reserve those GGTT ranges, add a scratch page and verify a PTE
   round-trip through GMADR without touching firmware mappings.
2. **Execlist submission** — allocate a GGTT context image (22 pages for
   Gen9 RCS), build the gen9 register-state image including the documented
   workaround batch, submit a no-op `MI_BATCH_BUFFER_END` plus a
   `MI_STORE_DATA_IMM`/fence probe with bounded hang detection and reset.
3. **Runtime display** — CDCLK/DDI/transcoder/plane programming and page
   flips, then move the scanout off the firmware framebuffer.
4. **3D backend** — lower the `shader_gpu`/WRLD 3D SM3 subset to Gen9 EU
   machine code and build the RCS pipeline/surface/depth/sampler state behind
   `gpu3d_backend_t`.
