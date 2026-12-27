#!/usr/bin/env python3
"""Real host virgl validation runner for THE WRLD OS.

Boots a WRLD OS ISO under QEMU's virtio-vga-gl device with an EGL GL host
backend (for example Mesa's D3D12 or llvmpipe driver on Windows), opens the
guest Command Prompt through QMP input events, runs a GPU sample and checks
its OutputDebugString results in the serial log.

This exercises a paravirtual VirtIO GPU with the real host virglrenderer and
host GL stack. It is not native physical Intel/AMD/NVIDIA GPU validation.
Uses only the Python standard library plus helper classes from tools/validate.py.
"""

import argparse
import datetime
import os
import re
import subprocess
import sys
import time
from pathlib import Path

import validate as v

REPO_ROOT = Path(__file__).resolve().parent.parent
KEYMAP = {
    " ": "spc", ".": "dot", "/": "slash", "\\": "backslash",
    "-": "minus", "=": "equal", ",": "comma", ";": "semicolon",
}
FAIL_PATTERNS = [
    ("exception", re.compile(r"EXCEPTION in task|PAGE_FAULT", re.IGNORECASE)),
    ("virtio-gpu error", re.compile(r"virtio-gpu: (?:transfer/flush failed|command \d+ rejected|SUBMIT_3D rejected)", re.IGNORECASE)),
]
KEY_LINE_RE = re.compile(
    r"virtio-gpu|virgl|GPUVERIFY|EXCEPTION|PAGE_FAULT|OutputDebugString|"
    r"task: (?:created|pid .* exited)|w32: d3d|gpu: ",
    re.IGNORECASE,
)


def set_path(env, prefix):
    if not prefix:
        return
    for key in list(env):
        if key.lower() == "path":
            env[key] = str(prefix) + os.pathsep + env[key]
            return
    env["PATH"] = str(prefix)


def read_text(path):
    try:
        return Path(path).read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""


def build_qemu_args(qemu, iso, serial_log, port, display, memory):
    args = [qemu]
    share = Path(qemu).parent / "share"
    if share.is_dir():
        args += ["-L", str(share)]
    args += [
        "-m", str(memory),
        "-accel", "tcg,thread=multi",
        "-nic", "none",
        "-boot", "d",
        "-cdrom", str(iso),
        "-vga", "none",
        "-device", "virtio-vga-gl",
        "-display", display,
        "-serial", f"file:{serial_log}",
        "-no-reboot",
        "-qmp", f"tcp:127.0.0.1:{port},server,nowait",
    ]
    return args


def qmp_key(qmp, *names):
    down = [{"type": "key", "data": {"down": True, "key": {"type": "qcode", "data": n}}} for n in names]
    up = [{"type": "key", "data": {"down": False, "key": {"type": "qcode", "data": n}}} for n in reversed(names)]
    qmp.cmd("input-send-event", events=down)
    time.sleep(0.04)
    qmp.cmd("input-send-event", events=up)
    time.sleep(0.04)


def type_text(qmp, text):
    for ch in text:
        if ch == ":":
            qmp_key(qmp, "shift", "semicolon")
        elif ch in KEYMAP:
            qmp_key(qmp, KEYMAP[ch])
        elif ch.isupper():
            qmp_key(qmp, "shift", ch.lower())
        else:
            qmp_key(qmp, ch)


def click_desktop_icon(qmp, x, y, double=True):
    # Move to the top-left, then to the requested desktop coordinate. QMP
    # absolute pointer positioning is not available on all display backends.
    for dx, dy in ((-2000, -2000), (x, y)):
        while dx or dy:
            ex = max(-100, min(100, dx))
            ey = max(-100, min(100, dy))
            dx -= ex
            dy -= ey
            events = []
            if ex:
                events.append({"type": "rel", "data": {"axis": "x", "value": ex}})
            if ey:
                events.append({"type": "rel", "data": {"axis": "y", "value": ey}})
            qmp.cmd("input-send-event", events=events)
            time.sleep(0.006)
    time.sleep(0.05)
    for _ in range(2 if double else 1):
        qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": True, "button": "left"}}])
        time.sleep(0.08)
        qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": False, "button": "left"}}])
        time.sleep(0.12)


