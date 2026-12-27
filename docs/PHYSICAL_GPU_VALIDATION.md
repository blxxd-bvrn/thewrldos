# Physical GPU Validation: Intel Gen9 Modeset

This document describes how to validate the Intel Gen9 display/modeset path
on real hardware. The path is host-tested with mocked MMIO only.

**Status: no physical validation has been completed yet.** Nothing in this
repository, the `intelgpu=validate` option, or the host test suite proves that
the driver works on a physical GPU. The validation boot option is a read-only
diagnostic, not a certification. It never claims that physical validation
passed.

## Hardware scope

Covered (supported IDs in `src/kernel/intelgpu.c`):

- Intel Gen9 Skylake (GT1/GT2/GT3/GT4)
- Intel Kaby Lake and Amber Lake
- Intel Coffee Lake and Whiskey Lake
- Intel Comet Lake

Not covered yet:

- Intel Gen9 LP (Apollo Lake, Gemini Lake). These parts are recognized by the
  probe stage, but modeset and validation are intentionally rejected with a
  `Gen9 LP` status message.
- Gen10/Gen11 and newer, or any non-Intel GPU. The driver does not claim them.

The active display path assumes a single active pipe, a single active
transcoder, and DDI A-E (eDP on DDI A, DP on the others), with a 32-bit XRGB
linear primary plane matching the firmware framebuffer resolution.

## Required test machine and capture setup

- A physical Intel Gen9 machine from the scope above with integrated graphics
  enabled in firmware (no discrete-only / hybrid mux-only configuration).
- A working firmware framebuffer at boot (the mode must be one of the
  supported 60 Hz timings, e.g. 1920x1080, 1280x720, or 1024x768).
- A serial console (or equivalent persistent text capture) connected and
  logging kernel messages, so panic/rollback output is not lost when the
  screen goes blank.
- A camera or second machine/screen capture to record the physical panel
  output before, during, and after the test.
- A known-good recovery method: ability to power-cycle/clear CMOS and boot
  with `intelgpu=off` or without the option if the display is disturbed.
- Record the machine model, GPU PCI ID (`lspci -nn` or the driver's
  `8086:xxxx` log), firmware version, panel/connector (eDP/DP), and the
  firmware-selected mode before testing.

## Boot steps

### 1. Baseline (no option)

1. Boot THE WRLD OS normally (or with `intelgpu=probe`).
2. Confirm the baseline log line reports the GPU, BAR0, render forcewake and
   firmware scanout left active.
3. Capture a photo/screenshot of the working display.

### 2. Read-only validation: `intelgpu=validate`

1. Add `intelgpu=validate` to the kernel command line in the bootloader entry
   (GRUB/Limine). It may be combined with commas, e.g.
   `intelgpu=probe,gtt,validate`.
2. Boot the machine and capture the full serial log and display state.
3. Confirm the log contains:
   - the stage-1 probe and forcewake line;
   - GTT probe/self-test lines (validation implies the GTT stage);
   - three `intelgpu: validate:` snapshot lines;
   - a final `intelgpu: validate: pipe ...` status line ending in
     `read-only, physical validation not performed`.
4. Confirm the screen is unchanged from the baseline. This option must only
   read display/clock registers; it must not program CDCLK, DPLL, DDI,
   transcoder, pipe, watermark, or plane registers.

### 3. Modeset commit: `intelgpu=modeset`

1. Only after the read-only validation captures the expected topology, change
   the boot option to `intelgpu=modeset` (or `intelgpu=gtt,modeset`).
2. Boot with serial logging active and record the screen continuously.
3. Expected success log line:

   `intelgpu: modeset: 1920x1080@60 on pipe A/trans A/DDI A, pclk 148500 kHz, CDCLK 337500 kHz, DPLL1, framebuffer XXXXXXXX; active`

   The exact mode, pipe, transcoder, DDI, clocks, and framebuffer address will
   vary with the machine and firmware mode.
4. Verify the panel still shows the desktop and that the WRLD framebuffer is
   being scanned out.
5. On failure the driver restores every snapshotted register and logs:

   `intelgpu: modeset: commit failed on pipe X/trans X/DDI X mode ...: <reason>; firmware scanout restored`

   Reasons may include guard failures (`display power well 1 is off`,
   `DBUF power state is off`), clock calculation failures, or timeout details
   such as `transcoder X did not enable (TRANS_CONF=...)` or
   `plane X did not latch framebuffer (SURFLIVE=... want=...)`.

## Test matrix

