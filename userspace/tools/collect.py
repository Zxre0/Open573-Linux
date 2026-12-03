#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Collect a GC573 diagnostic report: PCI facts from sysfs and gc573d state.

Read-only: no MMIO access, configuration writes or sudo.
"""
import argparse
import datetime
import importlib.util
import json
import os
from pathlib import Path
import platform
import re
import resource
import shutil
import struct
import subprocess
import sys

PROJECT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(PROJECT / 'app'))
import gc573_client as client  # noqa: E402

CHECK_SECONDS = 30


def read_text(path):
    try:
        return path.read_text().strip()
    except OSError as exc:
        return {"error": str(exc)}


def decode_header(data):
    if len(data) < 64:
        raise ValueError(f"PCI header is only {len(data)} bytes (need 64)")
    vendor, device, command, status = struct.unpack_from("<HHHH", data)
    subvendor, subdevice = struct.unpack_from("<HH", data, 0x2C)
    return {
        "vendor": f"0x{vendor:04x}", "device": f"0x{device:04x}",
        "subsystem_vendor": f"0x{subvendor:04x}",
        "subsystem_device": f"0x{subdevice:04x}",
        "command": f"0x{command:04x}", "status": f"0x{status:04x}",
        "memory_decode_enabled": bool(command & 2),
        "bus_master_enabled": bool(command & 4),
        "revision": data[8], "header_type": data[14],
        "bars_raw": [f"0x{x:08x}" for x in struct.unpack_from("<6I", data, 0x10)],
    }


def link_name(path):
    return path.resolve().name if path.is_symlink() else None


def collect_pci(bdf, root=Path("/sys/bus/pci/devices"), vfio=Path("/dev/vfio")):
    device = root / bdf
    if not device.is_dir():
        raise ValueError(f"PCI device {bdf} does not exist")
    fields = ("vendor", "device", "subsystem_vendor", "subsystem_device", "class",
              "revision", "resource", "current_link_speed", "current_link_width",
              "max_link_speed", "max_link_width", "enable", "irq", "modalias")
    group = link_name(device / "iommu_group")
    result = {
        "bdf": bdf,
        "pci": {name: read_text(device / name) for name in fields},
        "driver": link_name(device / "driver"),
        "iommu_group": group,
    }
    if group is not None:
        members = device / "iommu_group" / "devices"
        try:
            result["iommu_group_devices"] = {
                path.name: link_name(path / "driver") for path in sorted(members.iterdir())}
        except OSError as exc:
            result["iommu_group_devices"] = {"error": str(exc)}
        node = vfio / group
        result["vfio_group_node"] = {
            "path": str(node), "exists": node.exists(),
            "read_write": os.access(node, os.R_OK | os.W_OK)}
    try:
        with (device / "config").open("rb") as stream:
            header = stream.read(64)
        result["pci_header"] = decode_header(header)
        result["pci_header_hex"] = header.hex()
    except (OSError, ValueError) as exc:
        result["pci_header"] = {"error": str(exc)}
    return result


def find_gc573d():
    built = PROJECT / ".build/gc573d"
    if built.is_file() and os.access(built, os.X_OK):
        return str(built)
    return shutil.which("gc573d")


def run_check(binary):
    if binary is None:
        return {"error": "gc573d was not found (build it with make, or install it)"}
    try:
        done = subprocess.run([binary, "--check"], capture_output=True, text=True,
                              timeout=CHECK_SECONDS)
    except (OSError, subprocess.TimeoutExpired) as exc:
        return {"binary": binary, "error": str(exc)}
    return {"binary": binary, "exit_status": done.returncode,
            "output": done.stdout.splitlines(), "errors": done.stderr.splitlines()}


def collect_daemon():
    try:
        return {"running": True, "status": client.status()}
    except client.Unavailable as exc:
        return {"running": False, "error": str(exc)}


def memlock_limit():
    soft, hard = resource.getrlimit(resource.RLIMIT_MEMLOCK)
    show = lambda value: "unlimited" if value == resource.RLIM_INFINITY else value
    return {"soft_bytes": show(soft), "hard_bytes": show(hard)}


def find_card(bdf=None):
    spec = importlib.util.spec_from_file_location("find_card", Path(__file__).with_name("find-card.py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.find_card(bdf)


def collect(bdf):
    result = {
        "collected_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "kernel": platform.release(),
        "kernel_command_line": read_text(Path("/proc/cmdline")),
        "memlock_limit": memlock_limit(),
    }
    try:
        result["card"] = collect_pci(bdf if bdf else find_card())
    except (OSError, ValueError) as exc:
        result["card"] = {"error": str(exc)}
    result["daemon"] = collect_daemon()
    result["check"] = run_check(find_gc573d())
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--bdf", help="PCI address, when more than one GC573 is installed")
    args = parser.parse_args()
    if args.bdf is not None:
        if not re.fullmatch(r"[0-9a-fA-F]{4}:[0-9a-fA-F]{2}:[0-9a-fA-F]{2}\.[0-7]", args.bdf):
            parser.error("Expected a PCI address such as 0000:05:00.0")
        args.bdf = args.bdf.lower()
    print(json.dumps(collect(args.bdf), indent=2))


if __name__ == "__main__":
    main()