def write_report(path, meta, result, lines):
    path.parent.mkdir(parents=True, exist_ok=True)
    out = [
        "# THE WRLD OS Real VirGL Validation Report",
        "",
        f"- **Timestamp:** {meta['timestamp']}",
        f"- **Git commit:** `{meta['commit']}`",
        f"- **ISO:** `{meta['iso']}`",
        f"- **QEMU:** `{meta['qemu']}`",
        f"- **Host GL driver (GALLIUM_DRIVER):** `{meta['driver']}`",
        f"- **LIBGL_ALWAYS_SOFTWARE:** `{meta['libgl_always_software']}`",
        f"- **Mesa DLL directory:** `{meta['mesa_dir'] or '(not set; using existing PATH)'}`",
        f"- **Guest command:** `{meta['command']}`",
        f"- **Result:** **{result}**",
        f"- **Serial log:** `{meta['serial_log']}`",
        f"- **QEMU stderr log:** `{meta['stderr_log']}`",
        "",
        "## QEMU command",
        "",
        "```text",
        meta["qemu_command"],
        "```",
        "",
        "## Relevant serial lines",
        "",
        "```text",
        *lines,
        "```",
        "",
        "This validates the paravirtual VirtIO GPU virgl 3D path, not physical",
        "Intel/AMD/NVIDIA guest GPU driver execution.",
        "",
    ]
    path.write_text("\n".join(out), encoding="utf-8")


