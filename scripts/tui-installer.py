#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Interactive TUI & dumb-terminal installer for PredatorSense (PHN16-71)."""

from __future__ import annotations

import argparse
from dataclasses import dataclass, field
import datetime
import errno
import os
import pathlib
import re
import selectors
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from typing import Callable, Optional

try:
    import curses
except ImportError:
    curses = None  # type: ignore[assignment]

ANSI_RE = re.compile(r"\x1b(?:\[[0-9;?]*[ -/]*[@-~]|\][^\x07\x1b]*(?:\x07|\x1b\\)|[@-Z\\-_])")
VALID_KERNEL_RE = re.compile(r"^[A-Za-z0-9_.+-]+$")

ACTIONS = [
    ("install", "Install PredatorSense (Full stack)"),
    ("update", "Update existing installation"),
    ("check", "Run preflight diagnostic check"),
    ("activate_next_boot", "Configure exclusive next-boot driver"),
    ("uninstall", "Uninstall PredatorSense (Full rollback)"),
    ("uninstall_kernel", "Revert kernel driver only (--kernel-only)"),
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
            return "c"
        if requested == "rust":
            return "rust" if self.has_rust_meta else "rust (missing libkernel.rmeta)"
        return "rust" if self.has_rust_meta else "c (fallback)"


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
    install_deps: bool = False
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
        return [("Preflight diagnostic check", argv, False)]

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
    hints: list[str] = [f"Command exited with status {rc}."]
    if "PredatorSense supports only Acer Predator PHN16-71" in joined:
        hints.append(f"Hardware mismatch ({probe.sys_vendor} {probe.product_name}). PredatorSense strictly supports Acer Predator PHN16-71.")
    elif "Missing kernel headers" in joined or "No rule to make target" in joined:
        pkg_hint = {
            "dnf": f"sudo dnf install kernel-devel-{cfg.kernel_release}",
            "pacman": "sudo pacman -S linux-headers",
            "apt-get": f"sudo apt-get install linux-headers-{cfg.kernel_release}",
            "zypper": "sudo zypper install kernel-default-devel",
        }.get(probe.pkg_manager, "Install matching kernel headers/devel for your target kernel")
        hints.append(f"Kernel headers missing for {cfg.kernel_release}. Try: {pkg_hint}")
    elif "lacks prepared Rust metadata" in joined or "CONFIG_RUST=y" in joined:
        hints.append("Rust kernel metadata is absent on this kernel. Set Kernel Backend to 'auto' or 'c' (portable C fallback).")
    elif "bindgen is required" in joined:
        hints.append("bindgen is missing for Rust kernel builds. Enable 'Install dependencies' or switch Kernel Backend to 'c'.")
    elif "GTK 4.10" in joined or "Missing:" in joined:
        hints.append("Build dependencies are missing. Toggle 'Install dependencies' to ON and retry.")
    elif "Run as a regular user" in joined:
        hints.append("Do not run the whole installer as root; run as your normal user so Cargo builds unprivileged.")
    elif "Secure Boot" in joined or "MOK" in joined:
        hints.append("Secure Boot MOK enrollment is required. Run the printed 'sudo mokutil --import ...' command and reboot to enroll.")
    elif "sudo:" in joined or "password" in joined.lower() or "Authentication failure" in joined:
        hints.append("sudo authentication failed or was cancelled. Re-run and enter your sudo password when prompted.")
    elif "systemd" in joined.lower() and "requires systemd" in joined.lower():
        hints.append("systemd is required by the installer service phase.")
    else:
        hints.append("Inspect the log file for the exact failing compiler/script line.")
    return hints


def open_log_file() -> tuple[Optional[pathlib.Path], Optional[object]]:
    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    candidates = []
    cache_home = os.environ.get("XDG_CACHE_HOME") or os.path.join(os.path.expanduser("~"), ".cache")
    candidates.append(pathlib.Path(cache_home) / "predator-sense" / f"install-{stamp}.log")
    candidates.append(pathlib.Path(tempfile.gettempdir()) / f"predator-sense-install-{stamp}.log")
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
) -> int:
    """Run argv, streaming lines (with CR overwrite flag) and honoring cancellation."""
    env = os.environ.copy()
    env["TERM"] = "dumb"
    env["NO_COLOR"] = "1"
    env["CARGO_TERM_COLOR"] = "never"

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


