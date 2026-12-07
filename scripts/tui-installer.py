#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Interactive TUI & plain-text installer for PredatorSense (PHN16-71)."""

from __future__ import annotations

import argparse
from dataclasses import dataclass, field
import datetime
import errno
import getpass
import os
import pathlib
import re
import selectors
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from typing import Callable, Optional

try:
    import curses
except ImportError:
    curses = None  # type: ignore[assignment]

ANSI_RE = re.compile(r"\x1b(?:\[[0-9;?]*[ -/]*[@-~]|\][^\x07\x1b]*(?:\x07|\x1b\\)|[@-Z\\-_])")
VALID_KERNEL_RE = re.compile(r"^[A-Za-z0-9_.+-]+$")

ACTIONS = [
    ("install", "Install PredatorSense"),
    ("update", "Update PredatorSense"),
    ("check", "Check System Readiness"),
    ("uninstall", "Uninstall PredatorSense"),
    ("activate_next_boot", "Configure Next-Boot Driver Only"),
    ("uninstall_kernel", "Revert Kernel Driver Only"),
]

PRIMARY_ACTIONS = [
    ("install", "Install PredatorSense", "Driver, daemon, system tray & app"),
    ("update", "Update PredatorSense", "Rebuild & restart, keep saved settings"),
    ("check", "Check System Readiness", "Read-only diagnostic check"),
    ("uninstall", "Uninstall PredatorSense", "Remove app & restore defaults"),
]

BACKENDS = ["auto", "c", "rust"]
MODES = ["kernel", "userspace"]


@dataclass
class KernelInfo:
    release: str
    has_build: bool = False
    has_rust_meta: bool = False
    has_modern_wmi: bool = False

    def effective_backend(self, requested: str) -> str:
        if requested == "c":
            return "C driver"
        if requested == "rust":
            return "Rust driver" if self.has_rust_meta else "Rust (missing libkernel.rmeta)"
        return "Rust driver" if self.has_rust_meta else "C driver (auto fallback)"


@dataclass
class SystemProbe:
    sys_vendor: str = ""
    product_name: str = ""
    hardware_supported: bool = False
    os_name: str = "Linux"
    pkg_manager: str = "none"
    current_kernel: str = ""
    kernels: list[KernelInfo] = field(default_factory=list)
    active_wmi_driver: str = "none"
    installed_service: bool = False
    exclusive_conf: bool = False
    secure_boot: str = "unknown"
    systemd_running: bool = False
    gtk4_version: str = "missing"
    tools: dict[str, bool] = field(default_factory=dict)
    bindgen_path: str = ""


@dataclass
class InstallConfig:
    action: str = "install"
    mode: str = "kernel"
    kernel_release: str = ""
    kernel_backend: str = "auto"
    install_deps: bool = True
    activate_next_boot: bool = True
    cycle_mode_key: bool = True
    verbose: bool = False
    dry_run: bool = False


def read_text(path: pathlib.Path) -> str:
    try:
        return path.read_text(encoding="utf-8", errors="replace").strip()
    except OSError:
        return ""


def detect_pkg_manager(which: Callable[[str], Optional[str]] = shutil.which) -> str:
    for mgr in ("pacman", "dnf", "apt-get", "zypper"):
        if which(mgr):
            return mgr
    return "none"


def detect_os_name(root: pathlib.Path) -> str:
    os_release = read_text(root / "etc/os-release")
    for line in os_release.splitlines():
        if line.startswith("PRETTY_NAME="):
            return line.split("=", 1)[1].strip().strip('"')
    return "Linux"


def detect_secure_boot(root: pathlib.Path, which: Callable[[str], Optional[str]]) -> str:
    efi_dir = root / "sys/firmware/efi"
    if not efi_dir.exists():
        return "legacy-bios"
    efivars = root / "sys/firmware/efi/efivars"
    if efivars.is_dir():
        for entry in efivars.iterdir():
            if entry.name.startswith("SecureBoot-"):
                try:
                    data = entry.read_bytes()
                    if len(data) >= 5:
                        return "enabled" if data[4] == 1 else "disabled"
                except OSError:
                    pass
    if which("mokutil"):
        try:
            out = subprocess.check_output(["mokutil", "--sb-state"], text=True, stderr=subprocess.DEVNULL, timeout=2)
            if "SecureBoot enabled" in out:
                return "enabled"
            if "SecureBoot disabled" in out:
                return "disabled"
        except (OSError, subprocess.SubprocessError):
            pass
    return "unknown"


def probe_kernels(root: pathlib.Path, current_kernel: str) -> list[KernelInfo]:
    modules_dir = root / "lib/modules"
    found: dict[str, KernelInfo] = {}
    if modules_dir.is_dir():
        for entry in sorted(modules_dir.iterdir()):
            if not entry.is_dir() or not VALID_KERNEL_RE.match(entry.name):
                continue
            build = entry / "build"
            has_build = build.is_dir()
            has_rust = (build / "rust/libkernel.rmeta").is_file()
            wmi_h = build / "include/linux/wmi.h"
            has_wmi = False
            if wmi_h.is_file():
                has_wmi = "wmidev_invoke_method" in read_text(wmi_h)
            found[entry.name] = KernelInfo(
                release=entry.name,
                has_build=has_build,
                has_rust_meta=has_rust,
                has_modern_wmi=has_wmi,
            )
    if current_kernel and current_kernel not in found:
        found[current_kernel] = KernelInfo(release=current_kernel)
    ordered: list[KernelInfo] = []
    if current_kernel in found:
        ordered.append(found.pop(current_kernel))
    for k in sorted(found):
        ordered.append(found[k])
    return ordered


