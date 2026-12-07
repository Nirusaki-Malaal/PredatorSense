#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Battle-test suite for scripts/tui-installer.py (unit, stream, dumb-term, PTY curses+SIGWINCH, and live check)."""

from __future__ import annotations

import fcntl
import importlib.util
import os
import pathlib
import pty
import select
import shutil
import struct
import subprocess
import sys
import tempfile
import termios
import time

ROOT = pathlib.Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "scripts/tui-installer.py"

spec = importlib.util.spec_from_file_location("tui_installer", SCRIPT)
assert spec and spec.loader
tui = importlib.util.module_from_spec(spec)
sys.modules["tui_installer"] = tui
spec.loader.exec_module(tui)


def test_probe_and_commands():
    with tempfile.TemporaryDirectory(prefix="predator-probe-") as tmp:
        r = pathlib.Path(tmp)
        (r / "sys/class/dmi/id").mkdir(parents=True)
        (r / "sys/class/dmi/id/sys_vendor").write_text("Acer\n")
        (r / "sys/class/dmi/id/product_name").write_text("Predator PHN16-71\n")
        (r / "etc").mkdir()
        (r / "etc/os-release").write_text('PRETTY_NAME="Nobara Linux 44 (KDE Plasma)"\n')
        (r / "proc").mkdir()
        (r / "proc/modules").write_text("acer_wmi 36864 0 - Live 0x0\n")
        (r / "run/systemd/system").mkdir(parents=True)
        # Mock kernel without libkernel.rmeta (Nobara)
        k1 = r / "lib/modules/7.3.4-202.nobara.fc44.x86_64/build"
        (k1 / "include/linux").mkdir(parents=True)
        (k1 / "include/linux/wmi.h").write_text("int wmidev_invoke_method(void);\n")
        # Mock kernel with libkernel.rmeta (Arch)
        k2 = r / "lib/modules/7.3.6-arch1-2/build"
        (k2 / "include/linux").mkdir(parents=True)
        (k2 / "include/linux/wmi.h").write_text("int wmidev_invoke_method(void);\n")
        (k2 / "rust").mkdir(parents=True)
        (k2 / "rust/libkernel.rmeta").write_text("meta")

        fake_which = lambda name: f"/usr/bin/{name}" if name in ("dnf", "cargo", "rustc", "cc", "make", "dkms", "openssl", "systemctl", "python3") else None
        probe = tui.probe_system(str(r), which=fake_which)
        assert probe.hardware_supported is True
        assert probe.pkg_manager == "dnf"
        assert probe.active_wmi_driver == "acer_wmi"
        assert "Nobara" in probe.os_name

        nobara_k = tui.current_kernel_info(probe, "7.3.4-202.nobara.fc44.x86_64")
        assert nobara_k.has_build and nobara_k.has_modern_wmi and not nobara_k.has_rust_meta
        assert "C driver" in nobara_k.effective_backend("auto")
        assert "missing libkernel.rmeta" in nobara_k.effective_backend("rust")

        arch_k = tui.current_kernel_info(probe, "7.3.6-arch1-2")
        assert "Rust driver" in arch_k.effective_backend("auto")
        assert "C driver" in arch_k.effective_backend("c")

        # Unsupported hardware detection
        (r / "sys/class/dmi/id/product_name").write_text("Predator PHN16-72\n")
        probe_bad = tui.probe_system(str(r), which=fake_which)
        assert probe_bad.hardware_supported is False

        # Command builder verification
        cfg = tui.InstallConfig(
            action="install",
            mode="kernel",
            kernel_release="7.3.4-202.nobara.fc44.x86_64",
            kernel_backend="c",
            install_deps=True,
            activate_next_boot=True,
            cycle_mode_key=False,
        )
        cmds = tui.build_commands(cfg, ROOT)
        assert len(cmds) == 1
        _, argv, need_sudo = cmds[0]
        assert need_sudo is True
        assert "--kernel-backend" in argv and "c" in argv
        assert "--install-deps" in argv
        assert "--activate-next-boot" in argv
        assert "--no-mode-cycle" in argv

        # Diagnosis hints
        hints_hdr = tui.diagnose_failure(["Missing kernel headers for 7.3.4"], 1, cfg, probe)
        assert any("dnf install kernel-devel" in h for h in hints_hdr)
        hints_rust = tui.diagnose_failure(["Kernel lacks prepared Rust metadata"], 1, cfg, probe)
        assert any("portable C fallback" in h for h in hints_rust)
        hints_hw = tui.diagnose_failure(["PredatorSense supports only Acer Predator PHN16-71."], 1, cfg, probe_bad)
        assert any("Hardware mismatch" in h for h in hints_hw)
        hints_cargo = tui.diagnose_failure(["error: failed to open `/home/u/.cargo/registry/cache/foo.crate`: Permission denied"], 101, cfg, probe)
        assert any("chown" in h for h in hints_cargo)

        # Progress tracker monotonicity & bar rendering
        tr = tui.ProgressTracker("install", 1)
        tr.start_step(1, "Install PredatorSense")
        assert tr.percent == 5
        for sample in (
            "Preflight passed: kernel (auto)",
            "    Updating crates.io index",
            "   Compiling predator-core v0.6.1",
            "    Finished `release` profile",
            "Note: Kernel 7.3.4 building C fallback module",
            "  MODPOST Module.symvers",
            "dkms install --force -m predatrix_sense",
            "Reloading predatrix_sense kernel module...",
            "==> Done.",
        ):
            prev = tr.percent
            tr.observe(sample)
            assert tr.percent >= prev
        assert tr.percent == 100
        bar = tr.render_bar(80)
        assert "100%" in bar and "#" in bar
    print("Probe, command builder, and error diagnosis unit tests passed.")


