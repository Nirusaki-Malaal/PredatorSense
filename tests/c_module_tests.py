#!/usr/bin/env python3
"""Intensive host tests for the modular C fallback driver (ASan+UBSan, TSan, and Rust-C parity)."""
import difflib
import os
import pathlib
import shutil
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
CC = os.environ.get("CC") or shutil.which("cc") or "cc"
RUSTC = os.environ.get("RUSTC") or shutil.which("rustc") or "rustc"

LINUX_HEADERS = [
    "module.h", "kernel.h", "init.h", "slab.h", "mutex.h", "spinlock.h",
    "completion.h", "delay.h", "dmi.h", "wmi.h", "platform_device.h",
    "platform_profile.h", "input.h", "input/sparse-keymap.h", "hwmon.h",
    "kthread.h", "timekeeping.h", "device/bus.h", "string.h", "ctype.h",
    "limits.h", "version.h", "unaligned.h",
]

C_SOURCES = [
    ROOT / "kernel/c/policy.c",
    ROOT / "kernel/c/transport.c",
    ROOT / "kernel/c/gaming.c",
    ROOT / "kernel/c/sysfs.c",
    ROOT / "kernel/c/resources.c",
    ROOT / "kernel/c/events.c",
    ROOT / "tests/fixtures/c_mock_runtime.c",
    ROOT / "tests/fixtures/c_test_runner.c",
]


def prepare_mock_headers(include_dir: pathlib.Path):
    mock_hdr = ROOT / "tests/fixtures/c_mock_runtime.h"
    for rel in LINUX_HEADERS:
        target = include_dir / "linux" / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(f'#include "{mock_hdr}"\n')


def build_and_run(include_dir: pathlib.Path, out_bin: pathlib.Path, sanitizer_flags: list[str], extra_args=()):
    cmd = [
        CC,
        "-std=gnu11",
        "-O1",
        "-g",
        "-fno-omit-frame-pointer",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wno-unused-parameter",
        "-Wno-missing-field-initializers",
        f"-I{include_dir}",
        f"-I{ROOT / 'tests/fixtures'}",
        *sanitizer_flags,
        *[str(s) for s in C_SOURCES],
        "-lpthread",
        "-o",
        str(out_bin),
    ]
    subprocess.run(cmd, check=True)
    return subprocess.check_output([str(out_bin), *extra_args], text=True)


def verify_rust_parity(tmp: pathlib.Path, c_bin: pathlib.Path):
    rust_probe = f'''
#[path="{ROOT}/kernel/policy.rs"] mod policy;
fn main() {{
    for (index, profile) in [
        policy::CurveProfile::Conservative,
        policy::CurveProfile::Aggressive,
        policy::CurveProfile::Custom,
    ].into_iter().enumerate() {{
        for temperature in -20..=140 {{
            for cpu in [false, true] {{
                println!("{{index}},{{temperature}},{{}},{{}}", cpu as u8,
                    policy::fan_speed(temperature, cpu, profile, &policy::DEFAULT_POINTS[..5]));
            }}
        }}
    }}
    let mut state = policy::Hysteresis::new();
    for temperature in [90,89,88,87,86,83,80,70,69,65,60,55,54,65,75,90] {{
        let target = policy::fan_speed(temperature, true, policy::CurveProfile::Conservative, &policy::DEFAULT_POINTS[..5]);
        println!("h,{{}}", state.apply(temperature, target));
    }}
    for raw in 0u8..=255u8 {{
        let (choices, maxp, prevp) = policy::profile_choices(raw);
        println!("c,{{raw}},{{choices}},{{maxp}},{{prevp}}");
    }}
}}
'''
    (tmp / "parity.rs").write_text(rust_probe)
    subprocess.run([RUSTC, "--edition=2021", "-Awarnings", str(tmp / "parity.rs"), "-o", str(tmp / "rust_parity")], check=True)
    expected = subprocess.check_output([str(tmp / "rust_parity")], text=True)
    actual = subprocess.check_output([str(c_bin), "--parity"], text=True)
    if expected != actual:
        diff = "".join(difflib.unified_diff(expected.splitlines(True), actual.splitlines(True)))
        raise AssertionError(f"Rust vs C policy parity mismatch:\n{diff}")
    print(f"Rust vs C policy/choices parity matched on {len(actual.splitlines())} cases.")


def main():
    with tempfile.TemporaryDirectory(prefix="predator-c-tests-") as tmp_str:
        tmp = pathlib.Path(tmp_str)
        inc = tmp / "include"
        prepare_mock_headers(inc)

        asan_bin = tmp / "test_asan"
        print("Running C modular driver test suite with ASan + UBSan...")
        out_asan = build_and_run(inc, asan_bin, ["-fsanitize=address,undefined"])
        print(out_asan.strip())

        verify_rust_parity(tmp, asan_bin)

        tsan_bin = tmp / "test_tsan"
        print("Running C modular driver concurrency & full suite with ThreadSanitizer...")
        out_tsan = build_and_run(inc, tsan_bin, ["-fsanitize=thread"])
        print(out_tsan.strip())


if __name__ == "__main__":
    main()
