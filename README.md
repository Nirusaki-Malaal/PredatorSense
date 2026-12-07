<p align="center">
  <img src="docs/images/predator-sense.svg" width="96" alt="Predator Sense Logo">
</p>

# Predator Sense

A native Rust kernel driver, daemon, and GTK4 control studio for the **Acer Predator Helios Neo 16 (`PHN16-71`)** by Nirusaki.

Stripped down to specialize exclusively on the PHN16-71 hardware platform. Eliminates legacy multi-generation quirks, dead abstraction layers, and runtime overhead, yielding an ultra-responsive, rock-solid stack with a resident memory footprint of just **~60 MB** (compared to **~1 GB** for the official Windows PredatorSense app and **~200 MB** for the legacy Avalonia/.NET C# port).

## Screenshots

<p align="center">
  <img src="docs/images/ui-dashboard.png" alt="Predator Sense Dashboard" width="48%">
  <img src="docs/images/ui-performance.png" alt="Thermal Modes and Fan Curves" width="48%">
</p>
<p align="center">
  <img src="docs/images/ui-keyboard.png" alt="RGB Keyboard Lighting Studio" width="48%">
  <img src="docs/images/ui-device.png" alt="Device and Battery Controls" width="48%">
</p>

## Supported Hardware

• **Acer Predator Helios Neo 16 (`PHN16-71`)**: Exclusively supported. Hardware identification (`sys_vendor: Acer`, `product_name: Predator PHN16-71`) is strictly verified before initialization. All generic quirks, force-model hacks, and legacy EC/i8042 paths were stripped out to deliver maximum execution speed, zero bloat, and ironclad system stability.

## Install on Linux

Run the interactive TUI installer without `sudo`:

```sh
curl -fsSL https://raw.githubusercontent.com/Nirusaki-Malaal/PredatorSense/main/bootstrap.sh | bash
```

The installer detects your hardware, distribution package manager, active WMI driver, Secure Boot state, and target kernel headers (`Rust` or portable `C` fallback for kernels without `CONFIG_RUST=y` / `libkernel.rmeta`, such as Nobara and Fedora). It automatically switches to a plain interactive prompt on `TERM=dumb`, narrow terminals, or piped stdin.

Configurable in the TUI (or via CLI flags):
- **Action**: Install, Update, Preflight Check, Next-Boot Exclusive Activation (`activate-kernel.sh --next-boot`), Uninstall, Kernel-Only Revert
- **Install Mode**: `kernel` (DKMS module + userspace) or `userspace` (`--userspace-only`)
- **Kernel Target & Backend**: Auto-discovered `/lib/modules/*` targets and `auto` / `c` / `rust` driver backend
- **Options**: `--install-deps`, `--activate-next-boot`, `--no-mode-cycle`, `--plain` / `--no-tui`, `--verbose`, `--dry-run`

### Direct Script Commands

Execute actions non-interactively via command-line flags:

```sh
# Fresh Installation (with automatic dependency resolution)
curl -fsSL https://raw.githubusercontent.com/Nirusaki-Malaal/PredatorSense/main/bootstrap.sh | bash -s -- --install --install-deps

# Update existing installation (preserves your custom fan curves & lighting preferences)
curl -fsSL https://raw.githubusercontent.com/Nirusaki-Malaal/PredatorSense/main/bootstrap.sh | bash -s -- --update

# Complete uninstallation & rollback to system defaults
curl -fsSL https://raw.githubusercontent.com/Nirusaki-Malaal/PredatorSense/main/bootstrap.sh | bash -s -- --uninstall

# Userspace-only install (skips DKMS kernel module if using an already active driver)
curl -fsSL https://raw.githubusercontent.com/Nirusaki-Malaal/PredatorSense/main/bootstrap.sh | bash -s -- --userspace-only

# Plain-text interactive mode (dumb terminals / no curses)
curl -fsSL https://raw.githubusercontent.com/Nirusaki-Malaal/PredatorSense/main/bootstrap.sh | bash -s -- --plain
```

> **Note for Nobara / Fedora / Ubuntu**: Stock distro kernels that omit `CONFIG_RUST=y` / `rust/libkernel.rmeta` automatically build the modular C fallback driver (`kernel/c/`). Enable `--activate-next-boot` (or run `sudo bash scripts/activate-kernel.sh --next-boot`) and reboot if the stock `acer_wmi` module is currently loaded.

For manual build steps and post-install management, see [docs/DOCUMENTATION.md](docs/DOCUMENTATION.md#installation-updating--uninstallation).

## Features

• **Physical Performance Mode Button**: Fully functional via kernel netlink uevent dispatch, cycling modes (Quiet, Balanced, Performance, Turbo) instantly without dropped input events.  
• **Dynamic Fan Curves & Turbo Mode**: Custom and automatic fan curves remain fully active during Turbo mode; fan speeds scale intelligently according to temperature instead of being locked to a harsh 100% duty cycle.  
• **4-Zone RGB Keyboard Lighting**: Real-time animated canvas preview synchronized to the compositor frame clock, custom zone color pickers, 8 hardware lighting effects, speed/brightness controls, and persistent settings.  
• **Background System Tray**: Lightweight `ksni` status indicator (`predator-tray`) for instant profile switching, fan telemetry monitoring, and background operation.  
• **Hardware Controls**: Battery health charge limiter (80%), USB power-off charging toggle, LCD overdrive toggle, and BIOS boot sound control.  
• **Lean Memory Footprint**: **~60 MB total RSS** across all components (Daemon ~1.1 MB, Tray ~8 MB, GTK4 UI ~50 MB), running rings around the ~1 GB Windows bloatware and ~200 MB garbage-collected C# Avalonia ports.

## Fixed Bugs & Improvements

| Area | Previous Driver / Linuwu-Sense / Windows | PredatorSense Remake |
| :--- | :--- | :--- |
| **Performance Button** | Physical button events frequently missed or dropped by input subsystem | Dedicated kernel netlink uevent dispatcher (`predator-events`) guarantees 100% catch rate |
| **RGB Persistence** | RGB lighting settings reset or forgotten across reboot and suspend | Atomic JSON state storage with isolated ACPI readback verification |
| **Turbo Mode Fans** | Forced fans to a screaming 100% clamp, ignoring thermal curves | Uncapped Turbo power targets while preserving dynamic custom fan curves |
| **System Tray** | Missing or unstable tray icon under modern Wayland/X11 compositors | Dedicated, asynchronous `ksni` StatusNotifierItem background tray |
| **Memory Footprint** | ~1 GB (Windows PredatorSense) / ~200 MB (Avalonia/.NET port) | **~60 MB RSS total** with zero garbage collection overhead |
| **Kernel Module** | Deprecated DKMS build syntax, manual modprobe workarounds | Modernized DKMS v3 build with automated native MOK key generation and signing |
| **Hardware Scope** | Bloated multi-model compatibility matrix with fragile runtime overrides | Clean, single-target specialization strictly for Acer Predator PHN16-71 |

## AI usage disclosure

Reverse engineering, protocol validation, and Rust modernization were developed with AI assistance using advanced agentic models. Hardware boundaries, WMI buffers, and ACPI execution paths have been rigorously audited and test-verified against live hardware. See [docs/DOCUMENTATION.md](docs/DOCUMENTATION.md#hardware-safety--concurrency-audit).

## License

GPL-3.0-or-later. Copyright (C) 2026 Nirusaki. Predator Sense is independent of Acer Inc. Read [docs/DOCUMENTATION.md](docs/DOCUMENTATION.md) for full architecture specifications, protocol formats, and hardware internals.
