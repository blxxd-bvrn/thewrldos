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
| 5. Modeset | `intelgpu=modeset` | Generic modeset core + Gen9 full-pipeline commit: CDCLK, shared DPLL, DDI/transcoder, pipe timing, watermarks and primary plane with register snapshot/rollback (host-tested; physical validation pending) |
| 6. 3D | `intelgpu=3d` | Opt-in minimal VS/PS + 2D-texture Gen9 3D backend (`intelgpu_3d_backend.c` + `intelgpu_3d_eu.c`) selected by `gpu3d.c` when RCS is ready; unsupported draws use CPU fallback |

Options can be combined (`intelgpu=gtt,display` or `intelgpu=all`; later stages
imply GTT); `intelgpu=modeset` is separate and not part of `all`;
`intelgpu=off` declines the adapter. `video=basic`/`basicdisplay` and safe mode
skip the driver entirely. The modeset stage currently commits the current
firmware-compatible mode; other resolutions still need the display-resize
handoff. WRLD Basic Display, the firmware framebuffer and the CPU renderers
remain available throughout.

## Generic modeset core (`modeset.c`)

- EDID 1.3/1.4 base block: header/checksum/version validation, manufacturer,
  product/serial, digital/size, monitor name, range limits, established and
  standard timings, four detailed timing descriptors and preferred mode.
- Standard timing table (640x480 through 3840x2160), mode validation, refresh
  calculation, connector/CRTC/plane state and atomic validation/change planning.
- `ms_atomic_commit` runs driver `check` → `commit` → `rollback` callbacks and
  only replaces the current state after hardware commit succeeds.
- Host tests: `make check-modeset` (also part of `make check-intel`).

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
- Programs the canonical Gen9 page-1 MOCS/L3CC context block at offsets
  `0x600..0x980` (i915 `skl_mocs_table`): `GFX_MOCS_0..63` via `LRI(70,
  POSTED)` (index 0 uncached `0x09`, index 1 PTE `0x30`, index 2 WB `0x3B`,
  index 63 L3-evict `0x37`, the six TR registers in the same LRI) and
  `LNCFCMOCS_0..31` via `LRI(32, POSTED)` (`0x00300010` at index 0,
  `0x00300030` for 1..30, `0x00100030` at 31). The 3D backend encodes MOCS
  index 2 (WB) in its state structures.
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

- **EU/SM3 compiler (`intelgpu_3d_eu.c`)**: parses the SM3 subset
  (MOV/ADD/SUB/MUL/MAD lowered to MUL+ADD/DP3/DP4/RCP/RSQ/EXP/LOG/FRC + DCL/DEF,
  up to 3 VS varying slots, and 2D `TEX`/`TEXL` sampling) into uncompacted
  Align1 Gen9 SIMD8 instructions with the Gen9 hardware opcodes (MOV=1, ADD=64,
  MUL=65, MATH=56, FRC=67, DP3=86, DP4=84, PLN=90, MAD=91, NOP=126, SEND=49),
  VS URB-write and PS render-target-write SEND payloads in g112+, half-pixel
  undo and a PLN varying prolog. `TEX` lowers to a sampler `SEND` (SFID 2,
  SIMD8, BTI `s+1`, sampler `s`) with a `[U,V]` payload and implicit LOD;
  `TEXL` uses `SAMPLE_LOD` with `[LOD,U,V]` taken from the coordinate source's
  swizzled `w`. Responses are staged in a 4-GRF scratch block and copied only
  for the destination writemask. Flow control, malformed tokens, non-2D sampler
  declarations, project/bias TEX control, non-identity sampler swizzles,
  undeclared sampler slots and budget overflows return false without touching
  output.
- **State encoder (`intelgpu_3d_backend.c`)**: RENDER_SURFACE_STATE (BGRA8/RGBA8
  and D32_FLOAT linear), sampled 2D linear texture RENDER_SURFACE_STATE
  (RGBA8 format 199 / BGRA8 format 192, `SurfaceArray=1`, MOCS WB index 2),
  8-entry PS binding table (BTI 0 render target, BTI 1..8 textures), up to 8
  16-byte SAMPLER_STATEs (nearest or bilinear filtering; D3D WRAP/MIRROR/CLAMP/
  BORDER/MIRROR_ONCE mapped to Gen9 TCM with BORDER -> TCM_CLAMP_BORDER), 8
  64-byte-aligned SAMPLER_BORDER_COLOR_STATE slots appended at state offset
  1152 (state layout total 1664 bytes) holding the packed D3D ARGB border as
  four OGL-mode 32-bit RGBA floats, and each border-using sampler's Border
  Color Pointer programmed as that slot's DynamicStateOffset (64B units),
  blend/CC/viewport/scissor memory states, and Gen9 `PIPE_CONTROL`,
  `PIPELINE_SELECT`, `STATE_BASE_ADDRESS`, URB/VF/vertex/index/VS/PS/WM/SF/CLIP/
  SBE/SBE_SWIZ/RASTER/MULTISAMPLE/depth/stencil/drawing-rectangle/pointer/
  constant/`3DPRIMITIVE` packets. `3DSTATE_PS` carries binding-table and sampler
  counts. Draw validation enforces dimensions, pitches, input slots, triangle
  list/strip, uint16 indices, 2D RGBA8/BGRA8 texture dimensions/pitch/addressing
  (D3D modes 1..5 including BORDER on either or both axes), BGRA8/RGBA8 linear
  target, optional D32 depth, cull/color-mask/blend mappings.
