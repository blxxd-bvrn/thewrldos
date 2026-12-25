#!/usr/bin/env python3
"""Automated validation runner for THE WRLD OS.

Runs host-side test suites and a headless QEMU boot smoke test, then writes a
Markdown validation report. Uses only the Python standard library; Pillow is
optional (used to convert the QEMU screendump from PPM to PNG).

Exit status is non-zero only when an executed phase failed. Skipped phases do
not fail the run.
"""

import argparse
import datetime
import json
import re
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path

try:
    from PIL import Image
except Exception:  # Pillow is optional
    Image = None

REPO_ROOT = Path(__file__).resolve().parent.parent

FAIL_PATTERNS = [
    ("panic", re.compile(r"\bpanic\b", re.IGNORECASE)),
    ("watchdog", re.compile(r"\bwatchdog\b", re.IGNORECASE)),
    ("bad pointer", re.compile(r"bad pointer", re.IGNORECASE)),
    ("fault", re.compile(r"\bfault\b", re.IGNORECASE)),
    ("exception", re.compile(r"\bexception\b", re.IGNORECASE)),
    ("gui stopped", re.compile(r"gui\s+stopped", re.IGNORECASE)),
]

KEY_PATTERNS = [
    ("memory", re.compile(r"memory:", re.IGNORECASE)),
    ("framebuffer", re.compile(r"framebuffer", re.IGNORECASE)),
    ("gpudetect", re.compile(r"gpudetect:", re.IGNORECASE)),
    ("task created", re.compile(r"task:\s*created\s+pid", re.IGNORECASE)),
]

HOST_SUMMARY_PATTERNS = [
    re.compile(r"^(?P<name>.+?):\s*(?P<status>passed|FAILED)\s*\((?P<checks>\d+)\s+checks\)\s*$", re.IGNORECASE),
    re.compile(r"^(?P<name>.+?):\s*(?P<checks>\d+)\s+checks,\s*(?P<failures>\d+)\s+failures\s*$", re.IGNORECASE),
]


class PhaseResult:
    def __init__(self, name):
        self.name = name
        self.status = "SKIPPED"
        self.reason = ""
        self.commands = []
        self.passed = 0
        self.failed = 0
        self.suites = []
        self.details = []

    def summary(self):
        if self.status == "SKIPPED":
            return "SKIPPED" + (f" ({self.reason})" if self.reason else "")
        return self.status


def run_command(cmd, timeout=None, cwd=None):
    """Run a command, returning (returncode, combined_output, timed_out)."""
    try:
        p = subprocess.run(
            cmd,
            cwd=str(cwd) if cwd else None,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=timeout,
            text=True,
            errors="replace",
        )
        return p.returncode, p.stdout or "", False
    except subprocess.TimeoutExpired as exc:
        out = exc.stdout or ""
        if isinstance(out, bytes):
            out = out.decode("utf-8", "replace")
        return None, out, True
    except OSError as exc:
        return None, str(exc), False


def git_commit():
    rc, out, _ = run_command(["git", "rev-parse", "--short", "HEAD"], timeout=10, cwd=REPO_ROOT)
    if rc == 0 and out.strip():
        return out.strip().splitlines()[0]
    return "unknown"


def find_host_tools():
    make = shutil.which("make")
    compiler = shutil.which("gcc") or shutil.which("cc")
    return make, compiler


def run_host_phase(timeout):
    result = PhaseResult("Host tests")
    make, compiler = find_host_tools()
    makefile = REPO_ROOT / "Makefile"
    if not makefile.exists():
        result.reason = "Makefile not found"
        return result
    if not make:
        result.reason = "make not found"
        return result
    if not compiler:
        result.reason = "C compiler (gcc/cc) not found"
        return result

    cmd = [make, "check-intel", "check-modeset", "check-storage", "check-rtl8169", "check-basic-display"]
    result.commands.append(" ".join(cmd))
    rc, output, timed_out = run_command(cmd, timeout=max(timeout, 300), cwd=REPO_ROOT)
    if timed_out:
        result.status = "FAILED"
        result.failed = 1
        result.details.append("Host test command timed out.")
        result.details.append("```text\n" + output[-4000:] + "\n```")
        return result

    for line in output.splitlines():
        s = line.strip()
        for pat in HOST_SUMMARY_PATTERNS:
            m = pat.match(s)
            if not m:
                continue
            gd = m.groupdict()
            name = gd.get("name", "").strip()
            if "failures" in gd:
                checks = int(gd["checks"])
                failures = int(gd["failures"])
                ok = failures == 0
            else:
                checks = int(gd["checks"])
                ok = gd.get("status", "").lower() == "passed"
                failures = 0 if ok else checks
            result.suites.append((name, ok, checks, failures))
            result.passed += checks - failures if ok else max(checks - failures, 0)
            result.failed += failures if not ok else failures
            break

    if result.suites:
        # The second pattern reports explicit failure counts; recompute totals.
        total_checks = sum(s[2] for s in result.suites)
        total_failures = sum(s[3] for s in result.suites)
        result.passed = total_checks - total_failures
        result.failed = total_failures

    failed_lines = [l.strip() for l in output.splitlines() if re.search(r"\bFAILED\b|\bfailed\b|error:", l, re.IGNORECASE)]
    if rc == 0 and not result.failed and not any(not s[1] for s in result.suites):
        result.status = "PASSED"
    else:
        result.status = "FAILED"
        if rc not in (0, None):
            result.details.append(f"make exited with status {rc}.")
        for line in failed_lines[:20]:
            result.details.append(f"- `{line}`")
        result.details.append("```text\n" + output[-6000:] + "\n```")
    if not result.suites:
        result.details.append("No host test summary lines were parsed.")
    return result


