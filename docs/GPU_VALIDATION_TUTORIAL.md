# GPU Validation Tutorial

This is a practical walkthrough for validating the GPU paths in THE WRLD OS, from
host-side unit tests up to real hardware. There are four different things you can
validate; **they prove different things and must not be confused**:

| Goal | What runs | What it proves |
| --- | --- | --- |
| Host tests | `make check-*` on the build host | Shader translation, register/command encoding, mocks, fallback logic |
| Basic emulated boot | `tools/validate.py` with `-vga std` | The ISO boots and the firmware framebuffer / WRLD Basic Display works |
| Real host GL (virgl) | `tools/validate_virgl.py` with `virtio-vga-gl` | Real virglrenderer + host OpenGL renders the guest's 3D draws; pixels are compared |
| Physical GPU | A real machine plus vendor boot options | Actual silicon behavior of the native bring-up drivers (mostly still pending) |

Read [VALIDATION.md](VALIDATION.md) and [PHYSICAL_GPU_VALIDATION.md](PHYSICAL_GPU_VALIDATION.md)
for the complete status. In particular:

- **Real host virgl validation is working** (QEMU `virtio-vga-gl` + host Mesa).
  It validates the paravirtual GPU path, not a physical Intel/AMD/NVIDIA guest driver.
- **Physical Intel Gen9, AMD GCN1-4 and NVIDIA Pascal validation is outstanding.**
  The native drivers have opt-in diagnostic and bring-up stages; follow the
  read-only-first procedure below and treat fail-closed fallback as a valid
  diagnostic result, not a pass.
- **VMware SVGA3D** is the legacy paravirtual path tested in VMware Workstation 15
  with virtual hardware 7. Modern guest-backed-object SVGA3D is not implemented.

---

## 1. Host tests (no hardware required)

Run these from a Linux/WSL/MSYS-style environment with `make` and `gcc` (the Windows
build VM is one such environment):

```sh
make check-shaders      # shader CPU/D3D tests + virgltest + svgatest + AMD/Intel host tests
make check-intel        # Intel, modeset, GPU inventory, Nouveau, GSP, AMD mocks
make check-amd          # AMD probe + DCE + VRAM/GART/PM4 + 3D backend mocks
make check-nouveau      # NVIDIA read-only probe + Pascal memory/channel mocks
make check-gsp          # GSP firmware/layout/RPC tests
make check-modeset      # generic modeset core
```

Each suite prints a summary such as `virgl host tests: passed (101 checks)` or
`... checks, N failures` and exits nonzero on failure. Useful individual binaries
built by these targets include:

- `build64/virgltest` — SM3-to-TGSI translation, flow control, sampler state,
  rasterizer/front-face encoding, command streams, readback row swapping, mocked
  virtio-gpu transport and fail-closed rejection.
- `build64/d3d10test`, `build64/shadergputest`, `build64/shadertest` — D3D10 CPU/GPU
  lowering, shader interpreter/compiler and D3D10 GPU-path fallback.
- `build64/svgatest` — legacy SVGA3D transport and WRLD Basic Display integration.
- `build64/intelgputest`, `build64/intelgpu_eutest`, `build64/intelgpu_3dtest`,
  `build64/gpudetecttest`, `build64/gpuvaltest` — Intel/modeset/inventory/report logic.
- `build64/amdgputest`, `build64/amdgpu_dcetest`, `build64/amdgpu_coretest`,
  `build64/amdgpu_3dtest` — AMD probe/DCE/memory/ring/3D logic.
- `build64/nouveautest`, `build64/nouveaucoretest`, `build64/gsptest` — NVIDIA
  probe, Pascal memory/channel and GSP validation logic.

`python tools/validate.py --skip-qemu` runs a subset of these and writes a
Markdown report.

**Result meaning:** a host pass proves the code and fail-closed paths under mocks.
It does **not** prove real GPU execution.

---

## 2. Emulated boot and display smoke test

This checks the ISO boots under QEMU and that a firmware framebuffer/display exists.
It uses `-vga std`, so there is no virgl 3D acceleration on this path.

```sh
python tools/validate.py --iso wrldos64.iso --mode quick \
    --report build64/validation-report.md
```