| Case | Boot option / action | What to record |
| --- | --- | --- |
| Boot baseline | no option / `intelgpu=probe` | PCI ID, firmware mode, baseline screen photo |
| Read-only validation | `intelgpu=validate` | Full serial log, snapshot values, guard/clock results, unchanged screen |
| Comma parsing | `intelgpu=probe,gtt,validate` | Validation still runs and remains read-only |
| Commit current mode | `intelgpu=modeset` | Success log, CDCLK/DPLL/DDI/transcoder/plane values, panel output |
| Forced failure / rollback | Temporarily force an unsupported/failed path (e.g. mode mismatch or mocked-only fault injection is not available on hardware; use a boot where the target mode differs from the firmware framebuffer or a guarded power state) | `commit failed` log, every touched register restored, firmware scanout visible |
| Repeated boots | Alternate `validate` and `modeset` over at least 5 power cycles | No hangs, no display corruption, stable success/failure logs |
| Different resolutions later | Change firmware mode, then rerun every case above | Mode/pclk in logs, clock plan (`CDCLK sel`, `DPLL cfg1/cfg2`) and panel output |

For the failure/rollback row, do not alter kernel code on the test machine;
use the existing natural failure paths (for example a mode mismatch or a
machine with a power-well guard condition) and record the result. If a forced
failure cannot be produced safely on hardware, mark the row untested.

## Expected log lines

Examples (values vary by hardware):

```text
intelgpu: 8086:1916 Intel Skylake GT2: BAR0 ... mapped, render forcewake ack=00000001 ..., RCS ring ...
intelgpu: Intel GTT: ...; selftest passed
intelgpu: validate: pipe=A trans=A DDI=A eDP mode=1920x1080@60 pclk=148500 kHz; TRANS_CONF=... TRANS_DDI_CTL=... ...
intelgpu: validate: timing HTOTAL=... HBLANK=... HSYNC=... VTOTAL=... VBLANK=... VSYNC=... PIPESRC=... PIPEMISC=...; DSP CTL=... STRIDE=... SIZE=... SURF=... LIVE=...; WM ...
intelgpu: validate: guards PW1=on PW2=on DBUF=on FBC=off PSR=off; DPLL_CTRL1=... DPLL_CTRL2=...; clock pclk=148500 cdclk=337500 sel=0 pll=1 cfg1=... cfg2=... calc=consistent; read-only checks consistent; physical validation not performed
intelgpu: validate: pipe A trans A DDI A eDP, mode 1920x1080@60 (pclk 148500 kHz), CDCLK 337500 kHz sel 0, DPLL1 cfg1=... cfg2=...; guards ok; clock plan ok; read-only, physical validation not performed
```

If the intent is only to inspect registers, stop after the `validate` run. It is
expected to report `read-only checks need attention` when a guard or clock
calculation does not match; that is diagnostic information, not a pass.

## Reporting failures

Open an issue or report with:

1. Machine model, CPU/GPU generation, and PCI ID (`8086:xxxx`).
2. Firmware/BIOS version and boot method (GRUB/Limine, BIOS/UEFI).
3. Full serial log from the failed boot, including the three `validate:`
   snapshot lines or the complete `modeset: commit failed` line.
4. Whether the option was `validate`, `modeset`, or comma-combined.
5. Firmware mode and connector type (eDP/DP), resolution and refresh rate.
6. Photos of the display before and after, including the rollback state.
7. For failures, whether the machine recovered by itself and whether firmware
   scanout returned without a power cycle.

Do not report a result as "physically validated" based only on the host test
suite or on the read-only validation log.

## AMD GCN1-4 3D backend validation (pending)

`amdgpu=3d` (GCN1-4 / DCE6-11, excluding DCE12/Vega) selects the experimental
GCN SM3-subset compiler and minimal 3D backend. It has been exercised only with
host mocks (`build64/amdgpu_3dtest`, included in `make check-amd`). QEMU cannot
emulate a real AMD GCN integrated GPU. Until a physical machine is tested and
recorded, treat the following as **outstanding** rather than validated:

- exact SI/VI VOP/SOP/MUBUF/MIMG/EXP/VINTRP encodings against a real GCN1-4
  shader assembler/disassembler;
- GPU colour+depth self-test result, depth readback with the linear-aligned
  tile mode assumption (the GCN6-8 DB does not document linear layouts, so this
  may fail closed), `PA_SC_RASTER_CONFIG`/firmware-default state assumptions and
  CP microcode/ring execution of the 3D PM4 batch;
- VRAM/GART coherency, fence completion, timeout/reset/wedge pinning and
  per-draw CPU fallback on unsupported SM3/state/texture cases;
- visual pixel correctness for blending, depth test/write, BGRA/RGBA targets,
  textures, samplers, culling and viewport/scissor state.

Required evidence before claiming physical validation: machine/GPU PCI ID,
firmware/BIOS version, kernel log containing the `AMD 3D:` diagnostics and
`AMD 3D self-test PASSED` line, serial/photo capture of a rendered test frame,
and the same run with `amdgpu=off` as the CPU/Basic Display baseline.
`amdgpu=3d` must leave CPU rendering active whenever the self-test or any later
submit fails; a failed self-test is a valid fail-closed result, not a pass.