def probe_system(root_path: str = "/", which: Callable[[str], Optional[str]] = shutil.which) -> SystemProbe:
    root = pathlib.Path(root_path)
    vendor = read_text(root / "sys/class/dmi/id/sys_vendor")
    product = read_text(root / "sys/class/dmi/id/product_name")
    cur_kver = os.uname().release

    proc_modules = read_text(root / "proc/modules")
    active_wmi = "none"
    for mod in ("predatrix_sense", "linuwu_sense", "acer_wmi"):
        if re.search(rf"^{re.escape(mod)}\b", proc_modules, re.MULTILINE):
            active_wmi = mod
            break

    tools = {}
    for tool in ("cargo", "rustc", "cc", "make", "pkg-config", "dkms", "openssl", "mokutil", "systemctl", "python3"):
        tools[tool] = bool(which(tool))

    bindgen = os.environ.get("BINDGEN", "")
    if not (bindgen and os.access(bindgen, os.X_OK)):
        local_bg = root / "usr/local/lib/predator-sense/bindgen"
        if local_bg.is_file() and os.access(local_bg, os.X_OK):
            bindgen = str(local_bg)
        else:
            bindgen = which("bindgen") or ""

    gtk4_ver = "missing"
    if tools["pkg-config"]:
        try:
            if subprocess.run(["pkg-config", "--atleast-version=4.10", "gtk4"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=2).returncode == 0:
                gtk4_ver = subprocess.check_output(["pkg-config", "--modversion", "gtk4"], text=True, stderr=subprocess.DEVNULL, timeout=2).strip()
            else:
                ver = subprocess.check_output(["pkg-config", "--modversion", "gtk4"], text=True, stderr=subprocess.DEVNULL, timeout=2).strip()
                gtk4_ver = f"{ver} (<4.10)"
        except (OSError, subprocess.SubprocessError):
            gtk4_ver = "missing"

    return SystemProbe(
        sys_vendor=vendor or "unknown",
        product_name=product or "unknown",
        hardware_supported=(vendor == "Acer" and product == "Predator PHN16-71"),
        os_name=detect_os_name(root),
        pkg_manager=detect_pkg_manager(which),
        current_kernel=cur_kver,
        kernels=probe_kernels(root, cur_kver),
        active_wmi_driver=active_wmi,
        installed_service=(root / "etc/systemd/system/predator-sense.service").exists(),
        exclusive_conf=(root / "etc/modprobe.d/predator-sense-exclusive.conf").exists(),
        secure_boot=detect_secure_boot(root, which),
        systemd_running=(root / "run/systemd/system").is_dir(),
        gtk4_version=gtk4_ver,
        tools=tools,
        bindgen_path=bindgen,
    )


def build_commands(cfg: InstallConfig, source_dir: pathlib.Path) -> list[tuple[str, list[str], bool]]:
    """Return list of (label, argv, needs_sudo)."""
    install_sh = str(source_dir / "install.sh")
    activate_sh = str(source_dir / "scripts/activate-kernel.sh")
    uninstall_sh = str(source_dir / "scripts/uninstall.sh")

    if cfg.action == "check":
        argv = ["bash", install_sh, "--check", "--kernel-release", cfg.kernel_release, "--kernel-backend", cfg.kernel_backend]
        if cfg.mode == "userspace":
            argv.append("--userspace-only")
        return [("Check system readiness", argv, False)]

    if cfg.action == "activate_next_boot":
        return [("Configure exclusive next-boot driver", ["sudo", "bash", activate_sh, "--next-boot"], True)]

    if cfg.action == "uninstall":
        return [("Uninstall PredatorSense", ["sudo", "bash", uninstall_sh], True)]

    if cfg.action == "uninstall_kernel":
        return [("Revert kernel driver", ["sudo", "bash", uninstall_sh, "--kernel-only"], True)]

    argv = ["bash", install_sh, "--kernel-release", cfg.kernel_release, "--kernel-backend", cfg.kernel_backend]
    if cfg.mode == "userspace":
        argv.append("--userspace-only")
    if cfg.install_deps:
        argv.append("--install-deps")
    if cfg.mode == "kernel" and cfg.activate_next_boot:
        argv.append("--activate-next-boot")
    if cfg.mode == "kernel" and not cfg.cycle_mode_key:
        argv.append("--no-mode-cycle")

    label = "Update PredatorSense" if cfg.action == "update" else "Install PredatorSense"
    cmds: list[tuple[str, list[str], bool]] = [(label, argv, True)]
    if cfg.action == "update":
        cmds.append(("Restart predator-sense.service", ["sudo", "systemctl", "restart", "predator-sense.service"], True))
    return cmds


def diagnose_failure(lines: list[str], rc: int, cfg: InstallConfig, probe: SystemProbe) -> list[str]:
    joined = "\n".join(lines[-80:])
    hints: list[str] = [f"Failed with exit code {rc}."]
    if "PredatorSense supports only Acer Predator PHN16-71" in joined:
        hints.append(f"Hardware mismatch ({probe.sys_vendor} {probe.product_name}). Only Acer Predator PHN16-71 is supported.")
    elif "Missing kernel headers" in joined or "No rule to make target" in joined:
        pkg_hint = {
            "dnf": f"sudo dnf install kernel-devel-{cfg.kernel_release}",
            "pacman": "sudo pacman -S linux-headers",
            "apt-get": f"sudo apt-get install linux-headers-{cfg.kernel_release}",
            "zypper": "sudo zypper install kernel-default-devel",
        }.get(probe.pkg_manager, "Install matching kernel headers for your running kernel")
        hints.append(f"Kernel headers missing for {cfg.kernel_release}. Install them first: {pkg_hint}")
    elif "lacks prepared Rust metadata" in joined or "CONFIG_RUST=y" in joined:
        hints.append("Rust kernel metadata is absent on this kernel. Use 'auto' or 'c' (portable C fallback) in Advanced Options.")
    elif "bindgen is required" in joined:
        hints.append("bindgen is missing for Rust kernel builds. Enable 'Auto-install missing build tools' or switch backend to 'c'.")
    elif "GTK 4.10" in joined or "Missing:" in joined:
        hints.append("Build packages are missing. Enable 'Auto-install missing build tools' and run again.")
    elif "Run as a regular user" in joined:
        hints.append("Run without sudo; the installer will ask for your password only when needed.")
    elif "Secure Boot" in joined or "MOK" in joined:
        hints.append("Secure Boot MOK enrollment is needed. Run the printed 'sudo mokutil --import ...' command and reboot.")
    elif ".cargo" in joined and "Permission denied" in joined:
        hints.append('~/.cargo contains non-writable (likely root-owned) directories. Fix with: sudo chown -R "$USER:$USER" ~/.cargo')
    elif "sudo:" in joined or "password" in joined.lower() or "Authentication failure" in joined:
        hints.append("sudo password check failed or was cancelled.")
    elif "systemd" in joined.lower() and "requires systemd" in joined.lower():
        hints.append("systemd is required.")
    else:
        hints.append("Check the saved log file for the exact error.")
    return hints


def open_log_file() -> tuple[Optional[pathlib.Path], Optional[object]]:
    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    cache_home = os.environ.get("XDG_CACHE_HOME") or os.path.join(os.path.expanduser("~"), ".cache")
    candidates = [
        pathlib.Path(cache_home) / "predator-sense" / f"install-{stamp}.log",
        pathlib.Path(tempfile.gettempdir()) / f"predator-sense-install-{stamp}.log",
    ]
    for path in candidates:
        try:
            path.parent.mkdir(parents=True, exist_ok=True)
            fh = open(path, "w", encoding="utf-8", errors="replace")
            return path, fh
        except OSError:
            continue
    return None, None


def clean_line(raw: str) -> str:
    return ANSI_RE.sub("", raw).rstrip("\r\n")


def stream_process(
    argv: list[str],
    cwd: pathlib.Path,
    on_line: Callable[[str, bool], None],
    cancel_check: Callable[[], bool],
    extra_env: Optional[dict[str, str]] = None,
) -> int:
    """Run argv, streaming lines (with CR overwrite flag) and honoring cancellation."""
    env = os.environ.copy()
    env["TERM"] = "dumb"
    env["NO_COLOR"] = "1"
    env["CARGO_TERM_COLOR"] = "never"
    if extra_env:
        env.update(extra_env)
    if argv and argv[0] == "sudo" and env.get("SUDO_ASKPASS") and "-A" not in argv[1:3]:
        argv = ["sudo", "-A", *argv[1:]]

    proc = subprocess.Popen(
        argv,
        cwd=str(cwd),
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        stdin=subprocess.DEVNULL,
        start_new_session=True,
    )
    assert proc.stdout is not None
    fd = proc.stdout.fileno()
    os.set_blocking(fd, False)
    sel = selectors.DefaultSelector()
    sel.register(fd, selectors.EVENT_READ)

    buf = b""
    last_was_cr = False

    def flush_chunk(text_chunk: str, is_cr: bool) -> None:
        nonlocal last_was_cr
        cleaned = clean_line(text_chunk)
        if not cleaned and is_cr:
            return
        on_line(cleaned, last_was_cr and not is_cr)
        last_was_cr = is_cr

    try:
        while True:
            if cancel_check():
                try:
                    os.killpg(proc.pid, signal.SIGTERM)
                except ProcessLookupError:
                    pass
                deadline = time.monotonic() + 2.0
                while proc.poll() is None and time.monotonic() < deadline:
                    time.sleep(0.05)
                if proc.poll() is None:
                    try:
                        os.killpg(proc.pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                return 130

            events = sel.select(timeout=0.1)
            if not events:
                if proc.poll() is not None:
                    break
                continue
            try:
                chunk = os.read(fd, 4096)
            except BlockingIOError:
                continue
            except OSError as exc:
                if exc.errno == errno.EIO:
                    break
                raise
            if not chunk:
                break
            buf += chunk
            while True:
                nl = buf.find(b"\n")
                cr = buf.find(b"\r")
                if nl == -1 and cr == -1:
                    break
                if cr != -1 and (nl == -1 or cr < nl):
                    part = buf[:cr].decode("utf-8", errors="replace")
                    if cr + 1 < len(buf) and buf[cr + 1 : cr + 2] == b"\n":
                        buf = buf[cr + 2 :]
                        flush_chunk(part, False)
                    else:
                        buf = buf[cr + 1 :]
                        if clean_line(part):
                            on_line(clean_line(part), last_was_cr)
                            last_was_cr = True
                else:
                    part = buf[:nl].decode("utf-8", errors="replace")
                    buf = buf[nl + 1 :]
                    on_line(clean_line(part), last_was_cr)
                    last_was_cr = False

        if buf:
            on_line(clean_line(buf.decode("utf-8", errors="replace")), last_was_cr)
        return proc.wait()
    finally:
        sel.close()
        if proc.stdout:
            proc.stdout.close()


class SudoSession:
    """In-memory SUDO_ASKPASS Unix-socket provider for detached-session sudo."""

    def __init__(self, secret: Optional[str] = None) -> None:
        self._secret = secret
        self._dir: Optional[pathlib.Path] = None
        self._sock: Optional[socket.socket] = None
        self._stop = threading.Event()
        self._thread: Optional[threading.Thread] = None
        self.askpass_path: Optional[pathlib.Path] = None
        if secret is not None:
            self._start()

    def _start(self) -> None:
        tmp = pathlib.Path(tempfile.mkdtemp(prefix="predator-ask-"))
        os.chmod(tmp, 0o700)
        sock_path = tmp / "ask.sock"
        ask_path = tmp / "askpass.py"

        srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        srv.bind(str(sock_path))
        os.chmod(sock_path, 0o600)
        srv.listen(4)
        srv.settimeout(0.2)

        ask_path.write_text(
            f"#!{sys.executable}\n"
            "import socket, sys\n"
            f"s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)\n"
            f"s.connect({repr(str(sock_path))})\n"
            "data = s.recv(4096)\n"
            "s.close()\n"
            "sys.stdout.buffer.write(data)\n",
            encoding="utf-8",
        )
        os.chmod(ask_path, 0o700)

        def serve() -> None:
            while not self._stop.is_set():
                try:
                    conn, _ = srv.accept()
                except socket.timeout:
                    continue
                except OSError:
                    break
                try:
                    if hasattr(socket, "SO_PEERCRED"):
                        creds = conn.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, struct.calcsize("3i"))
                        _, uid, _ = struct.unpack("3i", creds)
                        if uid != os.getuid():
                            continue
                    if self._secret is not None:
                        conn.sendall((self._secret + "\n").encode("utf-8"))
                except OSError:
                    pass
                finally:
                    conn.close()

        self._dir = tmp
        self._sock = srv
        self.askpass_path = ask_path
        self._thread = threading.Thread(target=serve, daemon=True)
        self._thread.start()

    def env(self) -> dict[str, str]:
        if self.askpass_path:
            return {"SUDO_ASKPASS": str(self.askpass_path)}
        return {}

    def close(self) -> None:
        self._stop.set()
        self._secret = None
        if self._sock is not None:
            try:
                self._sock.close()
            except OSError:
                pass
        if self._thread is not None:
            self._thread.join(timeout=1.0)
        if self._dir is not None and self._dir.exists():
            shutil.rmtree(self._dir, ignore_errors=True)


def ensure_sudo(
    need_sudo: bool,
    leave_curses: Optional[Callable[[], None]] = None,
    enter_curses: Optional[Callable[[], None]] = None,
) -> Optional[SudoSession]:
    if not need_sudo or os.geteuid() == 0:
        return SudoSession(None)
    try:
        # Probe in detached session (matches stream_process + tty_tickets behavior).
        if (
            subprocess.run(
                ["sudo", "-n", "true"],
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                start_new_session=True,
            ).returncode
            == 0
        ):
            return SudoSession(None)
    except OSError:
        return None

    if leave_curses:
        leave_curses()
    try:
        print("\n[PredatorSense] Root privileges are required for system installation.")
        for attempt in range(3):
            pw = getpass.getpass("[PredatorSense] Sudo password (hidden, Ctrl+C to cancel): ")
            if not pw:
                return None
            check = subprocess.run(
                ["sudo", "-S", "-k", "-v"],
                input=pw + "\n",
                text=True,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            if check.returncode == 0:
                return SudoSession(pw)
            if attempt < 2:
                print("[PredatorSense] Incorrect password, try again.")
        return None
    except (KeyboardInterrupt, EOFError, OSError):
        return None
    finally:
        if enter_curses:
            enter_curses()


def is_dumb_terminal(force_plain: bool) -> bool:
    if force_plain or curses is None:
        return True
    if not (sys.stdin.isatty() and sys.stdout.isatty()):
        return True
    term = os.environ.get("TERM", "").strip().lower()
    if term in ("", "dumb", "unknown"):
        return True
    cols, lines = shutil.get_terminal_size((80, 24))
    if cols < 68 or lines < 18:
        return True
    return False


def current_kernel_info(probe: SystemProbe, release: str) -> KernelInfo:
    for k in probe.kernels:
        if k.release == release:
            return k
    return KernelInfo(release=release)


class ProgressTracker:
    """Monotonic milestone progress tracker derived from installer log lines."""

    def __init__(self, action: str, total_steps: int) -> None:
        self.action = action
        self.total_steps = max(1, total_steps)
        self.step = 0
        self.percent = 0
        self.stage = "Starting..."
        self._compile_ticks = 0

    def start_step(self, step: int, label: str) -> None:
        self.step = step
        self.stage = label
        base = int(((step - 1) / self.total_steps) * 100)
        if base > self.percent:
            self.percent = base
        if self.percent == 0:
            self.percent = 5

    def observe(self, line: str) -> bool:
        """Update progress from a log line. Returns True if milestone pct changed."""
        prev = self.percent
        if self.action in ("install", "update"):
            if "Preflight passed:" in line:
                self._advance(20, "Preflight passed")
            elif "Updating crates.io index" in line:
                self._advance(25, "Updating crate index")
            elif "Downloading crates" in line or "Downloaded " in line:
                self._advance(32, "Downloading dependencies")
            elif line.lstrip().startswith("Compiling "):
                self._compile_ticks += 1
                pct = min(58, 35 + self._compile_ticks // 4)
                self._advance(pct, "Compiling Rust workspace")
            elif line.lstrip().startswith("Finished "):
                self._advance(60, "Workspace built")
            elif "building C fallback" in line or "generate-bindings" in line or "CC [M]" in line:
                self._advance(68, "Building kernel module")
            elif "MODPOST" in line or "LD [M]" in line or "BTF [M]" in line:
                self._advance(75, "Kernel module built")
            elif "dkms " in line.lower() or "Signing" in line or "Public certificate" in line:
                self._advance(84, "Installing & signing DKMS module")
            elif "Reloading predatrix_sense" in line or "Loading predatrix_sense" in line:
                self._advance(92, "Loading kernel driver")
            elif "Installed. Binaries updated" in line:
                self._advance(96, "Finalizing services")
        elif self.action == "check":
            if "Preflight passed:" in line:
                self._advance(95, "Preflight passed")
        elif self.action in ("uninstall", "uninstall_kernel", "activate_next_boot"):
            if "dkms remove" in line.lower() or "scheduled for next boot" in line:
                self._advance(80, "Updating driver configuration")

        if "==> Done." in line or "[dry-run" in line:
            self._advance(100, "Completed")
        return self.percent != prev

    def finish(self, rc: int) -> None:
        if rc == 0:
            self.percent = 100
            self.stage = "Completed"
        else:
            self.stage = f"Failed (exit {rc})"

    def _advance(self, pct: int, stage: str) -> None:
        if pct > self.percent:
            self.percent = pct
        self.stage = stage

    def render_bar(self, width: int) -> str:
        bar_w = max(10, min(32, width - 34))
        filled = round(bar_w * self.percent / 100)
        bar = "#" * filled + "-" * (bar_w - filled)
        return f"[{bar}] {self.percent:3d}%  {self.stage}"


def run_pipeline(
    cfg: InstallConfig,
    probe: SystemProbe,
    source_dir: pathlib.Path,
    emit: Callable[[str, bool], None],
    cancel_check: Callable[[], bool],
    leave_curses: Optional[Callable[[], None]] = None,
    enter_curses: Optional[Callable[[], None]] = None,
    tracker: Optional[ProgressTracker] = None,
) -> tuple[int, list[str], Optional[pathlib.Path]]:
    cmds = build_commands(cfg, source_dir)
    if tracker is None:
        tracker = ProgressTracker(cfg.action, len(cmds))
    needs_sudo = any(s for _, _, s in cmds)
    log_path, log_fh = open_log_file()
    captured: list[str] = []

    def record(text: str, replace_last: bool = False) -> None:
        if replace_last and captured:
            captured[-1] = text
        else:
            captured.append(text)
        tracker.observe(text)
        if log_fh is not None:
            try:
                log_fh.write(text + "\n")
                log_fh.flush()
            except OSError:
                pass
        emit(text, replace_last)

    sudo_session: Optional[SudoSession] = None
    try:
        if cfg.dry_run:
            record(f"[dry-run] Hardware: {probe.sys_vendor} {probe.product_name} (supported={probe.hardware_supported})", False)
            for idx, (label, argv, _) in enumerate(cmds, 1):
                tracker.start_step(idx, label)
                record(f"[dry-run {idx}/{len(cmds)}] {label}: {' '.join(argv)}", False)
            tracker.finish(0)
            return 0, captured, log_path

        if needs_sudo:
            sudo_session = ensure_sudo(True, leave_curses, enter_curses)
            if sudo_session is None:
                tracker.finish(1)
                record("[error] sudo authentication failed or was cancelled.", False)
                return 1, captured, log_path

        extra_env = sudo_session.env() if sudo_session else {}
        for idx, (label, argv, _) in enumerate(cmds, 1):
            tracker.start_step(idx, label)
            record(f"==> [{idx}/{len(cmds)}] {label}", False)
            if cfg.verbose:
                record(f"$ {' '.join(argv)}", False)
            rc = stream_process(argv, source_dir, record, cancel_check, extra_env=extra_env)
            if rc != 0:
                tracker.finish(rc)
                for hint in diagnose_failure(captured, rc, cfg, probe):
                    record(f"[hint] {hint}", False)
                if log_path:
                    record(f"[log] Saved to: {log_path}", False)
                return rc, captured, log_path

        tracker.finish(0)
        record("==> Done.", False)
        if cfg.mode == "kernel" and cfg.action in ("install", "update") and probe.active_wmi_driver == "acer_wmi":
            record("[note] Reboot once to switch from stock acer_wmi to predatrix_sense.", False)
        if log_path:
            record(f"[log] Log saved: {log_path}", False)
        return 0, captured, log_path
    finally:
        if sudo_session is not None:
            sudo_session.close()
        if log_fh is not None:
            log_fh.close()


def cycle_choice(options: list[str], current: str) -> str:
    if current not in options:
        return options[0]
    return options[(options.index(current) + 1) % len(options)]


def run_plain_advanced(cfg: InstallConfig, source_dir: pathlib.Path, probe: SystemProbe) -> SystemProbe:
    while True:
        kinfo = current_kernel_info(probe, cfg.kernel_release)
        print("\n--- Advanced Options ---")
        print(f"  1) Install Mode         : {cfg.mode}")
        print(f"  2) Target Kernel        : {cfg.kernel_release} ({kinfo.effective_backend(cfg.kernel_backend)})")
        print(f"  3) Kernel Backend       : {cfg.kernel_backend}")
        print(f"  4) Auto-install Deps    : {'yes' if cfg.install_deps else 'no'}")
        print(f"  5) Next-Boot Exclusive  : {'yes' if cfg.activate_next_boot else 'no'}")
        print(f"  6) Mode Key Cycling     : {'yes' if cfg.cycle_mode_key else 'no'}")
        print(f"  7) Verbose / Dry-Run    : verbose={'yes' if cfg.verbose else 'no'}, dry-run={'yes' if cfg.dry_run else 'no'}")
        print("  8) Configure next-boot driver only")
        print("  9) Revert kernel driver only")
        print("  b) Back")
        try:
            choice = input("Select [1-9, b]: ").strip().lower()
        except (EOFError, KeyboardInterrupt):
            return probe

        if choice == "1":
            cfg.mode = cycle_choice(MODES, cfg.mode)
        elif choice == "2":
            releases = [k.release for k in probe.kernels] or [cfg.kernel_release]
            cfg.kernel_release = cycle_choice(releases, cfg.kernel_release)
        elif choice == "3":
            cfg.kernel_backend = cycle_choice(BACKENDS, cfg.kernel_backend)
        elif choice == "4":
            cfg.install_deps = not cfg.install_deps
        elif choice == "5":
            cfg.activate_next_boot = not cfg.activate_next_boot
        elif choice == "6":
            cfg.cycle_mode_key = not cfg.cycle_mode_key
        elif choice == "7":
            if not cfg.verbose and not cfg.dry_run:
                cfg.verbose = True
            elif cfg.verbose and not cfg.dry_run:
                cfg.dry_run = True
            else:
                cfg.verbose = False
                cfg.dry_run = False
        elif choice in ("8", "9"):
            saved = cfg.action
            cfg.action = "activate_next_boot" if choice == "8" else "uninstall_kernel"
            run_pipeline(cfg, probe, source_dir, lambda line, _r: print(line, flush=True), lambda: False)
            cfg.action = saved
            probe = probe_system("/", shutil.which)
        elif choice == "b":
            return probe
        else:
            print("Invalid selection.")


def run_plain_interactive(cfg: InstallConfig, source_dir: pathlib.Path, probe: SystemProbe) -> int:
    """Clean, beginner-friendly plain-text prompt for dumb/narrow/piped terminals."""
    while True:
        kinfo = current_kernel_info(probe, cfg.kernel_release)
        hw = "Supported" if probe.hardware_supported else "UNSUPPORTED"
        print("\n============================================================")
        print(" PredatorSense Setup — Acer Predator Helios Neo 16")
        print("============================================================")
        print(f" Laptop : {probe.sys_vendor} {probe.product_name} ({hw})")
        print(f" System : {probe.os_name} | Kernel: {cfg.kernel_release} ({kinfo.effective_backend(cfg.kernel_backend)})")
        print(f" Auto-install missing build tools: {'ON' if cfg.install_deps else 'OFF'}")
        print("------------------------------------------------------------")
        print("  1) Install PredatorSense (Recommended)")
        print("  2) Update existing installation")
        print("  3) Check system readiness")
        print("  4) Uninstall PredatorSense")
        print("  5) Advanced options")
        print("  t) Toggle auto-install build tools")
        print("  q) Quit")
        try:
            choice = input("Choose [1-5, t, q]: ").strip().lower()
        except (EOFError, KeyboardInterrupt):
            print("\nCancelled.")
            return 0

        if choice in ("1", "2", "3", "4"):
            cfg.action = {"1": "install", "2": "update", "3": "check", "4": "uninstall"}[choice]
            cancelled = False
            tracker = ProgressTracker(cfg.action, len(build_commands(cfg, source_dir)))
            last_shown_pct = -1

            def plain_emit(line: str, _r: bool) -> None:
                nonlocal last_shown_pct
                print(line, flush=True)
                if tracker.percent != last_shown_pct and (tracker.percent in (20, 60, 75, 84, 92, 100) or tracker.percent - last_shown_pct >= 15):
                    last_shown_pct = tracker.percent
                    print(f"  {tracker.render_bar(72)}", flush=True)

            try:
                rc, _, _ = run_pipeline(
                    cfg,
                    probe,
                    source_dir,
                    plain_emit,
                    lambda: cancelled,
                    tracker=tracker,
                )
            except KeyboardInterrupt:
                cancelled = True
                print("\n[interrupted]", flush=True)
                rc = 130
            if rc == 0:
                probe = probe_system("/", shutil.which)
        elif choice == "5":
            probe = run_plain_advanced(cfg, source_dir, probe)
        elif choice == "t":
            cfg.install_deps = not cfg.install_deps
        elif choice == "q":
            return 0
        else:
            print("Invalid selection. Enter 1-5, t, or q.")


def safe_addstr(win: object, y: int, x: int, text: str, attr: int = 0) -> None:
    max_y, max_x = win.getmaxyx()  # type: ignore[attr-defined]
    if y < 0 or y >= max_y or x >= max_x:
        return
    avail = max_x - x - 1
    if avail <= 0:
        return
    try:
        win.addnstr(y, x, text, avail, attr)  # type: ignore[attr-defined]
    except curses.error:  # type: ignore[union-attr]
        pass


def run_curses_tui(cfg: InstallConfig, source_dir: pathlib.Path, probe: SystemProbe) -> int:
    assert curses is not None
    switch_to_plain = False

    def _main(stdscr: object) -> int:
        nonlocal probe, switch_to_plain
        try:
            curses.curs_set(0)
        except curses.error:
            pass
        stdscr.keypad(True)  # type: ignore[attr-defined]
        stdscr.timeout(100)  # type: ignore[attr-defined]
        use_color = False
        if curses.has_colors() and not os.environ.get("NO_COLOR"):
            try:
                curses.start_color()
                curses.use_default_colors()
                curses.init_pair(1, curses.COLOR_CYAN, -1)
                curses.init_pair(2, curses.COLOR_GREEN, -1)
                curses.init_pair(3, curses.COLOR_YELLOW, -1)
                curses.init_pair(4, curses.COLOR_RED, -1)
                use_color = True
            except curses.error:
                use_color = False

        c_hdr = curses.color_pair(1) | curses.A_BOLD if use_color else curses.A_BOLD
        c_ok = curses.color_pair(2) if use_color else curses.A_NORMAL
        c_warn = curses.color_pair(3) if use_color else curses.A_BOLD
        c_err = curses.color_pair(4) | curses.A_BOLD if use_color else curses.A_BOLD

        selected = 0
        show_advanced = False
        running_view = False
        full_log = False
        log_scroll = 0
        last_rc: Optional[int] = None
        logs: list[str] = []
        active_tracker: Optional[ProgressTracker] = None

        def current_rows() -> list[tuple[str, str, str]]:
            if not show_advanced:
                return [
                    ("act:install", "Install PredatorSense", "Driver, fan/RGB service & app"),
                    ("act:update", "Update PredatorSense", "Rebuild & keep saved settings"),
                    ("act:check", "Check System Readiness", "Read-only diagnostic check"),
                    ("act:uninstall", "Uninstall PredatorSense", "Restore system defaults"),
                    ("opt:install_deps", f"Auto-install build tools: {'ON' if cfg.install_deps else 'OFF'}", "Recommended on fresh setups"),
                    ("nav:advanced", "Advanced Options...", "Kernel target, C/Rust, dry-run"),
                ]
            kinfo = current_kernel_info(probe, cfg.kernel_release)
            return [
                ("nav:back", "< Back to Simple Setup", ""),
                ("opt:mode", f"Install Mode        : {cfg.mode}", "kernel (full) or userspace"),
                ("opt:kernel", f"Target Kernel       : {cfg.kernel_release}", kinfo.effective_backend(cfg.kernel_backend)),
                ("opt:backend", f"Kernel Backend      : {cfg.kernel_backend}", "auto, c (fallback), or rust"),
                ("opt:install_deps", f"Auto-install Deps   : {'ON' if cfg.install_deps else 'OFF'}", "Install packages if missing"),
                ("opt:nextboot", f"Next-Boot Exclusive : {'ON' if cfg.activate_next_boot else 'OFF'}", "Switch from stock acer_wmi"),
                ("opt:modekey", f"Mode Key Cycling    : {'ON' if cfg.cycle_mode_key else 'OFF'}", "Cycle power profiles on press"),
                ("opt:verbose", f"Verbose Logs        : {'ON' if cfg.verbose else 'OFF'}", "Show executed commands"),
                ("opt:dryrun", f"Dry Run             : {'ON' if cfg.dry_run else 'OFF'}", "Preview commands only"),
                ("act:activate_next_boot", "Run Next-Boot Setup Only", "Blacklist acer_wmi & load module"),
                ("act:uninstall_kernel", "Revert Kernel Driver Only", "Restore previous WMI module"),
            ]

        def execute_action(action_name: str) -> None:
            nonlocal last_rc, log_scroll, probe, running_view, active_tracker
            cfg.action = action_name
            logs.clear()
            log_scroll = 0
            last_rc = None
            running_view = True
            active_tracker = ProgressTracker(action_name, len(build_commands(cfg, source_dir)))
            cancelled = False

            def emit(line: str, replace_last: bool) -> None:
                if replace_last and logs:
                    logs[-1] = line
                else:
                    logs.append(line)
                draw()
                ch = stdscr.getch()  # type: ignore[attr-defined]
                if ch in (3, ord("c"), ord("C")):
                    nonlocal cancelled
                    cancelled = True

            def leave_c() -> None:
                curses.def_prog_mode()
                curses.endwin()

            def enter_c() -> None:
                curses.reset_prog_mode()
                stdscr.refresh()  # type: ignore[attr-defined]

            last_rc, _, _ = run_pipeline(
                cfg, probe, source_dir, emit, lambda: cancelled, leave_c, enter_c, tracker=active_tracker
            )
            probe = probe_system("/", shutil.which)
            draw()

        def draw() -> None:
            stdscr.erase()  # type: ignore[attr-defined]
            h, w = stdscr.getmaxyx()  # type: ignore[attr-defined]
            if w < 64 or h < 18:
                safe_addstr(stdscr, 0, 0, f"Terminal too small ({w}x{h}; need >= 64x18).", c_warn)
                safe_addstr(stdscr, 1, 0, "Resize window, or press 'p' for plain mode / 'q' to quit.")
                stdscr.refresh()  # type: ignore[attr-defined]
                return

            title = " PredatorSense Setup — Acer Predator Helios Neo 16 "
            safe_addstr(stdscr, 0, 0, title.ljust(w - 1), c_hdr | curses.A_REVERSE)

            if full_log or running_view:
                header = " Installation Progress (PgUp/PgDn scroll, Enter/Esc back) " if not full_log else " Full Log (L back, PgUp/PgDn scroll) "
                safe_addstr(stdscr, 2, 1, header, c_hdr)
                log_start_row = 3
                if active_tracker is not None and not full_log:
                    bar_attr = c_ok if last_rc == 0 else (c_err if last_rc is not None else c_hdr)
                    safe_addstr(stdscr, 3, 2, active_tracker.render_bar(w - 4), bar_attr)
                    log_start_row = 5
                view_h = max(1, h - log_start_row - 2)
                start = max(0, len(logs) - view_h - log_scroll)
                for row, line in enumerate(logs[start : start + view_h]):
                    attr = c_err if ("[hint]" in line or "[error]" in line) else (c_ok if ("==> Done." in line or "[note]" in line) else 0)
                    safe_addstr(stdscr, log_start_row + row, 2, line, attr)
                if last_rc is None:
                    footer = " Running... Press C to cancel "
                elif last_rc == 0:
                    footer = " Finished! Press Enter or B to go back | Q to quit "
                else:
                    footer = f" Failed (exit {last_rc}) — see hints above | Enter/B: Back | Q: Quit "
                safe_addstr(stdscr, h - 1, 0, footer.ljust(w - 1), c_hdr | curses.A_REVERSE)
                stdscr.refresh()  # type: ignore[attr-defined]
                return

            kinfo = current_kernel_info(probe, cfg.kernel_release)
            hw_txt = f"{probe.sys_vendor} {probe.product_name} ({'Supported' if probe.hardware_supported else 'UNSUPPORTED'})"
            safe_addstr(stdscr, 2, 2, f"Laptop : {hw_txt}", c_ok if probe.hardware_supported else c_err)
            driver_txt = kinfo.effective_backend(cfg.kernel_backend) if cfg.mode == "kernel" else "Userspace only"
            safe_addstr(stdscr, 3, 2, f"System : {probe.os_name}  |  Driver: {driver_txt}", c_ok if kinfo.has_build else c_err)
            if probe.active_wmi_driver == "acer_wmi":
                safe_addstr(stdscr, 4, 2, "Note   : Stock acer_wmi is active now; reboot once after install.", c_warn)
            elif probe.installed_service:
                safe_addstr(stdscr, 4, 2, "Status : PredatorSense is installed.", c_ok)
            else:
                safe_addstr(stdscr, 4, 2, "Status : Ready to install.", 0)

            rows = current_rows()
            section = "Advanced Options" if show_advanced else "Choose an action"
            safe_addstr(stdscr, 6, 2, section, c_hdr)

            for idx, (key, label, desc) in enumerate(rows):
                y = 7 + idx
                if y >= h - 3:
                    break
                is_sel = idx == selected
                prefix = "> " if is_sel else "  "
                line = f"{prefix}{label}"
                if desc and w >= 78:
                    line = f"{line:<38}  {desc}"
                attr = curses.A_REVERSE if is_sel else (c_ok if key == "act:install" else 0)
                safe_addstr(stdscr, y, 2, line, attr)

            if logs:
                safe_addstr(stdscr, h - 3, 2, f"Last: {logs[-1]}", c_ok if last_rc == 0 else (c_err if last_rc else 0))

            footer = " Up/Down:Move  Enter/Space:Select  A:Advanced  P:Plain  Q:Quit "
            safe_addstr(stdscr, h - 1, 0, footer.ljust(w - 1), c_hdr | curses.A_REVERSE)
            stdscr.refresh()  # type: ignore[attr-defined]

        while True:
            rows = current_rows()
            if selected >= len(rows):
                selected = max(0, len(rows) - 1)
            draw()
            ch = stdscr.getch()  # type: ignore[attr-defined]
            if ch == -1:
                continue

            if running_view or full_log:
                if ch in (ord("q"), ord("Q")):
                    return 0
                if ch == curses.KEY_PPAGE or ch == ord("u"):
                    log_scroll = min(max(0, len(logs) - 4), log_scroll + 5)
                elif ch == curses.KEY_NPAGE or ch == ord("d"):
                    log_scroll = max(0, log_scroll - 5)
                elif ch in (ord("l"), ord("L")) and full_log:
                    full_log = False
                elif ch in (10, 13, curses.KEY_ENTER, ord("b"), ord("B"), 27):
                    running_view = False
                    full_log = False
                continue

            if ch in (ord("q"), ord("Q"), 27):
                if show_advanced:
                    show_advanced = False
                    selected = 0
                else:
                    return 0
            elif ch in (ord("p"), ord("P")):
                switch_to_plain = True
                return 0
            elif ch in (ord("a"), ord("A")):
                show_advanced = not show_advanced
                selected = 0
            elif ch in (ord("l"), ord("L")):
                if logs:
                    full_log = True
            elif ch in (ord("r"), ord("R")):
                probe = probe_system("/", shutil.which)
            elif ch in (curses.KEY_UP, ord("k"), ord("K")):
                selected = (selected - 1) % len(rows)
            elif ch in (curses.KEY_DOWN, ord("j"), ord("J")):
                selected = (selected + 1) % len(rows)
            elif ch in (ord(" "), 10, 13, curses.KEY_ENTER):
                key = rows[selected][0]
                if key == "nav:advanced":
                    show_advanced = True
                    selected = 0
                elif key == "nav:back":
                    show_advanced = False
                    selected = 0
                elif key == "opt:install_deps":
                    cfg.install_deps = not cfg.install_deps
                elif key == "opt:mode":
                    cfg.mode = cycle_choice(MODES, cfg.mode)
                elif key == "opt:kernel":
                    releases = [k.release for k in probe.kernels] or [cfg.kernel_release]
                    cfg.kernel_release = cycle_choice(releases, cfg.kernel_release)
                elif key == "opt:backend":
                    cfg.kernel_backend = cycle_choice(BACKENDS, cfg.kernel_backend)
                elif key == "opt:nextboot":
                    cfg.activate_next_boot = not cfg.activate_next_boot
                elif key == "opt:modekey":
                    cfg.cycle_mode_key = not cfg.cycle_mode_key
                elif key == "opt:verbose":
                    cfg.verbose = not cfg.verbose
                elif key == "opt:dryrun":
                    cfg.dry_run = not cfg.dry_run
                elif key.startswith("act:"):
                    execute_action(key.split(":", 1)[1])

    try:
        rc = curses.wrapper(_main)
    except KeyboardInterrupt:
        return 130
    except curses.error:
        switch_to_plain = True
        rc = 0
    if switch_to_plain:
        return run_plain_interactive(cfg, source_dir, probe)
    return rc


def main(argv: Optional[list[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="PredatorSense TUI & Plain Installer")
    parser.add_argument("--source-dir", default=str(pathlib.Path(__file__).resolve().parents[1]))
    parser.add_argument("--action", choices=[a[0] for a in ACTIONS], default="install")
    parser.add_argument("--mode", choices=MODES, default="kernel")
    parser.add_argument("--kernel-release", default=os.uname().release)
    parser.add_argument("--kernel-backend", choices=BACKENDS, default="auto")
    parser.add_argument("--install-deps", action="store_true")
    parser.add_argument("--no-install-deps", action="store_true")
    parser.add_argument("--no-activate-next-boot", action="store_true")
    parser.add_argument("--no-mode-cycle", action="store_true")
    parser.add_argument("--verbose", action="store_true")
    parser.add_argument("--dry-run", action="store_true")
    parser.add_argument("--plain", "--no-tui", dest="plain", action="store_true")
    parser.add_argument("--non-interactive", action="store_true")
    args = parser.parse_args(argv)

    source_dir = pathlib.Path(args.source_dir).resolve()
    probe = probe_system("/", shutil.which)
    install_deps = True if not args.non_interactive else False
    if args.install_deps:
        install_deps = True
    if args.no_install_deps:
        install_deps = False

    cfg = InstallConfig(
        action=args.action,
        mode=args.mode,
        kernel_release=args.kernel_release,
        kernel_backend=args.kernel_backend,
        install_deps=install_deps,
        activate_next_boot=not args.no_activate_next_boot,
        cycle_mode_key=not args.no_mode_cycle,
        verbose=args.verbose,
        dry_run=args.dry_run,
    )

    if args.non_interactive:
        rc, _, _ = run_pipeline(
            cfg,
            probe,
            source_dir,
            lambda line, _r: print(line, flush=True),
            lambda: False,
        )
        return rc

    if is_dumb_terminal(args.plain):
        return run_plain_interactive(cfg, source_dir, probe)
    return run_curses_tui(cfg, source_dir, probe)


if __name__ == "__main__":
    raise SystemExit(main())