def find_qemu(kit_dir):
    names = ["qemu-system-x86_64.exe", "qemu-system-x86_64"]
    candidates = []
    if kit_dir:
        kit = Path(kit_dir)
        for base in (kit / "qemu", kit / "qemu" / "bin", kit):
            for name in names:
                candidates.append(base / name)
    for name in names:
        found = shutil.which(name)
        if found:
            candidates.append(Path(found))
    for c in candidates:
        try:
            if c.is_file():
                return str(c)
        except OSError:
            pass
    return None


class QMPClient:
    def __init__(self, port, timeout=15):
        self.sock = None
        self.f = None
        deadline = time.time() + timeout
        last = None
        while time.time() < deadline:
            try:
                self.sock = socket.create_connection(("127.0.0.1", port), timeout=1.0)
                break
            except OSError as exc:
                last = exc
                time.sleep(0.2)
        if self.sock is None:
            raise RuntimeError(f"could not connect to QMP port {port}: {last}")
        self.sock.settimeout(10.0)
        self.f = self.sock.makefile("rwb")
        greeting = self.f.readline()
        if not greeting:
            raise RuntimeError("QMP connection closed before greeting")
        # Consume greeting; actual responses are filtered per command.
        self.cmd("qmp_capabilities")

    def cmd(self, name, **arguments):
        msg = {"execute": name}
        if arguments:
            msg["arguments"] = arguments
        self.f.write((json.dumps(msg) + "\n").encode("utf-8"))
        self.f.flush()
        while True:
            line = self.f.readline()
            if not line:
                raise RuntimeError(f"QMP closed while waiting for {name}")
            obj = json.loads(line.decode("utf-8", "replace"))
            if "return" in obj or "error" in obj:
                if "error" in obj:
                    raise RuntimeError(f"QMP {name} failed: {obj['error']}")
                return obj.get("return")

    def key(self, qcode, hold=0.03):
        down = [{"type": "key", "data": {"down": True, "key": {"type": "qcode", "data": qcode}}}]
        up = [{"type": "key", "data": {"down": False, "key": {"type": "qcode", "data": qcode}}}]
        self.cmd("input-send-event", events=down)
        time.sleep(hold)
        self.cmd("input-send-event", events=up)
        time.sleep(0.05)

    def close(self):
        try:
            if self.f:
                self.f.close()
        except Exception:
            pass
        try:
            if self.sock:
                self.sock.close()
        except Exception:
            pass
        self.f = None
        self.sock = None


def pick_free_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]
    finally:
        s.close()


def build_qemu_args(qemu, iso, serial_log, port, accel):
    args = [qemu]
    share = Path(qemu).parent / "share"
    try:
        if share.is_dir():
            args += ["-L", str(share)]
    except OSError:
        pass
    args += [
        "-m", "1024",
        "-vga", "std",
        "-nic", "none",
        "-boot", "d",
        "-cdrom", str(iso),
        "-serial", f"file:{serial_log}",
        "-display", "none",
        "-no-reboot",
        "-qmp", f"tcp:127.0.0.1:{port},server,nowait",
    ]
    if accel:
        args += ["-accel", accel]
    return args


def qemu_cleanup(proc, qmp):
    if qmp:
        try:
            qmp.cmd("quit")
        except Exception:
            pass
        qmp.close()
    if proc is not None:
        try:
            proc.wait(timeout=5)
        except Exception:
            try:
                proc.terminate()
            except Exception:
                pass
            try:
                proc.wait(timeout=5)
            except Exception:
                try:
                    proc.kill()
                except Exception:
                    pass