def test_stream_process_edge_cases():
    # 1. ANSI stripping, CR normalization, non-UTF8 bytes
    lines: list[tuple[str, bool]] = []
    script = (
        "import sys; "
        "sys.stdout.buffer.write(b'\\x1b[32mOK\\x1b[0m\\n'); "
        "sys.stdout.buffer.write(b'progress 10%\\rprogress 90%\\n'); "
        "sys.stdout.buffer.write(b'binary\\xff\\xfeend\\n'); "
        "sys.stdout.buffer.write(b'no_trailing_nl')"
    )
    rc = tui.stream_process([sys.executable, "-c", script], ROOT, lambda t, r: lines.append((t, r)), lambda: False)
    assert rc == 0
    texts = [t for t, _ in lines]
    assert "OK" in texts
    assert any("progress 90%" in t for t in texts)
    assert any(r for _, r in lines), "CR update should set replace_last=True"
    assert any("binary" in t and "end" in t for t in texts)
    assert "no_trailing_nl" in texts

    # 2. Process group cancellation must terminate cleanly with rc=130
    cancel_at = time.monotonic() + 0.15
    rc_cancel = tui.stream_process(
        [sys.executable, "-c", "import time; print('started', flush=True); time.sleep(30)"],
        ROOT,
        lambda _t, _r: None,
        lambda: time.monotonic() >= cancel_at,
    )
    assert rc_cancel == 130
    print("Stream process (ANSI, CR, non-UTF8, process-group cancel) tests passed.")


def set_winsize(fd: int, rows: int, cols: int):
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))


def run_in_pty(env_overrides: dict[str, str], args: list[str], rows: int, cols: int, actions: list[tuple[float, bytes]]) -> tuple[int, str]:
    master, slave = pty.openpty()
    set_winsize(slave, rows, cols)
    env = os.environ.copy()
    env.update(env_overrides)
    proc = subprocess.Popen(
        [sys.executable, str(SCRIPT), "--source-dir", str(ROOT), *args],
        stdin=slave,
        stdout=slave,
        stderr=slave,
        env=env,
        start_new_session=True,
    )
    os.close(slave)
    output = bytearray()
    start = time.monotonic()
    idx = 0
    try:
        while True:
            now = time.monotonic() - start
            while idx < len(actions) and now >= actions[idx][0]:
                payload = actions[idx][1]
                if payload == b"__RESIZE_SMALL__":
                    set_winsize(master, 10, 30)
                    os.killpg(proc.pid, 28)  # SIGWINCH
                elif payload == b"__RESIZE_LARGE__":
                    set_winsize(master, 35, 110)
                    os.killpg(proc.pid, 28)
                else:
                    os.write(master, payload)
                idx += 1
            r, _, _ = select.select([master], [], [], 0.05)
            if r:
                try:
                    chunk = os.read(master, 4096)
                    if chunk:
                        output.extend(chunk)
                except OSError:
                    break
            if proc.poll() is not None and idx >= len(actions):
                # Drain any remaining bytes
                while select.select([master], [], [], 0.02)[0]:
                    try:
                        chunk = os.read(master, 4096)
                        if not chunk:
                            break
                        output.extend(chunk)
                    except OSError:
                        break
                break
            if time.monotonic() - start > 15.0:
                proc.kill()
                raise TimeoutError("PTY test timed out")
    finally:
        os.close(master)
    return proc.wait(), output.decode("utf-8", errors="replace")


