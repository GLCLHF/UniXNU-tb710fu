#!/usr/bin/env python3
"""Check the decision logic of narrowed menu scans; needs no prepared sources."""
from pathlib import Path
import shutil
import subprocess
root = Path(__file__).resolve().parents[1]
out = root / "out/scan-narrow-test"
out.mkdir(parents=True, exist_ok=True)
subprocess.run([shutil.which("clang"), "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
    "-fsanitize=address,undefined", "-I", str(root / "include"), str(root / "tests/scan_narrow_test.c"),
    "-o", str(out / "scan-narrow-test")], check=True)
raise SystemExit(subprocess.run([str(out / "scan-narrow-test")], timeout=15).returncode)