def run_qemu_phase(iso, kit_dir, report_path, mode, timeout):
    result = PhaseResult("QEMU boot")
    if not iso.exists():
        result.reason = f"ISO not found: {iso}"
        return result
    qemu = find_qemu(kit_dir)
    if not qemu:
        result.reason = "qemu-system-x86_64 not found"
        return result

    report_dir = report_path.parent
    report_dir.mkdir(parents=True, exist_ok=True)
    serial_log = report_dir / "validation-serial.log"
    ppm_path = report_dir / "validation-screenshot.ppm"
    png_path = report_dir / "validation-screenshot.png"
    for p in (serial_log, ppm_path, png_path):
        try:
            if p.exists():
                p.unlink()
        except OSError:
            pass

    proc = None
    qmp = None
    stderr_log = report_dir / "validation-qemu-stderr.log"
    err_handle = None
    try:
        stderr_log.write_text("", encoding="utf-8")
        err_handle = open(stderr_log, "wb")
        port = pick_free_port()
        args = build_qemu_args(qemu, iso, serial_log, port, "tcg,thread=multi")
        result.commands.append(" ".join(args))
        proc = subprocess.Popen(args, stdout=subprocess.DEVNULL, stderr=err_handle)
        time.sleep(1.5)
        if proc.poll() is not None:
            # Fall back to plain TCG if multi-threaded TCG is unavailable.
            args = build_qemu_args(qemu, iso, serial_log, port, "tcg")
            result.commands.append(" ".join(args))
            proc = subprocess.Popen(args, stdout=subprocess.DEVNULL, stderr=err_handle)
            time.sleep(1.5)
            if proc.poll() is not None:
                result.status = "FAILED"
                result.failed = 1
                err_handle.flush()
                tail = stderr_log.read_text(encoding="utf-8", errors="replace")[-2000:]
                result.details.append(f"QEMU exited at startup with status {proc.returncode}.")
                if tail.strip():
                    result.details.append("QEMU stderr:\n\n```text\n" + tail + "\n```")
                return result

        qmp = QMPClient(port, timeout=20)
        start = time.time()
        deadline = start + max(timeout, 30)
        capture_delay = 60 if mode == "quick" else 90

        # Send a simple key sequence to accept/cross login/access a basic screen.
        key_plan = [(15, "ret"), (30, "spc"), (45, "ret"), (55, "spc")]
        for at, key in key_plan:
            wait_until = start + at
            if capture_delay > at:
                remaining = wait_until - time.time()
                if remaining > 0:
                    time.sleep(min(remaining, max(0, deadline - time.time())))
                if proc.poll() is not None:
                    break
                try:
                    qmp.key(key)
                except Exception as exc:
                    result.details.append(f"Key `{key}` failed: {exc}")

        wait = start + capture_delay - time.time()
        if wait > 0:
            time.sleep(min(wait, max(0, deadline - time.time())))

        if proc.poll() is None:
            try:
                qmp.cmd("screendump", filename=str(ppm_path))
                # Give QEMU a moment to flush the file.
                time.sleep(0.5)
            except Exception as exc:
                result.details.append(f"screendump failed: {exc}")

        # Stop the VM cleanly before reading the serial log.
        qemu_cleanup(proc, qmp)
        qmp = None
        proc = None

        screenshot = None
        if ppm_path.exists() and ppm_path.stat().st_size > 0:
            if Image is not None:
                try:
                    with Image.open(ppm_path) as im:
                        im.convert("RGB").save(png_path)
                    ppm_path.unlink()
                    screenshot = png_path
                except Exception as exc:
                    result.details.append(f"Pillow PPM->PNG conversion failed: {exc}")
                    screenshot = ppm_path
            else:
                screenshot = ppm_path
        else:
            result.details.append("No screendump was produced.")

        serial_text = ""
        if serial_log.exists():
            serial_text = serial_log.read_text(encoding="utf-8", errors="replace")

        fail_hits = []
        key_lines = []
        for line in serial_text.splitlines():
            for label, pat in FAIL_PATTERNS:
                if pat.search(line):
                    fail_hits.append((label, line.strip()))
            for label, pat in KEY_PATTERNS:
                if pat.search(line):
                    key_lines.append(line.strip())
                    break

        result.details.append(f"Screenshot: `{screenshot}`" if screenshot else "Screenshot: none")
        result.details.append(f"Serial log: `{serial_log}`")

        if fail_hits:
            result.status = "FAILED"
            result.failed = len(fail_hits)
            result.details.append("Failure patterns found in serial log:")
            for label, line in fail_hits[:40]:
                result.details.append(f"- [{label}] `{line}`")
        elif not serial_text.strip():
            result.status = "FAILED"
            result.failed = 1
            result.details.append("Serial log is empty.")
        elif screenshot is None:
            result.status = "FAILED"
            result.failed = 1
            result.details.append("Screendump missing; cannot confirm display.")
        else:
            result.status = "PASSED"
            result.passed = 1

        if key_lines:
            result.details.append("Key serial lines:")
            for line in key_lines[:30]:
                result.details.append(f"- `{line}`")
        if screenshot:
            result.screenshot = screenshot
        result.serial_log = serial_log
        return result
    except Exception as exc:
        result.status = "FAILED"
        result.failed = max(result.failed, 1)
        result.details.append(f"QEMU phase error: {exc}")
        return result
    finally:
        qemu_cleanup(proc, qmp)
        if err_handle is not None:
            try:
                err_handle.close()
            except Exception:
                pass


