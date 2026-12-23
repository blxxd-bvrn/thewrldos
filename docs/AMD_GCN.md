# AMD GCN / DCE bring-up

This document describes the current AMD GCN display bring-up work in THE WRLD OS.
It is **opt-in and incomplete**. The default path remains the firmware framebuffer
with CPU rendering. No physical AMD validation has been completed.

## Status

What exists today:

- **Read-only AMD GCN probe.** The driver claims supported AMD/ATI display devices,
  maps BAR5 MMIO and reads registers without writing them. It uses a read-only Poisson
  probe and matches PCI IDs to the expected GCN generation and DCE major version.
- **Opt-in `amdgpu=validate` diagnostics.** Performs additional read-only checks and
  logs/records driver state for inspection. It does not allocate VRAM or GART memory,
  touch display PLLs, train links or submit GPU work.
- **Opt-in `amdgpu=modeset` DCE timing/plane commit.** Programs DCE timing and a
  primary plane using the firmware framebuffer as the scanout source. Before
  committing it snapshots the relevant registers; on failure or rollback it restores
  the snapshot so the firmware display can continue.
- **Host tests.** Mocked-MMIO unit tests cover PCI ID/DCE mapping, probe behavior,
  register snapshots/rollback and timing/plane calculations.

What does **not** exist yet:

- No VRAM or GART allocation; the modeset path reuses the firmware framebuffer.
- No display PLL programming, link training or connector/DDC handling.
- No 3D engine, shader or command submission support.
- No guarantee that modeset will display correctly on all hardware; it is
  experimental and opt-in.

## Hardware scope

Supported scope is AMD **GCN1 through GCN4** with **DCE6 through DCE11**.
**DCE12 and newer are explicitly rejected** because the register layout and
display programming model differ and have not been implemented or tested.

Unsupported or unknown AMD display devices fall back to the firmware framebuffer
with CPU rendering. Intel GPUs are handled by the separate Intel Gen9 bring-up
driver; the two drivers do not overlap.

## Boot options

The AMD driver is selected with `amdgpu=` options, in the same way as the other
GPU bring-up driver. Multiple values may be comma-separated where supported.

| Option | Effect |
| --- | --- |
| `amdgpu=off` | Disable the AMD driver completely. Firmware scanout and CPU rendering remain in use. |
| `amdgpu=probe` (default behavior) | Read-only BAR5 probe and PCI ID/DCE identification. No register writes. |
| `amdgpu=validate` | Read-only diagnostics on top of the probe. No register writes, allocation or modeset. |
| `amdgpu=modeset` | Experimental DCE timing/plane commit reusing the firmware framebuffer, with snapshot and rollback. |

The default (no option, or probe only) is intentionally conservative: probe and
diagnostics may be run first, while modeset requires an explicit opt-in.

## Troubleshooting

- **No display change with `amdgpu=modeset`:** mode setting is experimental. Check
  the kernel log/validation output for the DCE version and the rollback message.
  If the commit failed, the snapshot should have restored the firmware state; a
  reboot returns to the default firmware framebuffer path.
- **Black screen or corruption:** boot with `amdgpu=off` to bypass the driver
  entirely. There is no 3D acceleration or PLL/link reconfiguration in this path,
  so unexpected output usually indicates an unsupported DCE layout or a register
  commit that did not complete.
- **DCE12 or newer device:** the driver reports it as unsupported and leaves the
  firmware framebuffer active. This is expected.
- **Collect diagnostics:** boot with `amdgpu=validate` and inspect the driver's
  status output and kernel log before trying `amdgpu=modeset`.

## Host tests

Build and run the mocked-MMIO tests on the host:

```sh
make check-amd          # AMD GCN probe + DCE tests
make check-intel        # includes the AMD host tests alongside the Intel/modeset tests
make check-shaders      # includes the AMD host tests in the broader shader/hardware test list
```

The test binaries are `build64/amdgputest` and `build64/amdgpu_dcetest`.
Passing these tests validates the host-side logic with mocked hardware only; it
does **not** constitute physical AMD hardware validation.

## Validation caveat

Physical AMD GCN validation has not been completed. The probe, diagnostics and
DCE modeset path have only been exercised through host tests with mocked MMIO
and, where applicable, emulator testing. Treat `amdgpu=modeset` as experimental
and expect to boot with `amdgpu=off` if a machine misbehaves.
