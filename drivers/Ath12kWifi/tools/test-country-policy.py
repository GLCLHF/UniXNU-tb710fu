#!/usr/bin/env python3
"""Check when the firmware country scan may start; needs no prepared sources."""
from pathlib import Path
import shutil
import subprocess
root = Path(__file__).resolve().parents[1]
out = root / "out/country-policy-test"
out.mkdir(parents=True, exist_ok=True)
subprocess.run([shutil.which("clang"), "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
    "-fsanitize=address,undefined", "-I", str(root / "include"), str(root / "tests/country_policy_test.c"),
    "-o", str(out / "country-policy-test")], check=True)
raise SystemExit(subprocess.run([str(out / "country-policy-test")], timeout=15).returncode)
