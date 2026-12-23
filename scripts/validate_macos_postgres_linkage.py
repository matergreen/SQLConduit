#!/usr/bin/env python3
"""Reject mixed Homebrew libpq clients before running the macOS live tests."""
import pathlib
import subprocess
import sys


def dependency(binary, name):
    output = subprocess.check_output(["otool", "-L", str(binary)], text=True)
    matches = []
    for line in output.splitlines()[1:]:
        path = line.strip().split(" (compatibility version", 1)[0]
        if pathlib.Path(path).name.startswith(name + ".") or (
            name == "libpqxx" and pathlib.Path(path).name.startswith("libpqxx-")):
            matches.append(path)
    if len(matches) != 1 or not pathlib.Path(matches[0]).is_absolute():
        raise RuntimeError(f"Expected one absolute {name} dependency in {binary}: {matches}")
    return pathlib.Path(matches[0]).resolve(strict=True)


def main(binary):
    direct = dependency(binary, "libpq")
    via_pqxx = dependency(dependency(binary, "libpqxx"), "libpq")
    if direct != via_pqxx:
        raise RuntimeError(
            f"Mixed PostgreSQL clients: executable uses {direct}; libpqxx uses {via_pqxx}. "
            "Place the Homebrew libpq client prefix before the generic/server prefix "
            "in CMAKE_PREFIX_PATH and configure a fresh build directory.")
    print(f"PostgreSQL client linkage is consistent: {direct}")


if __name__ == "__main__":
    main(pathlib.Path(sys.argv[1]))