def test_pty_modes():
    # A. Dumb terminal (TERM=dumb): toggle deps, open advanced submenu & dry-run, run install dry-run, quit
    rc, out = run_in_pty(
        {"TERM": "dumb", "NO_COLOR": "1"},
        ["--dry-run"],
        24,
        80,
        [(0.2, b"t\n"), (0.3, b"5\n"), (0.4, b"3\n"), (0.5, b"b\n"), (0.6, b"1\n"), (0.9, b"q\n")],
    )
    assert rc == 0, f"TERM=dumb exited {rc}: {out}"
    assert "PredatorSense Setup" in out
    assert "[dry-run]" in out
    assert "100%" in out and "#" in out
    assert "\x1b[?1049h" not in out, "Dumb terminal must not receive alternate-screen ANSI escapes"

    # B. Tiny terminal (40x12) auto-falls back to plain mode cleanly
    rc, out = run_in_pty(
        {"TERM": "xterm-256color"},
        ["--dry-run"],
        12,
        40,
        [(0.25, b"1\n"), (0.5, b"q\n")],
    )
    assert rc == 0 and "PredatorSense Setup" in out and "[dry-run]" in out

    # C. Full curses TUI (100x32) + navigation + SIGWINCH tiny/restore + advanced + dry-run
    rc, out = run_in_pty(
        {"TERM": "xterm-256color"},
        ["--dry-run"],
        32,
        100,
        [
            (0.25, b"a"),             # open advanced
            (0.35, b"j"),             # move down
            (0.45, b" "),             # toggle mode
            (0.55, b"__RESIZE_SMALL__"),
            (0.70, b"__RESIZE_LARGE__"),
            (0.85, b"a"),             # back to simple view
            (0.95, b"\n"),            # execute Install PredatorSense (dry-run)
            (1.25, b"\n"),            # back from progress view
            (1.40, b"q"),             # quit
        ],
    )
    assert rc == 0, f"Curses TUI exited {rc}"
    assert "Traceback" not in out
    assert "dry-run" in out

    # D. Switch from curses TUI to Plain Mode via 'p'
    rc, out = run_in_pty(
        {"TERM": "xterm-256color"},
        ["--dry-run"],
        30,
        100,
        [(0.25, b"p"), (0.50, b"q\n")],
    )
    assert rc == 0 and "PredatorSense Setup" in out and "Traceback" not in out

    # D2. Monochrome vt100 + NO_COLOR in curses PTY
    rc, out = run_in_pty(
        {"TERM": "vt100", "NO_COLOR": "1"},
        ["--dry-run"],
        28,
        90,
        [(0.25, b"j"), (0.35, b"q")],
    )
    assert rc == 0 and "Traceback" not in out

    # D2b. Unknown/broken TERM terminfo must auto-fallback to plain mode without crash
    rc, out = run_in_pty(
        {"TERM": "nonexistent-terminfo-xyz"},
        ["--dry-run"],
        28,
        90,
        [(0.25, b"1\n"), (0.50, b"q\n")],
    )
    assert rc == 0 and "PredatorSense Setup" in out and "Traceback" not in out

    # D3. Missing sudo executable handled cleanly without crash + SudoSession askpass server
    sess = tui.ensure_sudo(False)
    assert sess is not None
    sess.close()
    orig_path = os.environ.get("PATH", "")
    os.environ["PATH"] = ""
    try:
        if os.geteuid() != 0:
            assert tui.ensure_sudo(True) is None
    finally:
        os.environ["PATH"] = orig_path

    ask_sess = tui.SudoSession("test-secret-pw")
    try:
        assert ask_sess.askpass_path is not None and ask_sess.askpass_path.exists()
        assert (ask_sess.askpass_path.parent.stat().st_mode & 0o777) == 0o700
        out_pw = subprocess.check_output(
            [str(ask_sess.askpass_path)],
            stdin=subprocess.DEVNULL,
            start_new_session=True,
            text=True,
        )
        assert out_pw == "test-secret-pw\n"
    finally:
        ask_dir = ask_sess.askpass_path.parent
        ask_sess.close()
        assert not ask_dir.exists()

    # E. Piped non-TTY stdin with invalid input spam + EOF
    res = subprocess.run(
        [sys.executable, str(SCRIPT), "--source-dir", str(ROOT), "--dry-run"],
        input="invalid\n99\n\n",
        text=True,
        capture_output=True,
        timeout=10,
    )
    assert res.returncode == 0
    assert "Invalid selection" in res.stdout
    assert "Traceback" not in res.stderr
    print("PTY tests (TERM=dumb, tiny 40x12, curses+SIGWINCH, curses->plain, piped EOF/spam) passed.")