def write_report(report_path, iso, kit_dir, mode, timeout, commit, phases):
    report_path.parent.mkdir(parents=True, exist_ok=True)
    now = datetime.datetime.now().astimezone().strftime("%Y-%m-%d %H:%M:%S %Z")
    lines = []
    lines.append("# THE WRLD OS Validation Report")
    lines.append("")
    lines.append(f"- **Timestamp:** {now}")
    lines.append(f"- **Git commit:** `{commit}`")
    lines.append(f"- **ISO:** `{iso}`")
    lines.append(f"- **Kit dir:** `{kit_dir}`")
    lines.append(f"- **Mode:** `{mode}`")
    lines.append(f"- **Timeout:** {timeout}s")
    lines.append("")
    lines.append("## Summary")
    lines.append("")
    lines.append("| Phase | Result | Checks passed | Checks failed |")
    lines.append("| --- | --- | ---: | ---: |")
    for p in phases:
        lines.append(f"| {p.name} | {p.summary()} | {p.passed} | {p.failed} |")
    lines.append("")
    any_failed = any(p.status == "FAILED" for p in phases)
    lines.append(f"**Overall:** {'FAILED' if any_failed else 'PASSED (with skipped phases)' if any(p.status == 'SKIPPED' for p in phases) else 'PASSED'}")
    lines.append("")
    for p in phases:
        lines.append(f"## {p.name}: {p.summary()}")
        lines.append("")
        if p.reason:
            lines.append(f"Reason: {p.reason}")
            lines.append("")
        if p.commands:
            lines.append("Commands:")
            lines.append("")
            for c in p.commands:
                lines.append(f"```text\n{c}\n```")
            lines.append("")
        if p.suites:
            lines.append("| Suite | Result | Checks | Failed |")
            lines.append("| --- | --- | ---: | ---: |")
            for name, ok, checks, failures in p.suites:
                lines.append(f"| {name} | {'PASSED' if ok else 'FAILED'} | {checks} | {failures} |")
            lines.append("")
        for d in p.details:
            lines.append(d)
        if p.details:
            lines.append("")
    report_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return any_failed


def main(argv=None):
    parser = argparse.ArgumentParser(description="Automated validation runner for THE WRLD OS")
    parser.add_argument("--iso", default="wrldos64.iso", help="ISO image to boot (default: wrldos64.iso)")
    parser.add_argument("--kit-dir", default=r"D:\WRLD OS build VM", help="Build VM / QEMU kit directory")
    parser.add_argument("--report", default="build64/validation-report.md", help="Markdown report output path")
    parser.add_argument("--skip-host", action="store_true", help="Skip host test phase")
    parser.add_argument("--skip-qemu", action="store_true", help="Skip QEMU phase")
    parser.add_argument("--timeout", type=int, default=180, help="QEMU phase timeout in seconds (default: 180)")
    parser.add_argument("--mode", choices=["quick", "full"], default="quick", help="Validation mode (default: quick)")
    args = parser.parse_args(argv)

    iso = Path(args.iso)
    report = Path(args.report)
    commit = git_commit()

    phases = []
    if args.skip_host:
        host = PhaseResult("Host tests")
        host.reason = "skipped by --skip-host"
    else:
        host = run_host_phase(args.timeout)
    phases.append(host)

    if args.skip_qemu:
        qemu_res = PhaseResult("QEMU boot")
        qemu_res.reason = "skipped by --skip-qemu"
    else:
        qemu_res = run_qemu_phase(iso, args.kit_dir, report, args.mode, args.timeout)
    phases.append(qemu_res)

    any_failed = write_report(report, iso, args.kit_dir, args.mode, args.timeout, commit, phases)

    print("Validation summary:")
    for p in phases:
        print(f"  {p.name}: {p.summary()} [passed={p.passed} failed={p.failed}]")
    print(f"  Report: {report}")
    return 1 if any_failed else 0


if __name__ == "__main__":
    sys.exit(main())
