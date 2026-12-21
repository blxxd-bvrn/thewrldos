# Intel Gen9 GPU bring-up (WRLD Basic GPU)

`src/kernel/intelgpu*.c` is the bare-metal physical-GPU backend in THE WRLD OS.
It targets **Intel Gen9 integrated graphics** — Skylake, Kaby Lake, Coffee Lake,
Whiskey Lake, Amber Lake, Comet Lake and Gen9 LP Apollo/Gemini Lake — and is
split into bounded stages. The default boot is still the safe read-only probe;
GTT, command submission and scanout-flip stages are explicit command-line
opt-ins because none of them has been validated on physical Intel hardware yet.

| Stage | Boot option | What it does |
|---|---|---|
| 1. Probe | default (`intelgpu=probe`) | PCI ID match, 16 MiB GTTMMADR BAR0 map, render forcewake, read-only RCS ring diagnostics |
| 2. Global GTT | `intelgpu=gtt` | GGTT geometry, BAR2 sizing/mapping, display-safe reservation, zero-PTE allocation, PTE+GMADR self-test |
| 3. RCS execlist | `intelgpu=submit` | Minimal Gen9 LRC + WABB + ring + batch submission with completion fence, timeout diagnostics, bounded reset and one retry |
| 4. Display | `intelgpu=display` | Read-only display guard probe + same-mode linear primary-plane flip to a WRLD-owned GGTT framebuffer, with rollback |
| 5. 3D | `intelgpu=3d` | Opt-in minimal non-textured VS/PS Gen9 3D backend (`intelgpu_3d_backend.c` + `intelgpu_3d_eu.c`) selected by `gpu3d.c` when RCS is ready; unsupported draws use CPU fallback |

Options can be combined (`intelgpu=gtt,display` or `intelgpu=all`; later stages
imply GTT); `intelgpu=off` declines the adapter. `video=basic`/`basicdisplay`
and safe mode skip the driver entirely. The driver does not change the
resolution or the active mode: WRLD Basic Display, the firmware framebuffer and
the CPU renderers remain available throughout.

## Stage 1 — probe and forcewake

- Matches 93 Gen9 Intel display PCI IDs (exact Linux i915 Gen9 tables, no broad
  class/vendor guess) plus class `03`, vendor `8086`.
- Maps BAR0 `GTTMMADR` (16 MiB; MMIO registers `0..8 MiB`, Global GTT PTE table
  at `+8 MiB`) with `paging_map_mmio()`; 64-bit BARs above 4 GiB work on x64.
- Requests `FORCEWAKE_RENDER_GEN9` (`0x0A278`, kernel bit 0) and waits for a
  stale ack clear, then polls `FORCEWAKE_ACK_RENDER_GEN9` (`0x00D84`) with a
  50 ms tick timeout and hard poll limit; all-ones MMIO fails immediately.
  Releases forcewake afterwards with bounded wait.
- Reads RCS `RING_TAIL/HEAD/START/CTL/MI_MODE/MODE_GEN7` for diagnostics only.
- Any failure claims nothing and leaves `WRLD Basic Display` in charge.

## Stage 2 — display-safe Global GTT (`intelgpu_gtt.c`)

- Reads PCI config `0x50` (GGC/GMCH) GGMS bits: 2/4/8 MiB PTE table = a
  1/2/4 GiB GGTT (1,048,576 8-byte PTEs for 4 GiB). Zero/unsupported GGMS fails.
- Reserves low `[0, 1 MiB)` (WOPCM/page 0), top 18 MiB (GuC/HuC
  `0xFEE00000..4G`, last-page guard) and every active/stale **display plane and
  cursor** surface range read from `PLANE_CTL/SURF/SURFLIVE/SIZE/STRIDE` and
  cursor registers, with one guard page. Tiled/oversized surfaces get a
  conservative 64 MiB reservation. Unreadable (all-ones) display registers fail
  closed before any PTE write.