def test_real_preflight_integration():
    # F. Real preflight check (non-interactive)
    res = subprocess.run(
        [sys.executable, str(SCRIPT), "--source-dir", str(ROOT), "--non-interactive", "--action", "check"],
        text=True,
        capture_output=True,
        timeout=15,
    )
    if (pathlib.Path("/sys/class/dmi/id/sys_vendor").exists()
        and pathlib.Path("/sys/class/dmi/id/sys_vendor").read_text().strip() == "Acer"
        and pathlib.Path("/sys/class/dmi/id/product_name").read_text().strip() == "Predator PHN16-71"):
        assert res.returncode == 0, f"Real preflight check failed: {res.stdout}\n{res.stderr}"
        assert "Preflight passed:" in res.stdout
    else:
        assert res.returncode != 0
        assert "[hint]" in res.stdout

    # G. Real missing-kernel-headers failure diagnosis
    res_bad = subprocess.run(
        [sys.executable, str(SCRIPT), "--source-dir", str(ROOT), "--non-interactive", "--action", "check", "--kernel-release", "nonexistent-99.0"],
        text=True,
        capture_output=True,
        timeout=15,
    )
    assert res_bad.returncode != 0
    assert "[hint]" in res_bad.stdout
    assert "[log] Saved to:" in res_bad.stdout

    # H. bootstrap.sh -> TUI PTY launch and exit
    master, slave = pty.openpty()
    set_winsize(slave, 30, 100)
    env = os.environ.copy()
    env["TERM"] = "xterm-256color"
    p = subprocess.Popen(
        ["bash", str(ROOT / "bootstrap.sh")],
        stdin=slave,
        stdout=slave,
        stderr=slave,
        env=env,
        start_new_session=True,
    )
    os.close(slave)
    time.sleep(0.5)
    os.write(master, b"q")
    boot_out = bytearray()
    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline:
        r, _, _ = select.select([master], [], [], 0.1)
        if r:
            try:
                d = os.read(master, 4096)
                if not d:
                    break
                boot_out.extend(d)
            except OSError:
                break
        if p.poll() is not None:
            break
    os.close(master)
    rc_boot = p.wait()
    boot_txt = boot_out.decode("utf-8", errors="replace")
    assert rc_boot == 0, f"bootstrap.sh PTY failed rc={rc_boot}: {boot_txt}"
    assert "unbound variable" not in boot_txt and "Traceback" not in boot_txt
    assert "PredatorSense Setup" in boot_txt

    print("Real preflight & error-diagnosis integration tests passed.")


def main():
    test_probe_and_commands()
    test_stream_process_edge_cases()
    test_pty_modes()
    test_real_preflight_integration()
    print("All TUI & dumb-terminal installer battle-tests passed.")


if __name__ == "__main__":
    main()