## NVIDIA Pascal GP10x memory/PFIFO foundation validation (pending)

`nouveau=mem`, `nouveau=vm` and `nouveau=cmd`/`ring` target pre-GSP Pascal GP10x
only; `nouveau=all` enables `mem,vm,cmd`. They have been exercised only against
host mocks (`build64/nouveaucoretest`, part of `make check-nouveau`). QEMU does
not emulate a usable NVIDIA GPU. Treat the following as **outstanding**:

- PFB topology/FBPA size decoding and rejection of mixed layouts on the target
  GP10x board;
- BAR0 `0x700000` instance-memory window ordering/coherency for page tables and
  channel memory;
- GP100 49-bit VMM page-tree entry layout, BAR1 `0x1704` commit and busy-wait
  behavior;
- gk104/gp100 RAMFC fields, PBDMA/runlist programming, channel kick and whether
  an empty (zero-length) GPFIFO entry is accepted as a scheduler no-op;
- GET-pointer advancement, timeout/wedge/pinning behavior and recovery after a
  channel fault (no GPU reset path exists yet);
- engine-class binding, copy/clear operations and 3D (not implemented).

Required evidence before claiming physical validation: machine/GPU PCI ID
(`10de:xxxx`), VBIOS/firmware version, serial log showing the `NVIDIA VRAM:`,
`NVIDIA VMM:` and `NVIDIA PFIFO:` diagnostics and a failed-closed or passed
self-test, plus a baseline `nouveau=off` boot proving firmware display and CPU
fallback remain intact. A timed-out self-test with pinned VRAM is an expected
fail-closed outcome, not a pass.

For Turing/Ampere/Ada (GSP-required) cards, start with the **read-only** hardware
preflight (`gpuval verbose nouveau=gspbootpre`, or the **NVIDIA - GSP hardware
preflight (read-only)** boot-menu entry). It reads BOOT0/BOOT1, Falcon, FB and
VGA-workspace registers, checks the prepared WPR/FRTS layout and logs the next
missing stage hook (`FWsec-FRTS`, `GSP Falcon reset/select`, `SEC2 booter load`
or `GSP-RM init RPCs`) without writing MMIO or booting the GPU. A supplied
NVIDIA-signed firmware bundle can then be validated with `nouveau=gspdiag`;
`nouveau=gsp` still stops cleanly before hardware boot until those hooks are
implemented. Read-only probe/preflight logs are not 3D validation.

## Paravirtual virgl / VirtIO GPU 3D validation status

`gpu3d_virgl.c` is host-tested through a mocked virtio-gpu transport
(`build64/virgltest`, included in `make check-shaders`). In addition, real
host virglrenderer validation was completed on 2026-12-27 using QEMU 11.1.4
`-device virtio-vga-gl -display egl-headless,gl=on` and Mesa3D 26.3.3 x64 EGL
DLLs on the host `PATH`:

- `GALLIUM_DRIVER=d3d12`, `GL_RENDERER` `D3D12 (NVIDIA GeForce RTX 4060 Ti)`:
  real host GPU rendering through Mesa D3D12 and virglrenderer;
- `GALLIUM_DRIVER=llvmpipe`: Mesa llvmpipe software host GL.

Results on both hosts:
- `gpuverify.exe` (committed SM4/SM5 textured/lit/depth-tested cube verifier):
  36 checks passed; 8 GPU draws, 0 CPU draws; 0/19200 bad pixels; worst
  `mean_x1000` 21 (d3d12) / 6 (llvmpipe).
- Full-screen D3D10 sampler/depth harness: point and linear filters with
  wrap/mirror/clamp/border address modes, RGBA border colour
  `(1.0, 0.25, 0.5, 0.75)` including alpha, `TEX` and `TXL`, and D32_FLOAT
  depth readback. Point and TXL were bit-exact; linear differed by at most
  1 LSB due to filtering rounding; depth readback matched exactly (centre
  `0.503906`, error 0) and colour readback matched with non-trivial alpha.

This run found and fixed the GL front-face winding inversion (D3D y-down
viewports versus GL y-up window coordinates) and serialized shared virtio-gpu
control-queue transactions against concurrent display transfers.

Still outstanding for virgl: mipmaps, cube/3D textures, scissored/sub-viewport
GPU draws, performance, and broader state coverage. These paravirtual results
are real host GL/virglrenderer execution, not validation of a physical guest
GPU driver; physical Intel/AMD/NVIDIA validation remains outstanding.
VMware SVGA3D validation (README) used VMware Workstation's host renderer, not
a physical guest GPU driver.
