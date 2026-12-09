#!/usr/bin/env python3
"""The fuzz build made every fuzz test's executable (decision D-280). The
`fuzz` build preset builds only `scada-fuzz-targets`; this check runs after
that build and before the fuzz run. It fails closed:
- a build directory with no test labelled `fuzz` fails it;
- so does a `fuzz` test that does not name exactly one executable in
  REQUIRED_FILES;
- so does an executable that is missing or cannot be run.

Usage:
  fuzz_targets.py verify --build-dir DIR

`verify` reads the tests of the build directory from
`ctest --show-only=json-v1` and exits 0 if every fuzz test's executable was
built, 1 with one line per fault otherwise, and 2 if it cannot run.
"""

import argparse
import json
import os
import subprocess
import sys


def property_of(test, name):
    """The value of one property of a test of ctest's JSON, or None."""
    for prop in test.get("properties", []):
        if prop.get("name") == name:
            return prop.get("value")
    return None


def read_tests(build_dir):
    """Every test of `build_dir`: (name, labels, required files)."""
    result = subprocess.run(
        ["ctest", "--test-dir", build_dir, "--show-only=json-v1"],
        capture_output=True, text=True, check=False)
    if result.returncode != 0:
        raise RuntimeError(result.stderr.strip() or "ctest failed")
    tests = []
    for test in json.loads(result.stdout).get("tests", []):
        labels = property_of(test, "LABELS") or []
        required = property_of(test, "REQUIRED_FILES") or []
        if isinstance(required, str):
            required = [required]
        tests.append((test["name"], list(labels), list(required)))
    return tests


def is_runnable(path):
    """True if `path` is a regular file this process can run."""
    return os.path.isfile(path) and os.access(path, os.X_OK)


def faults(tests, runnable=is_runnable):
    """One line for each fuzz test whose executable the build did not make."""
    found = []
    count = 0
    for name, labels, required in tests:
        if "fuzz" not in labels:
            continue
        count += 1
        if len(required) != 1:
            found.append(f"{name}: {len(required)} files in REQUIRED_FILES, "
                         "not exactly its executable")
            continue
        if not runnable(required[0]):
            found.append(f"{name}: {required[0]} was not built; "
                         "is it a dependency of scada-fuzz-targets?")
    if count == 0:
        found.append("no test is labelled fuzz")
    return found


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)
    verify = sub.add_parser("verify")
    verify.add_argument("--build-dir", required=True)
    args = parser.parse_args(argv)
    try:
        tests = read_tests(args.build_dir)
    except (RuntimeError, OSError, ValueError) as error:
        print(f"fuzz_targets: {error}", file=sys.stderr)
        return 2
    found = faults(tests)
    for line in found:
        print(f"fuzz_targets: {line}")
    if found:
        return 1
    count = sum(1 for _, labels, _ in tests if "fuzz" in labels)
    print(f"fuzz_targets: {count} fuzz tests, each executable built")
    return 0


if __name__ == "__main__":
    sys.exit(main())