- Sizes BAR2 (`GMADR`) by temporarily disabling memory decode, writing
  all-ones, reading the mask and restoring the BAR/command — never guessed.
  Aperture prefixes map in 16 MiB `paging_map_mmio()` chunks up to 512 MiB.
- PTE format: `(phys & ~0xFFF) | PRESENT(bit 0)` on Gen9 (no RW/cache bits);
  writes high dword first, low/present dword last, read back every PTE, then
  `GFX_FLSH_CNTL_GEN6` (`0x101008`) = 1 with posting read. Clearing removes
  present first.
- Allocates contiguous runs of **all-zero** PTEs only; never overwrites a
  present/firmware PTE. Backings are normal low kernel RAM
  (`kmalloc_aligned_low`), identity-mapped and coherent, not stolen memory.
- Self-test maps one fresh scratch page into the low mappable window, verifies
  PTE readback, writes/reads through GMADR (with cache writeback/invalidate;
  GMADR does not snoop the CPU cache), then clears the PTE to zero and frees the
  scratch page in all paths.

## Stage 3 — RCS execlist probe (`intelgpu_cmd.c`)

- Guard: refuses if an execlist context is already valid/active, or the GTT
  self-test has not passed. Holds render forcewake throughout.
- Computes RPCS from `GEN8_FUSE2` (`0x9120`) and per-slice `EU_DISABLE`
  (`0x9134+4s`) using Linux's Gen9 SS/EU formula; invalid/all-ones fuses fail.
- Allocates 30 GGTT pages below 512 MiB: 22-page LRC context (PPHWSP page 0,
  `gen9_rcs_offsets` LRI template at `+0x1000` including context control
  `0x000F0009`, ring head/tail/start/ctl, WABB pointer `|3` and offset
  `0x980`, PDPs pointing at a zero dummy PD page, RPCS), 4-page ring
  (`RING_CTL=0x3001`, `RING_TAIL=0x18`), WABB page (exact 3-cacheline Gen9
  workaround batch with `MI_ARB_ON_OFF`, coherent-L3 flush, `PIPE_CONTROL`,
  provoking-vertex LRI and optional pooled-EU block), HWSP page and one
  batch/data/completion page.
- Ring: `MI_ARB_ON_OFF|ENABLE`, `MI_BATCH_BUFFER_START` (GGTT, bit 8 clear),
  `MI_ARB_ON_OFF|DISABLE`. Batch: `MI_STORE_DWORD_IMM_GEN4|GGTT` data marker,
  `PIPE_CONTROL` flushes, `PIPE_CONTROL` 64-bit GGTT completion write
  `0xC0FFEE01`, `MI_BATCH_BUFFER_END`.
- Flushes CPU-written pages, programs `RING_MODE_GEN7` run-list enable,
  clears `STOP_RING`, `RING_HWS_PGA`, masks interrupts/clears EIR, resets CSB
  pointer `0xFFFF0505`, writes the four ELSP dwords in the required order
  (Element1 hi/lo, Element0 hi/lo; descriptor `LRCA | 0x10D`, context ID),
  then polls the completion store (cache-line invalidate each poll) and drains
  the 6-entry MMIO CSB. No interrupts are taken.
- On timeout: captures head/tail/ctl/MI mode/execlist status/EIR/ESR/IPEIR/
  IPEHR/ACTHD/fault registers, runs a bounded RCS reset (`RING_MI_MODE` stop,
  `RING_RESET_CTL` prepare handshake, `GEN6_GDRST=0x941C` render-domain reset
  twice, cancel request, reinitialize mode/HWSP/CSB/GGTT flush), rebuilds all
  GPU pages and retries once with force-restore. If reset or retry fails the
  engine is marked **wedged**, buffers stay pinned and no further submission is
  allowed. Success frees the probe buffers only after CSB retirement.

## Stage 4 — display guard probe + same-mode flip (`intelgpu_display.c`)

