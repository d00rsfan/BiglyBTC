#!/usr/bin/env python3
"""Exercise the packaged Windows binaries with an isolated Unicode profile."""

import argparse
import ctypes
from ctypes import wintypes
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time
import zipfile

from windows_bundle import MACHINE, inventory


def relocated_environment(bin_dir, environment):
    # Windows environment names are case-insensitive. Preserve that rule
    # after copying os.environ into an ordinary dictionary.
    env = {key.upper(): value for key, value in environment.items()
           if not key.upper().startswith(("QT_", "QML"))}
    system = Path(env["SYSTEMROOT"])
    env.update(PATH=os.pathsep.join(map(str, (bin_dir, system / "System32", system))),
               QT_QPA_PLATFORM="windows", QT_FORCE_STDERR_LOGGING="1")
    return env


def has_main_window(process_id):
    user32 = ctypes.WinDLL("user32", use_last_error=True)
    callback_type = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    user32.GetWindowThreadProcessId.argtypes = (wintypes.HWND, ctypes.POINTER(wintypes.DWORD))
    user32.IsWindowVisible.argtypes = (wintypes.HWND,)
    user32.GetWindowTextW.argtypes = (wintypes.HWND, wintypes.LPWSTR, ctypes.c_int)
    user32.EnumWindows.argtypes = (callback_type, wintypes.LPARAM)
    found = False

    @callback_type
    def inspect_window(window, _):
        nonlocal found
        owner = wintypes.DWORD()
        user32.GetWindowThreadProcessId(window, ctypes.byref(owner))
        if owner.value == process_id and user32.IsWindowVisible(window):
            title = ctypes.create_unicode_buffer(256)
            user32.GetWindowTextW(window, title, len(title))
            found = title.value == "BiglyBTC"
        return not found

    user32.EnumWindows(inspect_window, 0)
    return found


def smoke_first_launch(binary, profile, work, env):
    if not profile.is_absolute() or profile.exists():
        raise ValueError(f"First-launch test requires an absent default profile: {profile}")
    env = {key: value for key, value in env.items() if not key.startswith("QT_")}
    log = work / "first-launch.log"
    with log.open("wb") as output, subprocess.Popen([binary], cwd=work, env=env,
            stdout=output, stderr=subprocess.STDOUT) as process:
        try:
            deadline = time.monotonic() + 45
            while process.poll() is None and time.monotonic() < deadline:
                if (profile / ".azlock").is_file() and has_main_window(process.pid):
                    print("Windows first launch created the default profile and opened the main window")
                    return
                time.sleep(0.2)
            raise RuntimeError(f"Windows first launch failed (exit {process.poll()}): {log.read_text(errors='replace')}")
        finally:
            if process.poll() is None:
                process.terminate()
                process.wait(timeout=10)


def smoke(archive, architecture, fresh_default_profile=None):
    with tempfile.TemporaryDirectory(prefix="biglybtc-windows-smoke-") as temporary:
        work = Path(temporary).resolve()
        bundle = work / "relocated app Ω"
        with zipfile.ZipFile(archive) as package:
            package.extractall(bundle)
        installed = inventory(bundle, architecture)
        recorded = dict((name, digest) for digest, name in (
            line.split("  ", 1) for line in (bundle / "SHA256SUMS").read_text(encoding="utf-8").splitlines()))
        if recorded != {name: digest for name, digest in installed.items() if name != "SHA256SUMS"}:
            raise ValueError("The extracted Windows package differs from its checksums")

        profile = work / "profile 测试"
        (profile / "active").mkdir(parents=True)
        (profile / "biglybt.config").write_bytes(b"de")
        (profile / "downloads.config").write_bytes(b"d9:downloadslee")
        bin_dir = bundle / "bin"
        env = relocated_environment(bin_dir, os.environ)
        if fresh_default_profile is not None:
            smoke_first_launch(bin_dir / "BiglyBTC.exe", fresh_default_profile, work, env)
            missing = work / "missing explicit profile"
            invalid = subprocess.run([bin_dir / "BiglyBTC.exe", "--profile", missing], cwd=work,
                                     env=env, capture_output=True, timeout=30)
            if (invalid.returncode != 2 or b"Use an existing absolute profile directory" not in invalid.stderr
                    or missing.exists()):
                raise RuntimeError(f"Missing explicit profile diagnostic failed: {invalid}")
        for binary in ("BiglyBTC.exe", "BiglyBTC-headless.exe"):
            result = subprocess.check_output([bin_dir / binary, "--check-profile", profile], cwd=work, env=env, timeout=30)
            report = json.loads(result)
            if (report["status"] != "METADATA_READABLE" or report["payload_reads"] or report["writes"]
                    or (profile / ".azlock").exists()):
                raise RuntimeError(f"{binary} preflight failed: {report}")

        log = work / "startup.log"
        with log.open("wb") as output, subprocess.Popen([bin_dir / "BiglyBTC.exe", "--profile", profile],
                cwd=work, env=env, stdout=output, stderr=subprocess.STDOUT) as process:
            try:
                deadline = time.monotonic() + 45
                while process.poll() is None and time.monotonic() < deadline:
                    started = log.read_bytes()
                    if (b"Library opening: ready" in started and b"Public chat transport: ready" in started
                            and (profile / ".azlock").is_file()):
                        print(started.decode(errors="replace"), end="")
                        return
                    time.sleep(0.2)
                raise RuntimeError(f"Relocated Windows app failed to start (exit {process.poll()}): {log.read_text(errors='replace')}")
            finally:
                if process.poll() is None:
                    process.terminate()
                    process.wait(timeout=10)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("architecture", choices=MACHINE)
    parser.add_argument("--fresh-default-profile", type=Path)
    args = parser.parse_args()
    smoke(args.archive.resolve(strict=True), args.architecture, args.fresh_default_profile)