def main(argv=None):
    parser = argparse.ArgumentParser(description="Run real host virgl GPU validation inside THE WRLD OS")
    parser.add_argument("--iso", default="wrldos64.iso", help="ISO image to boot (default: wrldos64.iso)")
    parser.add_argument("--kit-dir", default=r"D:\WRLD OS build VM", help="Build VM / QEMU kit directory")
    parser.add_argument("--qemu", default="", help="Explicit qemu-system-x86_64 path (overrides --kit-dir)")
    parser.add_argument("--mesa-dir", default=os.environ.get("WRLD_MESA_DIR", ""),
                        help="Directory containing Mesa libEGL.dll/libGLESv2.dll (prepended to PATH)")
    parser.add_argument("--driver", default="d3d12",
                        help="GALLIUM_DRIVER value (d3d12, llvmpipe, ...; 'auto' leaves the host default; default: d3d12)")
    parser.add_argument("--command", default="gpuverify.exe",
                        help="Guest command typed at Command Prompt (default: gpuverify.exe)")
    parser.add_argument("--pass-regex", default=r"GPUVERIFY passed 36 checks",
                        help="Serial log regex that marks the run as passed")
    parser.add_argument("--fail-regex", default=r"GPUVERIFY FAILED",
                        help="Additional serial log regex that marks the run as failed")
    parser.add_argument("--display", default="egl-headless,gl=on", help="QEMU -display backend")
    parser.add_argument("--memory", type=int, default=2048, help="Guest RAM in MiB (default: 2048)")
    parser.add_argument("--timeout", type=int, default=150, help="Sample timeout after launch in seconds")
    parser.add_argument("--icon-x", type=int, default=40, help="Desktop Command Prompt icon X (default: 40)")
    parser.add_argument("--icon-y", type=int, default=327, help="Desktop Command Prompt icon Y (default: 327)")
    parser.add_argument("--report", default="build64/gpu-virgl-report.md", help="Markdown report output path")
    args = parser.parse_args(argv)

    iso = Path(args.iso)
    if not iso.is_absolute():
        iso = REPO_ROOT / iso
    if not iso.is_file():
        print(f"ISO not found: {iso}", file=sys.stderr)
        return 2

    qemu = args.qemu or v.find_qemu(args.kit_dir)
    if not qemu:
        print("qemu-system-x86_64 not found (use --qemu or --kit-dir)", file=sys.stderr)
        return 2

    report = Path(args.report)
    if not report.is_absolute():
        report = REPO_ROOT / report
    serial_log = report.with_name(report.stem + "-serial.log")
    stderr_log = report.with_name(report.stem + "-qemu.err")
    for p in (serial_log, stderr_log):
        try:
            p.unlink()
        except OSError:
            pass

    env = os.environ.copy()
    set_path(env, args.mesa_dir)
    if args.driver.lower() != "auto":
        env["GALLIUM_DRIVER"] = args.driver
        if args.driver == "llvmpipe":
            env["LIBGL_ALWAYS_SOFTWARE"] = "1"
        else:
            env["LIBGL_ALWAYS_SOFTWARE"] = "0"

    pass_re = re.compile(args.pass_regex, re.IGNORECASE)
    fail_re = re.compile(args.fail_regex, re.IGNORECASE)
    proc = None
    qmp = None
    err_handle = None
    result = "FAILED"
    relevant = []
    meta = {
        "timestamp": datetime.datetime.now().astimezone().strftime("%Y-%m-%d %H:%M:%S %Z"),
        "commit": v.git_commit(),
        "iso": str(iso),
        "qemu": str(qemu),
        "driver": env.get("GALLIUM_DRIVER", "(Mesa default)"),
        "libgl_always_software": env.get("LIBGL_ALWAYS_SOFTWARE", "(Mesa default)"),
        "mesa_dir": args.mesa_dir,
        "command": args.command,
        "serial_log": str(serial_log),
        "stderr_log": str(stderr_log),
        "qemu_command": "",
    }
    try:
        port = v.pick_free_port()
        qemu_args = build_qemu_args(qemu, iso, serial_log, port, args.display, args.memory)
        meta["qemu_command"] = " ".join(qemu_args)
        err_handle = open(stderr_log, "wb")
        proc = subprocess.Popen(qemu_args, stdout=subprocess.DEVNULL, stderr=err_handle, env=env)
        time.sleep(1.5)
        if proc.poll() is not None:
            print(f"QEMU exited at startup with status {proc.returncode}; see {stderr_log}", file=sys.stderr)
            return 2
        qmp = v.QMPClient(port, timeout=20)

        start = time.time()
        next_key = 10.0
        booted = False
        while time.time() - start < 45:
            elapsed = time.time() - start
            if elapsed >= next_key:
                try:
                    qmp.key("ret")
                except Exception:
                    pass
                next_key += 3.0
            if 'media: CDFS volume "THE_WRLD_OS"' in read_text(serial_log):
                booted = True
                break
            time.sleep(0.2)
        if not booted:
            print("guest did not boot to the CDS mount point within 45s", file=sys.stderr)
        else:
            t0 = time.time()
            while time.time() - t0 < 20 and "shellmanager.exe" not in read_text(serial_log):
                time.sleep(0.1)
            time.sleep(4.0)
            click_desktop_icon(qmp, args.icon_x, args.icon_y, double=True)
            time.sleep(2.0)
            type_text(qmp, args.command)
            qmp.key("ret")
            launched = time.time()
            while time.time() - launched < max(args.timeout, 10):
                text = read_text(serial_log)
                if pass_re.search(text) or fail_re.search(text):
                    break
                if any(pat.search(text) for _, pat in FAIL_PATTERNS):
                    break
                time.sleep(0.2)

        # Let the serial file settle and stop the VM cleanly before reading.
        time.sleep(0.3)
        v.qemu_cleanup(proc, qmp)
        qmp = None
        proc = None
        if err_handle:
            err_handle.close()
            err_handle = None

        serial_text = read_text(serial_log)
        for line in serial_text.splitlines():
            if KEY_LINE_RE.search(line):
                relevant.append(line.rstrip())
        failed = any(pat.search(serial_text) for _, pat in FAIL_PATTERNS)
        if fail_re.search(serial_text):
            failed = True
        result = "PASSED" if (not failed and pass_re.search(serial_text)) else "FAILED"
        write_report(report, meta, result, relevant)
        print(f"Real virgl validation: {result}")
        print(f"  Report: {report}")
        print(f"  Serial: {serial_log}")
        for line in relevant[-12:]:
            print("  " + line)
        return 0 if result == "PASSED" else 1
    except Exception as exc:
        result = "FAILED"
        print(f"Real virgl validation error: {exc}", file=sys.stderr)
        return 2
    finally:
        v.qemu_cleanup(proc, qmp)
        if err_handle:
            try:
                err_handle.close()
            except Exception:
                pass
        if not report.exists():
            try:
                write_report(report, meta, result, relevant)
            except Exception:
                pass


if __name__ == "__main__":
    sys.exit(main())