Read-only probe requires: big-core Gen9 (Gen9 LP declined), exactly one active
pipe (`TRANSCONF` bit 31) and one active primary plane (plane 1), linear
XRGB8888/XBGR8888 8:8:8 matching the firmware `fb_info` width/height/pitch and
masks, no rotation/offset/position/scaling (`PLANE_SIZE == PIPESRC`), no
decompression/async flip, `PLANE_SURF == PLANE_SURFLIVE`, and live PW1 (and PW2
for pipe B/C) plus DBUF power states on (read only, never requested/toggled).
Active FBC or PSR rejects the path. Gen9 LP display differs and is excluded.

Opt-in flip (`intelgpu=display`, requires GTT self-test passed):

1. Allocates a 256 KiB-aligned WRLD-owned GGTT framebuffer of the exact plane
   size in normal low RAM and copies the current image into it.
2. Writes only `PLANE_SURF` (last/arming write), preserving the saved decrypt
   bit; no `PLANE_CTL`, stride, pipe, transcoder, watermarks, PLL, CDCLK, DDI
   or power-well writes.
3. Waits for `PLANE_SURFLIVE` to show the new GGTT base with a 200 ms bound and
   poll cap. On success redirects `fb_info` to the new RAM buffer, disables WC
   streaming for it, and calls `gfx_refresh_framebuffer()` so WRLD presents
   into the new scanout buffer.
4. On timeout writes the saved `PLANE_SURF` back, waits for the old live base
   (rollback) and frees the new mapping only when rollback is confirmed. If
   rollback is not confirmed, buffers stay pinned and the plane is left
   enabled. A rollback never disables the pipe/plane or clears power wells.

**Full runtime modeset (CDCLK, PLLs, DDI/link training, transcoder, watermarks,
panel power, hotplug, HDMI audio) is not implemented.** Resolution changes
remain unavailable on this adapter.

## Stage 5 — minimal Gen9 3D backend (`intelgpu_3d*.c`)

Selected only with `intelgpu=3d` or `intelgpu=all` and only after the stage-3 RCS
probe succeeded (`gpu3d.c` checks `intelgpu_option_3d()` and calls the backend's
`init`; Gen9 LP and wedged engines are refused).

- **EU/SM3 compiler (`intelgpu_3d_eu.c`)**: parses the non-textured SM3 subset
  (MOV/ADD/SUB/MUL/MAD lowered to MUL+ADD/DP3/DP4/RCP/RSQ/EXP/LOG/FRC + DCL/DEF,
  up to 3 VS varying slots) into uncompacted Align1 Gen9 SIMD8 instructions with
  VS URB-write and PS render-target-write SEND payloads in g112+, half-pixel
  undo and a PLN varying prolog. Textures, flow control, malformed tokens and
  budget overflows return false without touching output.
- **State encoder (`intelgpu_3d_backend.c`)**: RENDER_SURFACE_STATE (BGRA8/RGBA8
  and D32_FLOAT linear), binding tables, sampler/blend/CC/viewport/scissor
  memory states, and Gen9 `PIPE_CONTROL`, `PIPELINE_SELECT`, `STATE_BASE_ADDRESS`,
  URB/VF/vertex/index/VS/PS/WM/SF/CLIP/SBE/SBE_SWIZ/RASTER/MULTISAMPLE/depth/
  stencil/drawing-rectangle/pointer/constant/`3DPRIMITIVE` packets. Draw
  validation enforces dimensions, pitches, input slots, triangle list/strip,
  uint16 indices, no textures, BGRA8/RGBA8 linear target, optional D32 depth,
  cull/color-mask/blend mappings.
- **Draw path**: allocates per-draw GTT staging for colour (padded pitch),
  optional depth, VBO/IBO, shader code, state/dynamic memory and batch; copies
  inputs; compiles shaders before any GTT allocation; fills state; submits via
  `intelgpu_cmd_submit_batch` (persistent 22-page LRC + executor, appended
  `PIPE_CONTROL` fence) and copies staged colour/depth back only after the fence
  is observed. On allocation/build failure objects are freed and caller buffers
  remain untouched; on unconfirmed submit staging objects stay pinned and the
  backend faults until re-init to avoid GPU use-after-free.
