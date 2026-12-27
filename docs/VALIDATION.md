# Validation

THE WRLD OS has three separate levels of validation. They prove different
things and should not be confused with each other:

| Level | Tool | What it proves |
| --- | --- | --- |
| Host tests | `make check-*`, `tools/validate.py` host phase | Pure C/Rust logic, register encoders, parsers, mock drivers |
| Emulated boot | `tools/validate.py` QEMU phase | The ISO boots under QEMU/TCG, serial log is healthy, display output exists |
| Physical hardware | Manual checklist in [PHYSICAL_GPU_VALIDATION.md](PHYSICAL_GPU_VALIDATION.md) | Real silicon behaviour, real display timings and GPU execution |

**Physical Intel GPU validation is still pending.** No host test, QEMU run, or
the `intelgpu=validate` boot option has proven the Intel Gen9 driver on physical
hardware. QEMU cannot emulate an Intel Gen9 GPU; it only uses the firmware
framebuffer / WRLD Basic Display path.

For a step-by-step walkthrough of all validation levels, including the
`tools/validate_virgl.py` real-host-GL runner and physical-machine boot options,
see [GPU_VALIDATION_TUTORIAL.md](GPU_VALIDATION_TUTORIAL.md). The Limine and GRUB
menus (and the installed system's Limine menu) also include a **GPU Validation**
submenu with ready-made read-only, self-test, modeset and auto-run `GPUVERIFY`
entries; `gpuval` entries save the kernel log to `C:\tmp\gpuval-report.log` and
open it in Notepad.

## Host tests

Host tests compile kernel and userland sources against the host compiler with
hardware access mocked or stubbed. They require `make` and a C compiler
(`gcc`/`cc`) on Linux, WSL, or an MSYS2-style environment where the repository
Makefile applies.

Relevant targets:

```sh
make check-intel check-modeset
make check-nouveau check-gsp
make check-shaders check-display check-composite check-animations
make check-hid check-audio check-hda check-acpi check-wmm check-disk
# on a host where the Rust test suite links:
cargo test --manifest-path rust/Cargo.toml --release swap::
```

`make check-intel` builds and runs the Intel/modeset/detect/Nouveau/GSP host
suites (`intelgputest`, `intelgpu_eutest`, `intelgpu_3dtest`, `modesettest`,
`gpudetecttest`, `nouveautest`, `gsptest`). `make check-modeset` runs the
generic modeset suite on its own, `make check-nouveau` the read-only NVIDIA
probe, and `make check-gsp` the GSP firmware parser/layout/RPC/stage tests
with mocked DMA/MMIO and synthetic firmware containers (see
[GSP.md](GSP.md)). All three are also included by `check-intel`/`check-all`.

If `make` or a host compiler is absent, `tools/validate.py` records the host
phase as **SKIPPED** rather than failing the whole run.

### Paravirtual virgl/SVGA3D validation status

`build64/virgltest` (part of `make check-shaders`) exercises the real
`src/kernel/gpu3d_virgl.c` translator and encoder through a mocked virtio-gpu
transport: SM3 to TGSI translation (structured `IFC`/`ELSE`/`ENDIF` flow
control, all six comparison mappings and `TEX`/`TXL`), sampler wrap/border/
filter state, colour/depth upload and readback row transposition, command
cleanup, and fail-closed rejection of malformed shaders, unsupported address
modes and transport failures. `build64/d3d10test` also checks arbitrary
sampler border colours through the D3D10 GPU draw path and its CPU fallback.
These are host/mock results only.

QEMU `virtio-vga-gl` needs a working EGL/GL implementation on the host. The
Windows test kit's QEMU 11.1.4 aborts its GL display backends unless EGL/GLES
DLLs are available; with Mesa3D 26.3.3 x64 (`libEGL.dll`/`libGLESv2.dll` from
mesa-dist-win) on `PATH`, `-device virtio-vga-gl -display egl-headless,gl=on`
runs virglrenderer successfully. Real end-to-end validation was run on
2026-12-27 with two Mesa EGL host implementations:

- `GALLIUM_DRIVER=d3d12` — `GL_RENDERER` `D3D12 (NVIDIA GeForce RTX 4060 Ti)`,
  i.e. real host GPU execution through Mesa's D3D12 backend;
- `GALLIUM_DRIVER=llvmpipe` — Mesa llvmpipe software GL.

Both booted `wrldos64.iso` with `virtio-gpu: modern transport ... virgl
advertised`, `gpu: VirtIO GPU virgl 3D context ready (host virglrenderer)`,
and `w32: d3d10: GPU draw path active (VirtIO GPU virgl 3D), fenced readback`.
`tools/validate_virgl.py` automates this run and writes a Markdown report plus
the serial/QEMU logs; see [GPU_VALIDATION_TUTORIAL.md](GPU_VALIDATION_TUTORIAL.md).

- `C:\Samples\gpuverify.exe` (the committed SM4/SM5 cube verifier): **36 checks
  passed** on both hosts; 8 GPU draws with 0 CPU draws; `bad_pixels=0/19200`
  for every pose. Worst `mean_x1000` was 21 on d3d12 and 6 on llvmpipe (the
  verifier allows 2000; bad-pixel threshold is channel diff > 24).
- A temporary full-screen D3D10 sampler/depth harness through the same GPU
  path exercised point and linear filtering with wrap/mirror/clamp/border
  address modes, RGBA border colour `(1.0, 0.25, 0.5, 0.75)`, `TEX` and `TXL`,
  and D32_FLOAT depth readback. Point and TXL matched the CPU reference
  exactly (max channel diff 0); linear filtering matched within 1 LSB (rounding)
  with zero pixels over threshold; depth readback matched exactly (centre
  `0.503906` on both, max error 0) and centre colour `43f5badb` matched with
  non-trivial texture alpha.

This real-hardware pass exposed and fixed two bugs: the rasterizer's front-face
winding rule was inverted for GL (D3D's y-down screen space versus GL's y-up
window space), causing back faces to render, and virtio-gpu control-queue
transactions were not serialized against concurrent scanout transfers.

Still outstanding for virgl: mipmaps, cube/3D textures, scissored/sub-viewport
GPU draws, and performance/broader state coverage. Physical Intel/AMD/NVIDIA
guest GPU validation remains outstanding as described in
[PHYSICAL_GPU_VALIDATION.md](PHYSICAL_GPU_VALIDATION.md). Paravirtual virgl
host-GPU results are not physical guest GPU driver validation.

## QEMU validation runner

`tools/validate.py` is a cross-platform Python 3 script using only the standard
library. Pillow is optional: when present, the QEMU screendump is converted
from PPM to PNG; otherwise the PPM is kept.

```sh
# Defaults: --iso wrldos64.iso --kit-dir "D:\WRLD OS build VM"
#           --report build64/validation-report.md --mode quick --timeout 180
python tools/validate.py

# Skip one phase, or both
python tools/validate.py --skip-qemu
python tools/validate.py --skip-host --iso wrldos64.iso --kit-dir "/opt/wrldos-kit"

# Longer wait / explicit paths / full mode
python tools/validate.py --mode full --timeout 240 \
    --iso build64/wrldos64.iso --report build64/validation-report.md
```

Options:

- `--iso PATH` - ISO to boot (default `wrldos64.iso`).
- `--kit-dir PATH` - directory searched for `qemu/qemu-system-x86_64.exe` or a
  Linux `qemu-system-x86_64` binary (default `D:\WRLD OS build VM`). A QEMU
  binary on `PATH` is also accepted.
- `--report PATH` - Markdown report output (default
  `build64/validation-report.md`). The serial log, QEMU stderr log, and
  screenshot are written next to the report.
- `--skip-host`, `--skip-qemu` - skip a phase and record it as SKIPPED.
- `--timeout SEC` - QEMU phase timeout in seconds (default 180).
- `--mode quick|full` - quick waits about 60 s for the boot and screenshot;
  full waits about 90 s.

### QEMU phase behaviour

The runner launches QEMU headless with:

```text
-accel tcg,thread=multi   (falls back to -accel tcg if needed)
-m 1024 -vga std -nic none -boot d -cdrom <iso>
-serial file:<serial log> -display none -no-reboot
-qmp tcp:127.0.0.1:<free port>,server,nowait
-L <qemu>/share          (added when the kit ships a share directory)
```

It connects over TCP QMP, sends a short key sequence (`Return`, `Space`) to get
past a login or boot prompt, takes a screendump after the wait, and stops the
VM cleanly through QMP `quit`.

The serial log is scanned for failure patterns: `panic`, `watchdog`,
`bad pointer`, `fault`, `exception`, and `gui stopped`. Matches mark the phase
**FAILED**. Informational lines containing `memory:`, `framebuffer`,
`gpudetect:`, or `task: created pid` are copied into the report.

## Report and results

Every run writes a Markdown report containing:

- timestamp, git commit, ISO, kit directory, mode and timeout;
- a summary table of phases with pass/fail/skip and check counts;
- exact commands executed;
- host suite result rows and failure output when a suite fails;
- paths to the screenshot and serial log, plus captured key serial lines.

`tools/validate.py` prints a short summary to stdout and exits non-zero only
when an **executed** phase failed. Skipped phases do not fail the run. A phase
is SKIPPED when a prerequisite is missing (no `make`/compiler, no ISO, no QEMU)
or when `--skip-host`/`--skip-qemu` was passed. A SKIPPED phase is not evidence
that the check passed.

What each result means:

- **Host PASSED** - the invoked `make` target exited successfully and parsed
  suite summaries reported no failures. This is host logic coverage only, not
  hardware behaviour.
- **Host FAILED** - a host test suite reported `FAILED`, a nonzero failure
  count, a build error, or a timeout.
- **QEMU PASSED** - the ISO booted under emulation, produced a non-empty serial
  log without failure patterns, and a screendump was captured. This exercises
  the firmware framebuffer / WRLD Basic Display path, not a physical GPU driver.
- **QEMU FAILED** - QEMU could not start, the serial log contained a failure
  pattern or was empty, or no screenshot was produced.
- **SKIPPED** - the phase did not run; inspect the stated reason.

## CI integration

The repository's GitHub Actions workflow builds the ISOs and runs its own
headless QEMU boot smoke test. `tools/validate.py` can be added to CI as an
additional step on the Ubuntu runner:

```yaml
- name: Validation (host + QEMU)
  run: |
    sudo apt-get install -y -qq qemu-system-x86 python3
    python3 tools/validate.py --iso wrldos64.iso --kit-dir "" \
      --report build64/validation-report.md --timeout 180 --mode quick

- name: Upload validation report
  if: always()
  uses: actions/upload-artifact@v4
  with:
    name: validation-report
    path: |
      build64/validation-report.md
      build64/validation-serial.log
      build64/validation-screenshot.*
```

Hold this step back with `if: always()` on the upload so a failed phase still
publishes its report and serial log. The host phase runs automatically when
`make` and `gcc` are installed; on the runner above they are. For local
validation the default `--kit-dir` points at the Windows build VM QEMU kit;
pass `--kit-dir ""` or a Linux kit path elsewhere.

## On-device GPU validation (`intelgpu=validate`) and reporting

On a physical Intel Gen9 machine the boot option `intelgpu=validate` runs a
read-only display/modeset snapshot and diagnostic report. It implies the GTT
probe/self-test, does not program display clocks, transcoders, pipes, or
planes, and does **not** claim physical validation passed. It is a diagnostic
aid for collecting data before trying `intelgpu=modeset`.

Expected report lines include the stage-1 probe/forcewake line, the GTT
self-test line, three `intelgpu: validate:` snapshot lines, and a final
`intelgpu: validate: pipe ...` status ending in
`read-only, physical validation not performed`. Commands such as `display` and
`dmesg` in the on-device Command Prompt (and the `gpudetect:` / `framebuffer`
kernel log lines) can be used to capture the current display inventory. Note
that on physical hardware the Intel stages are opt-in, and `intelgpu=modeset`
or `intelgpu=display` must not be treated as validated until the physical
checklist has been executed and recorded.

## How to add a new test suite

1. Add the test source under `tools/` (for example `tools/newtest.c`) and,
   if needed, a target in the `Makefile` that builds it against the real
   source with host mocks.
2. Make the test print a summary line that `tools/validate.py` can parse. The
   accepted forms are:

   ```text
   Suite name: passed (N checks)
   Suite name: FAILED (N checks)
   Suite name: N checks, M failures
   ```

   It should exit nonzero when any check fails so `make` also catches it.
3. Run the target from a `check-*` target. To include it in the automated
   runner's host phase, add it to the `check-intel` target (or extend
   `tools/validate.py`'s host command and summary patterns).
4. Document the suite in this file or the relevant subsystem doc.
5. For an emulated/on-device check, emit distinct serial log lines; add new
   failure patterns or key-line patterns to `FAIL_PATTERNS` / `KEY_PATTERNS`
   in `tools/validate.py` when appropriate.

## Physical GPU checklist

Follow [Physical GPU Validation: Intel Gen9 Modeset](PHYSICAL_GPU_VALIDATION.md)
for the hardware scope, required capture setup, boot matrix, expected log
lines, and rollback checks. Physical Intel validation remains pending; do not
mark it complete until that checklist is run on real hardware and its results
are recorded.