def ensure_sudo(need_sudo: bool, leave_curses: Optional[Callable[[], None]] = None, enter_curses: Optional[Callable[[], None]] = None) -> bool:
    if not need_sudo or os.geteuid() == 0:
        return True
    try:
        if subprocess.run(["sudo", "-n", "true"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0:
            return True
    except OSError:
        return False
    if leave_curses:
        leave_curses()
    try:
        print("\n[PredatorSense] Root privileges are needed for system/DKMS steps.")
        res = subprocess.run(["sudo", "-v"])
        return res.returncode == 0
    except (KeyboardInterrupt, OSError):
        return False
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
    if cols < 72 or lines < 20:
        return True
    return False


def current_kernel_info(probe: SystemProbe, release: str) -> KernelInfo:
    for k in probe.kernels:
        if k.release == release:
            return k
    return KernelInfo(release=release)


def run_pipeline(
    cfg: InstallConfig,
    probe: SystemProbe,
    source_dir: pathlib.Path,
    emit: Callable[[str, bool], None],
    cancel_check: Callable[[], bool],
    leave_curses: Optional[Callable[[], None]] = None,
    enter_curses: Optional[Callable[[], None]] = None,
) -> tuple[int, list[str], Optional[pathlib.Path]]:
    cmds = build_commands(cfg, source_dir)
    needs_sudo = any(s for _, _, s in cmds)
    log_path, log_fh = open_log_file()
    captured: list[str] = []

    def record(text: str, replace_last: bool = False) -> None:
        if replace_last and captured:
            captured[-1] = text
        else:
            captured.append(text)
        if log_fh is not None:
            try:
                log_fh.write(text + "\n")
                log_fh.flush()
            except OSError:
                pass
        emit(text, replace_last)

    try:
        if cfg.dry_run:
            record(f"[dry-run] Hardware: {probe.sys_vendor} {probe.product_name} (supported={probe.hardware_supported})", False)
            for idx, (label, argv, _) in enumerate(cmds, 1):
                record(f"[dry-run {idx}/{len(cmds)}] {label}: {' '.join(argv)}", False)
            return 0, captured, log_path

        if needs_sudo and not ensure_sudo(True, leave_curses, enter_curses):
            record("[error] sudo authentication failed or was cancelled.", False)
            return 1, captured, log_path

        for idx, (label, argv, _) in enumerate(cmds, 1):
            record(f"==> [{idx}/{len(cmds)}] {label}", False)
            if cfg.verbose:
                record(f"$ {' '.join(argv)}", False)
            rc = stream_process(argv, source_dir, record, cancel_check)
            if rc != 0:
                for hint in diagnose_failure(captured, rc, cfg, probe):
                    record(f"[hint] {hint}", False)
                if log_path:
                    record(f"[log] Full log saved to: {log_path}", False)
                return rc, captured, log_path

        record("==> Completed successfully.", False)
        if log_path:
            record(f"[log] Session log: {log_path}", False)
        return 0, captured, log_path
    finally:
        if log_fh is not None:
            log_fh.close()


def cycle_choice(options: list[str], current: str) -> str:
    if current not in options:
        return options[0]
    return options[(options.index(current) + 1) % len(options)]


def run_plain_interactive(cfg: InstallConfig, source_dir: pathlib.Path, probe: SystemProbe) -> int:
    """Line-oriented interactive fallback for dumb/narrow/non-curses terminals."""
    while True:
        kinfo = current_kernel_info(probe, cfg.kernel_release)
        action_label = dict(ACTIONS).get(cfg.action, cfg.action)
        print("\n======================================================================")
        print(" PredatorSense Installer (Plain / Dumb-Terminal Mode)")
        print("======================================================================")
        print(f" Hardware : {probe.sys_vendor} {probe.product_name} ({'OK' if probe.hardware_supported else 'UNSUPPORTED'})")
        print(f" OS / Pkg : {probe.os_name} [{probe.pkg_manager}] | Active WMI: {probe.active_wmi_driver}")
        print(f" Kernel   : {cfg.kernel_release} (headers={'yes' if kinfo.has_build else 'NO'}, backend={kinfo.effective_backend(cfg.kernel_backend)})")
        print(f" SecureBt : {probe.secure_boot} | GTK4: {probe.gtk4_version}")
        print("----------------------------------------------------------------------")
        print(f"  1) Action            : {action_label}")
        print(f"  2) Install Mode      : {cfg.mode}")
        print(f"  3) Kernel Release    : {cfg.kernel_release}")
        print(f"  4) Kernel Backend    : {cfg.kernel_backend}")
        print(f"  5) Install Deps      : {'yes' if cfg.install_deps else 'no'}")
        print(f"  6) Activate NextBoot : {'yes' if cfg.activate_next_boot else 'no'}")
        print(f"  7) Mode Key Cycling  : {'yes' if cfg.cycle_mode_key else 'no'}")
        print(f"  8) Verbose / Dry-Run : verbose={'yes' if cfg.verbose else 'no'}, dry-run={'yes' if cfg.dry_run else 'no'}")
        print("----------------------------------------------------------------------")
        print("  [r] Run selected action   [p] Refresh probe   [q] Quit")
        try:
            choice = input("Select [1-8, r, p, q]: ").strip().lower()
        except (EOFError, KeyboardInterrupt):
            print("\nCancelled.")
            return 0

        if choice == "1":
            cfg.action = cycle_choice([a[0] for a in ACTIONS], cfg.action)
        elif choice == "2":
            cfg.mode = cycle_choice(MODES, cfg.mode)
        elif choice == "3":
            releases = [k.release for k in probe.kernels] or [cfg.kernel_release]
            cfg.kernel_release = cycle_choice(releases, cfg.kernel_release)
        elif choice == "4":
            cfg.kernel_backend = cycle_choice(BACKENDS, cfg.kernel_backend)
        elif choice == "5":
            cfg.install_deps = not cfg.install_deps
        elif choice == "6":
            cfg.activate_next_boot = not cfg.activate_next_boot
        elif choice == "7":
            cfg.cycle_mode_key = not cfg.cycle_mode_key
        elif choice == "8":
            if not cfg.verbose and not cfg.dry_run:
                cfg.verbose = True
            elif cfg.verbose and not cfg.dry_run:
                cfg.dry_run = True
            else:
                cfg.verbose = False
                cfg.dry_run = False
        elif choice == "p":
            probe = probe_system("/", shutil.which)
        elif choice == "q":
            return 0
        elif choice == "r":
            cancelled = False

            def emit(line: str, _replace: bool) -> None:
                print(line, flush=True)

            try:
                rc, _, _ = run_pipeline(cfg, probe, source_dir, emit, lambda: cancelled)
            except KeyboardInterrupt:
                cancelled = True
                print("\n[interrupted]", flush=True)
                rc = 130
            if rc == 0:
                probe = probe_system("/", shutil.which)
            print(f"[status] Action finished with exit code {rc}.", flush=True)
        else:
            print("Invalid selection. Enter 1-8, r, p, or q.")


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

        menu_items = [
            "action",
            "mode",
            "kernel_release",
            "kernel_backend",
            "install_deps",
            "activate_next_boot",
            "cycle_mode_key",
            "verbose",
            "dry_run",
            "run",
        ]
        selected = 0
        logs: list[str] = [
            "Ready. Configure options on the left, then select [ Run Selected Action ] or press Enter.",
            "Keys: Up/Down (j/k) Move | Space/Enter Toggle/Run | L Full Log | R Refresh | P Plain Mode | Q Quit",
        ]
        log_scroll = 0
        full_log = False
        last_rc: Optional[int] = None

        def item_display(key: str) -> tuple[str, str]:
            if key == "action":
                return "Action", dict(ACTIONS).get(cfg.action, cfg.action)
            if key == "mode":
                return "Install Mode", cfg.mode
            if key == "kernel_release":
                return "Target Kernel", cfg.kernel_release
            if key == "kernel_backend":
                return "Kernel Backend", cfg.kernel_backend
            if key == "install_deps":
                return "Install Deps", "ON" if cfg.install_deps else "OFF"
            if key == "activate_next_boot":
                return "Next-Boot Exclusive", "ON" if cfg.activate_next_boot else "OFF"
            if key == "cycle_mode_key":
                return "Mode Key Cycling", "ON" if cfg.cycle_mode_key else "OFF"
            if key == "verbose":
                return "Verbose Logs", "ON" if cfg.verbose else "OFF"
            if key == "dry_run":
                return "Dry Run", "ON" if cfg.dry_run else "OFF"
            return ">>> EXECUTE <<<", f"Run {cfg.action}"

        def toggle_item(key: str) -> bool:
            if key == "action":
                cfg.action = cycle_choice([a[0] for a in ACTIONS], cfg.action)
            elif key == "mode":
                cfg.mode = cycle_choice(MODES, cfg.mode)
            elif key == "kernel_release":
                releases = [k.release for k in probe.kernels] or [cfg.kernel_release]
                cfg.kernel_release = cycle_choice(releases, cfg.kernel_release)
            elif key == "kernel_backend":
                cfg.kernel_backend = cycle_choice(BACKENDS, cfg.kernel_backend)
            elif key == "install_deps":
                cfg.install_deps = not cfg.install_deps
            elif key == "activate_next_boot":
                cfg.activate_next_boot = not cfg.activate_next_boot
            elif key == "cycle_mode_key":
                cfg.cycle_mode_key = not cfg.cycle_mode_key
            elif key == "verbose":
                cfg.verbose = not cfg.verbose
            elif key == "dry_run":
                cfg.dry_run = not cfg.dry_run
            elif key == "run":
                return True
            return False

        def draw() -> None:
            stdscr.erase()  # type: ignore[attr-defined]
            h, w = stdscr.getmaxyx()  # type: ignore[attr-defined]
            if w < 64 or h < 18:
                safe_addstr(stdscr, 0, 0, f"Terminal too small ({w}x{h}; need >= 64x18).", c_warn)
                safe_addstr(stdscr, 1, 0, "Resize window, or press 'p' for plain mode / 'q' to quit.")
                stdscr.refresh()  # type: ignore[attr-defined]
                return

            title = f" PredatorSense Control Suite Installer — {probe.os_name} "
            safe_addstr(stdscr, 0, 0, title.ljust(w - 1), c_hdr | curses.A_REVERSE)

            if full_log:
                safe_addstr(stdscr, 1, 1, "LIVE LOG VIEW (PgUp/PgDn scroll, L back, Q quit)", c_hdr)
                view_h = max(1, h - 3)
                start = max(0, len(logs) - view_h - log_scroll)
                for row, line in enumerate(logs[start : start + view_h]):
                    attr = c_err if "[hint]" in line or "[error]" in line else (c_ok if "Completed" in line else 0)
                    safe_addstr(stdscr, 2 + row, 1, line, attr)
                stdscr.refresh()  # type: ignore[attr-defined]
                return

            left_w = min(44, max(34, w // 2 - 2))
            right_x = left_w + 2
            right_w = w - right_x - 1

            safe_addstr(stdscr, 2, 1, "Settings & Action", c_hdr)
            for idx, key in enumerate(menu_items):
                label, val = item_display(key)
                row_y = 3 + idx
                if row_y >= h - 2:
                    break
                prefix = "> " if idx == selected else "  "
                line = f"{prefix}{label:<19} : {val}"
                attr = curses.A_REVERSE if idx == selected else (c_ok if key == "run" else 0)
                safe_addstr(stdscr, row_y, 1, line[:left_w], attr)

            # Right top: System probe
            kinfo = current_kernel_info(probe, cfg.kernel_release)
            hw_status = "OK" if probe.hardware_supported else "UNSUPPORTED"
            status_lines = [
                ("System & Preflight Probe", c_hdr),
                (f"HW   : {probe.sys_vendor} {probe.product_name} [{hw_status}]", c_ok if probe.hardware_supported else c_err),
                (f"Pkg  : {probe.pkg_manager} | Systemd: {'yes' if probe.systemd_running else 'NO'}", 0 if probe.systemd_running else c_err),
                (f"Kern : {cfg.kernel_release} -> {kinfo.effective_backend(cfg.kernel_backend)}", c_ok if kinfo.has_build else c_err),
                (f"WMI  : active={probe.active_wmi_driver} | exclusive={'yes' if probe.exclusive_conf else 'no'}", c_warn if probe.active_wmi_driver == "acer_wmi" else c_ok),
                (f"SecB : {probe.secure_boot} | GTK4: {probe.gtk4_version}", c_ok if "missing" not in probe.gtk4_version else c_warn),
            ]
            for i, (txt, attr) in enumerate(status_lines):
                safe_addstr(stdscr, 2 + i, right_x, txt[:right_w], attr)

            # Live logs panel below probe
            log_top = 9
            safe_addstr(stdscr, log_top, right_x, "Live Logs (PgUp/PgDn scroll, L expand)", c_hdr)
            log_h = max(1, h - log_top - 3)
            start = max(0, len(logs) - log_h - log_scroll)
            for row, line in enumerate(logs[start : start + log_h]):
                attr = c_err if ("[hint]" in line or "[error]" in line) else (c_ok if "Completed" in line else 0)
                safe_addstr(stdscr, log_top + 1 + row, right_x, line[:right_w], attr)

            footer = " Up/Down:Nav  Space/Enter:Toggle/Run  L:Logs  R:Probe  P:Plain  Q:Quit "
            if last_rc is not None:
                footer = f" Last exit: {last_rc} | " + footer
            safe_addstr(stdscr, h - 1, 0, footer.ljust(w - 1), c_hdr | curses.A_REVERSE)
            stdscr.refresh()  # type: ignore[attr-defined]

        def execute_selected() -> None:
            nonlocal last_rc, log_scroll, probe
            logs.clear()
            log_scroll = 0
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
                cfg, probe, source_dir, emit, lambda: cancelled, leave_c, enter_c
            )
            probe = probe_system("/", shutil.which)
            draw()

        while True:
            draw()
            ch = stdscr.getch()  # type: ignore[attr-defined]
            if ch == -1:
                continue
            if ch in (ord("q"), ord("Q"), 27):
                if full_log:
                    full_log = False
                else:
                    return 0
            elif ch in (ord("p"), ord("P")):
                switch_to_plain = True
                return 0
            elif ch in (ord("l"), ord("L")):
                full_log = not full_log
            elif ch in (ord("r"), ord("R")):
                probe = probe_system("/", shutil.which)
                logs.append("[probe] System probe refreshed.")
            elif ch in (curses.KEY_UP, ord("k"), ord("K")):
                selected = (selected - 1) % len(menu_items)
            elif ch in (curses.KEY_DOWN, ord("j"), ord("J")):
                selected = (selected + 1) % len(menu_items)
            elif ch == curses.KEY_PPAGE or ch == ord("u"):
                log_scroll = min(max(0, len(logs) - 4), log_scroll + 5)
            elif ch == curses.KEY_NPAGE or ch == ord("d"):
                log_scroll = max(0, log_scroll - 5)
            elif ch in (ord(" "), 10, 13, curses.KEY_ENTER):
                if toggle_item(menu_items[selected]):
                    execute_selected()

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
    parser.add_argument("--no-activate-next-boot", action="store_true")
    parser.add_argument("--no-mode-cycle", action="store_true")
    parser.add_argument("--verbose", action="store_true")
    parser.add_argument("--dry-run", action="store_true")
    parser.add_argument("--plain", "--no-tui", dest="plain", action="store_true")
    parser.add_argument("--non-interactive", action="store_true")
    args = parser.parse_args(argv)

    source_dir = pathlib.Path(args.source_dir).resolve()
    probe = probe_system("/", shutil.which)
    cfg = InstallConfig(
        action=args.action,
        mode=args.mode,
        kernel_release=args.kernel_release,
        kernel_backend=args.kernel_backend,
        install_deps=args.install_deps,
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