- **Known limitations**: RCS MOCS table initialization (index 4 WB) is documented
  but not yet programmed in the context; textures/mipmaps/samplers beyond a
  disabled entry, SM3 flow control, multiple render targets, stencil, MSAA,
  scissored/sub-viewport optimisations and any real-hardware pixel validation
  remain; per-draw staging/readback is synchronous. Unsupported draws keep the
  existing CPU fallback.

## Validation

- `make check-intel`: **118 host checks** against the real driver sources with
  mocked PCI/MMIO/GGTT/GMADR/time/allocators, including:
  - 93-ID matching/family names, 64-bit BARs, forcewake timeouts, dead MMIO,
    `intelgpu=off`, safe fallback;
  - GTT geometry GGMS=2/3/0, 64-bit BAR2 sizing, display reservations, zero-PTE
    skip, allocation/free PTE encoding, PTE+GMADR round-trip and cleanup, full
    window, unreadable display, I/O/zero BAR2;
  - display guards (FBC, PSR, power, DBUF, tiling, pending flip, offset,
    scaling, mask/channel, LP), flip write ordering/latch/handoff, firmware
    PTE preservation, timeout rollback and self-test prerequisite;
  - RCS simulator validating the context LRI template, WABB, ring, batch,
    ELSP four-dword order/descriptor, RPCS, completion store and CSB pointer;
    timeout→reset→retry success, reset/GDRST failure wedging, invalid fuses
    and active-execlist refusal; combined `intelgpu=all` ordering.
- `make check-intel` also runs `tools/intelgpu_eutest.c`: **65 checks** for the Gen9
  EU encoder/SM3-subset compiler (exact MOV/ADD/MUL/PLN/SEND encodings, VS pass-through
  and half-pixel undo, URB-write and PS RT-write payloads, ALU/DP3/DP4/MAD lowering,
  PLN varying prolog, unsupported flow-control/TEX rejection and capacity/malformed-input
  failures), and `tools/intelgpu_3dtest.c`: **223 checks** for the 3D state/backend
  encoder (command headers/lengths, state-base addresses, surface/binding/sampler/blend/
  depth/viewport/scissor/packet layouts, shader alignment, staged draw validation,
  unsupported-draw rejection with untouched caller buffers, capacity/failure paths).
  The driver suite also covers the persistent executor's batch fence, incrementing
  markers, reset/retry and wedged paths (118 checks).
- `build64/svgatest` (in `make check-shaders`): **45 checks** including the
  `video.c` claim/fallback/safe-mode/`video=basic` integration.
- All changed kernel files compile warning-free with kernel flags for x86_64
  and i686.

**No physical Intel hardware validation yet.** QEMU cannot emulate a Gen9
integrated GPU and this build environment has no Intel GPU passthrough. Host
mocks prove command construction, ordering, bounds and fallback logic — not
silicon sequencing, cache coherency, FPU/shader results or real display timing.
Because every mutating/submitting stage is opt-in, the first physical boot can
be done safely with the default probe (`display` and the `intelgpu:` lines in
dmesg), then one opt-in stage at a time.

## Remaining work

1. **3D hardware validation and expansion** — program/validate the RCS MOCS
   table and run a real GPU-rendered triangle/depth/blend self-test on Gen9
   hardware; add a resident/batched resource path instead of per-draw staging
   and readback, plus textures/samplers, SM3 flow control, scissor/sub-viewport
   GPU draws and broader state coverage. Unsupported draws stay on the CPU.
2. **Runtime modeset** — CDCLK/PLL/DDI/transcoder/plane/watermark programming,
   sink/EDID/VBT handling and panel power, with firmware rollback.
3. **Physical hardware validation** — confirm forcewake, GGTT/self-test, RCS
   probe/reset, persistent executor, 3D draws and display flip on actual
   Skylake/Kaby Lake/Coffee Lake/Comet Lake machines, then tune platform quirks
   (e.g. display pipe/transcoder variants).
4. **AMD/NVIDIA** remain without bare-metal drivers; WRLD Basic Display is
   still the universal firmware-framebuffer fallback.