- **Self-test**: the first successful backend init runs a deterministic
  `16x16` full-target triangle with a constant SM3 colour and then a second
  draw with a D32 depth write. Both colour and depth readbacks must match the
  expected values within tolerance; only then is the backend marked ready.
  Failure leaves the CPU renderer in charge and records the exact failing
  stage/pixel in diagnostics (`intelgpu=3d`, `3dtest`, `selftest`, `all`).
- **Resident staging cache**: colour (padded pitch), optional depth, VBO, IBO,
  shader code, state/dynamic memory, batch and texture objects (64B-aligned
  staging pitch plus one cacheline tail padding) stay mapped in the GGTT
  and are reused by later draws, growing only when a draw needs more capacity.
  Inputs are still copied per draw and outputs copied back only after the
  persistent executor's fence is observed. On allocation/build failure caller
  buffers stay untouched; on an unconfirmed submit the whole resident set is
  pinned and the backend faults until re-init, so the GPU can never see freed
  pages.
- **Known limitations**: mipmaps/cube/3D textures, SM3 flow control, multiple
  render targets, stencil, MSAA, scissored/sub-viewport optimisations and any
  real-hardware pixel validation remain; per-draw upload/readback is still
  synchronous. Unsupported draws keep the existing CPU fallback.

## Validation

- `make check-intel`: **140 host checks** against the real driver sources with
  mocked PCI/MMIO/GGTT/GMADR/time/allocators, including:
  - 93-ID matching/family names, 64-bit BARs, forcewake timeouts, dead MMIO,
    `intelgpu=off`, safe fallback;
  - GTT geometry GGMS=2/3/0, 64-bit BAR2 sizing, display reservations, zero-PTE
    skip, allocation/free PTE encoding, PTE+GMADR round-trip and cleanup, full
    window, unreadable display, I/O/zero BAR2;
  - display guards (FBC, PSR, power, DBUF, tiling, pending flip, offset,
    scaling, mask/channel, LP), flip write ordering/latch/handoff, firmware
    PTE preservation, timeout rollback and self-test prerequisite;
  - RCS simulator validating the context LRI template, canonical Gen9 page-1
    MOCS/L3CC tables (`GFX_MOCS_0..63`, TR registers, `LNCFCMOCS_0..31`,
    `MI_BATCH_BUFFER_END`), WABB, ring, batch, ELSP four-dword order/descriptor,
    RPCS, completion store and CSB pointer;
    timeout→reset→retry success, reset/GDRST failure wedging, invalid fuses
    and active-execlist refusal; combined `intelgpu=all` ordering.
- `make check-intel` also runs `tools/intelgpu_eutest.c`: **76 checks** for the Gen9
  EU encoder/SM3-subset compiler (exact MOV/ADD/MUL/PLN/SEND encodings with Gen9
  hardware opcodes, VS pass-through and half-pixel undo, URB-write and PS RT-write
  payloads, ALU/DP3/DP4/MAD lowering, PLN varying prolog, TEX/TEXL sampler SEND
  lowering and payload order, sampler metadata, unsupported flow-control/TEX control
  rejection and capacity/malformed-input failures), and `tools/intelgpu_3dtest.c`:
  **290 checks** for the 3D state/backend encoder (command headers/lengths, state-base
  addresses, render-target and texture surface/sampler/binding state, 3DSTATE_PS
  sampler counts, blend/depth/viewport/scissor/packet layouts, shader alignment,
  staged draw validation, textured draw upload/state/batch/cache paths, border
  addressing TCM/sampler pointer/OGL float border-colour state and backend border
  draw path, invalid-texture rejection with untouched caller buffers, capacity/failure
  paths).
  The driver suite also covers the persistent executor's batch fence, incrementing
  markers, reset/retry and wedged paths (140 checks).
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

1. **3D hardware validation and expansion** - validate the MOCS/L3CC context,
   deterministic colour+depth self-test, resident staging cache and textured
   TEX/TEXL and border-colour sampler draws on Gen9 hardware; add mipmaps,
   SM3 flow control, scissor/sub-viewport GPU draws and broader state coverage.
   Unsupported draws stay on the CPU.
2. **Runtime modeset** — CDCLK/PLL/DDI/transcoder/plane/watermark programming,
   sink/EDID/VBT handling and panel power, with firmware rollback.
3. **Physical hardware validation** — confirm forcewake, GGTT/self-test, RCS
   probe/reset, persistent executor, 3D draws and display flip on actual
   Skylake/Kaby Lake/Coffee Lake/Comet Lake machines, then tune platform quirks
   (e.g. display pipe/transcoder variants).
4. **AMD/NVIDIA** remain without bare-metal drivers; WRLD Basic Display is
   still the universal firmware-framebuffer fallback.