Options and details are in [VALIDATION.md](VALIDATION.md#qemu-validation-runner).
The runner writes `build64/validation-report.md`, a serial log and a screenshot.
On this path `gpuverify.exe` normally has no GPU backend and must not be reported
as a GPU pass.

---

## 3. Real virgl 3D validation (recommended for 3D inside a VM)

This is the end-to-end GPU pixel test for the VirtIO GPU virgl path. The guest runs
the committed `C:\Samples\gpuverify.exe` (SM4 and SM5 textured, lit, depth-tested
cubes); it compares actual GPU readbacks against a forced-CPU reference at four
poses, requires real GPU draw counts, and prints 36 checks to `OutputDebugString`,
which the serial log captures.

### Prerequisites

- QEMU 11.1.4 from the test kit (`D:\WRLD OS build VM\qemu\qemu-system-x86_64.exe`
  in the standard Windows setup) with `virtio-vga-gl` and EGL support.
- A host EGL/GL implementation. On Windows, QEMU's GL display backends need
  Mesa3D x64 `libEGL.dll` / `libGLESv2.dll` (for example Mesa3D 26.3.3 from
  mesa-dist-win). Without them, QEMU aborts at startup.
- A built ISO (`wrldos64.iso`) and Python 3. Pillow is not needed for this
  runner (it uses serial output, not QEMU `screendump`; `screendump` returns
  "no surface" under `virtio-vga-gl` GL scanout).

### One-command runner (Windows PowerShell)

The runner prepends the Mesa directory to `PATH`, sets `GALLIUM_DRIVER`, boots
QEMU headlessly with `-vga none -device virtio-vga-gl -display egl-headless,gl=on`,
opens the guest Command Prompt over QMP, types the sample command, waits for the
result and writes a Markdown report plus serial/QEMU logs.

```powershell
# Real host GPU through Mesa's D3D12 backend (tested on RTX 4060 Ti)
python tools\validate_virgl.py --iso wrldos64.iso `
    --kit-dir "D:\WRLD OS build VM" `
    --mesa-dir "C:\path\to\mesa3d\ext\x64" `
    --driver d3d12 `
    --report build64/gpu-virgl-d3d12.md

# Software host GL fallback for reproducible CI-style runs
python tools\validate_virgl.py --iso wrldos64.iso `
    --kit-dir "D:\WRLD OS build VM" `
    --mesa-dir "C:\path\to\mesa3d\ext\x64" `
    --driver llvmpipe `
    --report build64/gpu-virgl-llvmpipe.md
```

On Linux, use the QEMU binary directly and `--driver auto` to let Mesa pick the
host GPU driver (pass `--driver llvmpipe` to force software GL):

```sh
python3 tools/validate_virgl.py --iso wrldos64.iso \
    --qemu "$(command -v qemu-system-x86_64)" --kit-dir "" \
    --mesa-dir "" --driver auto --report build64/gpu-virgl-host.md
```

Useful options:

- `--command "gpuverify.exe"` — guest command to type (default). Other samples:
  `--command "d3d10cube.exe --bench"` with
  `--pass-regex "D3D10BENCH model=4 .*gpu_draws=1 cpu_draws=0"`, or
  `--command "shaderprobe.exe"` with a matching `--pass-regex`.
- `--icon-x` / `--icon-y` — desktop Command Prompt icon coordinates (default
  `40,327`, matching the 1024x768 Limine desktop). Adjust if your desktop layout
  differs.
- `--timeout` — seconds to wait for the sample after launching it (default 150).
- `--report` — Markdown report path; the serial log and QEMU stderr log are written
  next to it.

Exit status is `0` only when the pass pattern appears and no failure pattern
(`GPUVERIFY FAILED`, `EXCEPTION`, `PAGE_FAULT`, virtio-gpu transfer/flush or
submit rejection) appears.

### Boot-menu shortcut (no Command Prompt needed)

The Limine and GRUB menus include a **GPU Validation** submenu with these
ready-made entries:

- **GPU 3D verifier (auto-run GPUVERIFY at logon)** — boots with `gpuverify`;
  after you press Enter/Space at the welcome screen, the desktop starts and
  `C:\Samples\gpuverify.exe` runs automatically. Its `GPUVERIFY` results appear
  in the serial log (`-serial file:...` or a serial console).
- **GPU 3D verifier with CPU/GPU windows** — boots with `gpuverify=show`, which
  opens the CPU and GPU result windows while still logging the results.

This works for QEMU `virtio-vga-gl`, VMware SVGA3D and any other supported
paravirtual 3D backend. It does not replace the serial-log check: a real pass must
still show `GPUVERIFY passed 36 checks` with GPU draws and zero CPU draws.

### Manual equivalent

If you prefer to drive the VM yourself:

1. Set the host environment (PowerShell):

   ```powershell
   $mesa = "C:\path\to\mesa3d\ext\x64"
   $env:PATH = "$mesa;$env:PATH"
   $env:GALLIUM_DRIVER = "d3d12"   # or "llvmpipe" with $env:LIBGL_ALWAYS_SOFTWARE = "1"
   ```

2. Start QEMU with virtio-vga-gl and a serial log:

   ```powershell
   & "D:\WRLD OS build VM\qemu\qemu-system-x86_64.exe" `
       -L "D:\WRLD OS build VM\qemu\share" `
       -m 2048 -accel tcg,thread=multi -nic none -boot d -cdrom wrldos64.iso `
       -vga none -device virtio-vga-gl -display egl-headless,gl=on `
       -serial file:build64\virgl-serial.log -no-reboot `
       -qmp tcp:127.0.0.1:4444,server,nowait
   ```

   For an interactive window, replace `-display egl-headless,gl=on` with a GL
   display backend supported by your QEMU build (for example `-display gtk,gl=on`
   or `-display sdl,gl=on`) with the Mesa directory still on `PATH`. With
   `egl-headless` there is no visible window; drive it with QMP input events or
   use `tools/validate_virgl.py`.

3. In the guest desktop open **Command Prompt** and run:

   ```text
   gpuverify.exe
   ```

   `C:\Samples` is on `PATH`, so the bare name works. In WRLD's Command Prompt
   use forward slashes if you type a full path: `C:/Samples/gpuverify.exe`.
   `gpuverify.exe --show` also displays the CPU and GPU render windows.

4. Read `build64\virgl-serial.log`. A passing run contains:

   ```text
   virtio-gpu: modern transport, control queue ..., virgl advertised
   gpu: VirtIO GPU virgl 3D context ready (host virglrenderer)
   w32: d3d10: GPU draw path active (VirtIO GPU virgl 3D), fenced readback
   OutputDebugString: GPUVERIFY SM4 pose=0 mean_x1000=... bad_pixels=0/19200 backend=VirtIO GPU virgl 3D
   ...
   OutputDebugString: GPUVERIFY SM5 pose=3 mean_x1000=... bad_pixels=0/19200 backend=VirtIO GPU virgl 3D
   OutputDebugString: GPUVERIFY passed 36 checks
   task: pid ... 'gpuverify.exe' exited (0)
   ```

   The verifier requires `mean_x1000 <= 2000`, at most 2% of pixels with any RGB
   channel error > 24/255, and `gpu_count == pose + 1` with `cpu_count == 0` for
   every pose. The recent validated runs had `bad_pixels=0/19200` for every pose,
   worst `mean_x1000=21` on Mesa D3D12 (RTX 4060 Ti) and `6` on llvmpipe.

### Other samples to exercise

Inside the guest Command Prompt (or via `--command`):

```text
shaderprobe.exe
d3d10cube.exe --bench
d3d10cube.exe --sm5 --bench
d3d10cube.exe --sm6 --bench
d3d10cube.exe --bench --cpu
d3d11cube.exe --bench
glcube.exe
d3dcube.exe
```

- `shaderprobe.exe` logs 16 upload/rejection/profile checks.
- `d3d10cube.exe --bench` logs `D3D10BENCH model=4|5 ... backend=... gpu_draws=... cpu_draws=...`
  (and SM6 should fall back to CPU). `--cpu` is the reference path for comparison.
- `gpuverify.exe` is the strict hardware verifier; do not substitute CPU-vs-CPU
  runs for it.

### Interpreting failures

- **QEMU exits at startup / access violation**: Mesa EGL DLLs are not visible to
  QEMU (`--mesa-dir`/`PATH`), or the display backend is unavailable. Check the
  QEMU stderr log next to the report.
- **No `GPU draw path active` line, `gpu=0` draws, or `GPUVERIFY FAILED`**:
  the GPU path was not used or failed. The OS should fall back to CPU; this is
  fail-closed behavior, not a validation pass.
- **`virtio-gpu: transfer/flush failed; retaining CPU framebuffer`** or
  `EXCEPTION in task` in the serial log: treat the run as failed and preserve the
  full log for a bug report.
- **Screenshot error from QEMU `screendump`**: expected with `virtio-vga-gl` GL
  scanout; use serial OutputDebugString and readback checks for this path.

**Limits of this path:** it validates real host GL/virglrenderer execution of the
paravirtual backend (SM3 subset, 2D textures, samplers, depth, readback, fallback).
It does not validate physical Intel/AMD/NVIDIA hardware, and virgl still lacks
mipmaps, cube/3D textures, scissored/sub-viewport GPU draws and broader state coverage.

---

## 4. VMware SVGA3D (legacy paravirtual path)

The legacy VMware SVGA3D backend is native C and was validated with **VMware
Workstation 15.0.0 build-10134415**, accelerated 3D enabled, **virtual hardware
version 7**:

```ini
virtualHW.version = "7"
mks.enable3d = "TRUE"
svga.vgpu10 = "FALSE"
```

Boot `wrldos64.iso` in that VM, run `gpuverify.exe` from Command Prompt, and
inspect the serial log (`OutputDebugString` lines). A pass must show the SVGA3D GPU
draw path and `gpuverify.exe` passing 36 checks with real GPU draws and zero CPU
draws. Modern guest-backed-object SVGA3D (for example hardware version 16 /
`vgpu10` enabled) is not implemented and keeps CPU rendering. As with virgl, this
is host-rendered paravirtual GPU validation on VMware's host renderer, not a
physical guest NVIDIA/AMD/Intel GPU driver.

---

## 5. Physical machine: read-only first, then opt-in stages

Physical validation is for real Intel Gen9 / AMD GCN1-4 / NVIDIA Pascal hardware
booting THE WRLD OS natively. **No physical GPU validation has been completed yet**,
so treat all mutating stages as experimental and collect evidence instead of
claiming a pass.

### Safety setup

- Use a spare machine or a disposable live USB; back up data. Do not run Setup or
  overwrite an installed disk just to validate.
- Boot with Secure Boot off (the current loader is unsigned).
- Connect a serial console or have a camera ready to record the screen; a failed
  display stage must not lose the recovery log.
- Know the escape hatches: `video=basic` (or the **WRLD Basic Display recovery**
  boot entry), and the vendor-disable options `intelgpu=off`, `amdgpu=off`,
  `nouveau=off`, safe mode. If the screen goes blank, power-cycle and boot with
  `video=basic` or the vendor `off` option.

### Ready-made GPU validation boot menu entries

All live images (`wrldos64.iso`, `wrldos32.iso`, `wrldos.iso`, `wrldos-grub.iso`)
now have a **GPU Validation (read-only first)** submenu; installed systems get the
same submenu in their Limine boot menu. No command-line editing is needed:

| Menu entry | Kernel command line | What happens |
| --- | --- | --- |
| GPU report (read-only, opens in Notepad) | `gpuval verbose` | Writes the kernel log to `C:\tmp\gpuval-report.log` and opens it in Notepad after logon |
| GPU 3D verifier (auto-run GPUVERIFY at logon) | `gpuverify verbose` | Runs `C:\Samples\gpuverify.exe` automatically after logon; results go to the serial log |
| GPU 3D verifier with CPU/GPU windows | `gpuverify=show verbose` | Same, with `--show` windows comparing CPU and GPU images |
| Intel Gen9 - read-only validation | `gpuval verbose intelgpu=validate` | Read-only Intel Gen9 snapshot; log opens in Notepad |
| Intel Gen9 - 3D self-test (experimental) | `gpuval verbose intelgpu=3d` | Opt-in GTT/RCS + Gen9 3D colour/depth self-test; falls back to CPU on failure |
| Intel Gen9 - modeset commit (experimental, rolls back) | `gpuval verbose intelgpu=modeset` | Same-mode full modeset commit with snapshot rollback |
| AMD GCN - read-only validation | `gpuval verbose amdgpu=validate` | Read-only AMD DCE timing/plane/clock snapshot |
| AMD GCN - 3D self-test (experimental) | `gpuval verbose amdgpu=3d` | Opt-in VRAM/ring + GCN 3D colour/depth self-test; CPU fallback on failure |
| NVIDIA - read-only validation | `gpuval verbose nouveau=validate` | Read-only NVIDIA BAR0/BOOT0/BOOT1 validation |
| NVIDIA - GSP firmware diagnostics (read-only) | `gpuval verbose nouveau=gspdiag` | Read-only firmware-bundle/layout diagnostics (needs a supplied firmware bundle on Turing+) |
| NVIDIA - GSP hardware preflight (read-only) | `gpuval verbose nouveau=gspbootpre` | Reads BOOT/Falcon/FB/VGA registers, checks WPR/FRTS layout and logs the next missing hardware stage; works with or without firmware, no MMIO writes or boot |
| NVIDIA Pascal - memory/VMM/PFIFO self-test (experimental) | `gpuval verbose nouveau=all` | Opt-in Pascal GP10x memory/VMM/PFIFO self-test (no 3D backend) |

`gpuval` entries automatically save the full kernel log to
`C:\tmp\gpuval-report.log` and open it in Notepad after logon, so you do not
need to type `dmesg`. In Notepad press **Ctrl+F** to open Find and **F3** to
find the next match (for example search for `gsp-hw:` or `GPUVERIFY`). Read-only
entries are safe to try first; the experimental entries may fail closed and keep
CPU/Basic Display active. Keep the serial log or a photo of Notepad as evidence.

### Custom boot options (if needed)

Kernel options go on the entry's command line:

- On a Limine medium or installed system, edit the entry's `cmdline:` line in
  `limine/limine.conf` (or `C:\boot\limine\limine.conf` on a FAT32 install), or
  use the bootloader editor if enabled.
- For a quick one-off test, boot the GRUB fallback image (`wrldos-grub.iso`) and
  press `e` on the menu entry to append options, or prepare a temporary Limine
  config on a test USB.
- Options can be combined; for example `gpuval intelgpu=validate`. The
  `gpuverify` / `gpuverify=show` and `gpuval` auto-open helpers work with any
  custom combination.

### Step A: baseline and read-only report (all cards)

1. Boot with no vendor options, or with `video=basic` for a guaranteed fallback
   baseline. In Command Prompt run `display` and `dmesg`, and record the machine
   model, GPU PCI ID (from `gpudetect:`/`gpuval:` logs), firmware version,
   connector and mode. Take a baseline photo/serial capture.
2. Reboot with the read-only `gpuval` option (it writes a bounded report to the
   kernel log with `gpuval:` lines; it does not enable any mutating stage):

   ```text
   gpuval intelgpu=validate        # Intel Gen9 read-only display/clock snapshot
   gpuval amdgpu=validate          # AMD GCN/DCE read-only snapshot
   gpuval nouveau=gspdiag          # NVIDIA GSP firmware/layout validation, no MMIO writes
   gpuval                          # inventory only, no vendor stage
   ```

   For NVIDIA without a GSP firmware bundle, the default `nouveau=probe` is
   read-only and prints the PCI/BAR0/BOOT0/BOOT1 probe. For Intel/AMD, inspect the
   `intelgpu:` / `amdgpu:` report lines and confirm the screen is unchanged.
3. Save the full serial log (or `dmesg` capture) with the options you used.

### Step B: vendor-specific opt-in stages

Go one stage at a time, capturing serial + display evidence after each. Stop at
the first unexpected failure; fallback to CPU/Basic Display is expected fail-closed
behavior.

#### Intel Gen9 (Skylake / Kaby Lake / Coffee Lake / Comet Lake)

Options (comma-combinable; `all` = `gtt,submit,display,3d`, not `modeset`):

| Option | What to check |
| --- | --- |
| default / `intelgpu=probe` | `intelgpu: 8086:...` BAR0 map, render forcewake ack, RCS ring diagnostics, firmware scanout retained |
| `intelgpu=gtt` | GTT geometry/self-test lines; display plane/cursor ranges reserved; no display change |
| `intelgpu=submit` | Minimal execlist LRC/ring/batch fence probe; timeout/reset/retry diagnostics |
| `intelgpu=display` | Same-mode WRLD GGTT scanout flip, with rollback on guard failure |
| `intelgpu=3d` | `Intel 3D self-test PASSED: colour + depth (...)` and `Intel Gen9 3D ready...`, or fail-closed CPU fallback |
| `intelgpu=validate` | Three `intelgpu: validate:` snapshot lines and a final `read-only, physical validation not performed` line |
| `intelgpu=modeset` | Full-pipeline mode commit with snapshot/rollback; expected success or `commit failed ... firmware scanout restored` |

Follow the full boot matrix, expected log lines and failure/rollback procedure in
[PHYSICAL_GPU_VALIDATION.md](PHYSICAL_GPU_VALIDATION.md). In particular, do not
treat `intelgpu=validate` or host tests as proof of physical validation.

#### AMD GCN1-4 (DCE6-11, excluding DCE12/Vega)

| Option | What to check |
| --- | --- |
| `amdgpu=off` | Baseline: firmware display and CPU rendering remain |
| `amdgpu=probe` (default) | Read-only BAR5/PCI ID/GCN/DCE probe |
| `amdgpu=validate` | Read-only DCE timing/plane/clock snapshot (`amdgpu: validate:` lines), screen unchanged |
| `amdgpu=mem` | VRAM probe/allocation and CPU aperture self-test |
| `amdgpu=gtt` | Implies `mem`; GART/GPUVM context 0 and PTE table |
| `amdgpu=cmd` / `ring` | Implies `mem`; GFX ring/PM4 self-test |
| `amdgpu=3d` | Implies `probe,mem,cmd`; expects `AMD 3D self-test PASSED: colour + depth (...)` and `AMD GCNn 3D ready...`; otherwise CPU fallback |
| `amdgpu=all` | `mem,gtt,cmd,validate` (does not enable `modeset` or `3d`) |

See [AMD_GCN.md](AMD_GCN.md#boot-options) for details and troubleshooting. A failed
`amdgpu=3d` self-test must leave CPU rendering active and may pin staging VRAM;
record the `AMD 3D:` status lines and do not claim acceleration.

#### NVIDIA (pre-GSP Pascal foundation / GSP)

| Option | What to check |
| --- | --- |
| `nouveau=off` | Baseline: firmware display/CPU rendering remain |
| `nouveau=probe` (default) | Read-only BAR0 map and BOOT0/BOOT1 probe |
| `nouveau=gspdiag` | Read-only GSP firmware bundle validation and RAM layout report (no MMIO writes) |
| `nouveau=gsp` | Prepares layout and stops cleanly before unimplemented hardware stages (no GPU MMIO writes) |
| `nouveau=mem` | Pascal GP10x only: VRAM allocator and BAR0-window self-test; logs `NVIDIA VRAM:` |
| `nouveau=vm` | Implies `mem`: 49-bit VMM tree and BAR1 context; logs `NVIDIA VMM:` |
| `nouveau=cmd` / `ring` | Implies `mem,vm`: PFIFO/GPFIFO channel and empty-GPFIFO self-test; logs `NVIDIA PFIFO:` |
| `nouveau=all` | `mem,vm,cmd` (not `modeset`, `gsp` or `validate`) |
| `nouveau=modeset` | Legacy pre-GSP cards only (same-mode PCRTC scanout); rejected on GSP-required cards |

NVIDIA has no native 3D engine backend yet. A timed-out self-test with pinned VRAM
is an expected fail-closed result, not a pass. On Turing/Ampere/Ada, start with the
read-only `nouveau=gspbootpre` entry (or `gpuval verbose nouveau=gspbootpre`) to
log BOOT/Falcon/FB/VGA reads, layout checks and the next missing stage hook; add
the signed firmware bundle and `nouveau=gspdiag` to validate it. `nouveau=gsp`
still stops at `FWsec-FRTS` until the real hardware boot hooks are implemented.
See [NOUVEAU.md](NOUVEAU.md) and [GSP.md](GSP.md). Physical Pascal / GSP hardware
validation remains outstanding.

---

## 6. What evidence should you keep?

For any validation you report, include:

1. Commit hash and exact ISO name/checksum, plus the boot options or QEMU arguments.
2. For QEMU virgl: host QEMU version, Mesa/GL renderer and driver, the serial log
   with the `virtio-gpu`, `gpu:` and `GPUVERIFY` lines, and the report from
   `tools/validate_virgl.py`. For the committed verifier, a real pass must state
   `GPUVERIFY passed 36 checks` with actual GPU draws and zero CPU draws.
3. For physical hardware: machine/GPU model and PCI ID, firmware/BIOS version,
   boot method (Limine/GRUB, BIOS/UEFI), connector/panel mode, full serial or
   `dmesg` capture, `gpuval:` report and vendor `validate:`/self-test lines, before
   and after photos of the display, and the `video=basic` / vendor `off` baseline
   and recovery result.
4. A clear statement of what was **not** validated: host/mock tests and paravirtual
   virgl/SVGA3D results must never be presented as physical Intel/AMD/NVIDIA GPU
   validation.
