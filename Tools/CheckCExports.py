# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
"""Compare real DLL or ELF exports with the public C header."""
import argparse
from pathlib import Path
import re
import subprocess


def exported(binary):
    windows = binary.suffix.lower() == ".dll"
    tool = ["dumpbin", "/nologo", "/exports"] if windows else ["nm", "-D", "--defined-only"]
    lines = subprocess.check_output([*tool, str(binary)]).decode("utf-8", errors="replace")
    pattern = r"^\s*\d+\s+[\dA-F]+\s+[\dA-F]+\s+(\S+)" if windows else r"^[\da-fA-F]+\s+\w\s+(\S+)"
    return set(re.findall(pattern, lines, re.MULTILINE))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("library", type=Path)
    args = parser.parse_args()
    header = Path(__file__).resolve().parents[1] / "include/luauflow/c_api.h"
    expected = set(re.findall(r"^LF_C_API .+?\b(lf_\w+)\(", header.read_text("utf8"), re.MULTILINE))
    actual = exported(args.library)
    if actual != expected or not actual:
        raise SystemExit(f"Missing {sorted(expected-actual)}, extra {sorted(actual-expected)}")
    print(f"{args.library}: all {len(actual)} API symbols, no extra exports")


if __name__ == "__main__":
    main()
