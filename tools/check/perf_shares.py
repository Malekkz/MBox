#!/usr/bin/env python3
"""The perf tests' shares (decision D-270): every test labelled `perf`
carries exactly one label `perf-share-<n>`, 1 to N, no other test carries
one, and every share has a test. It fails closed: a test with no share, or
two, a share label outside 1 to N or on a test that is not `perf`, and a
share that selects no test each fail the check.

The tests labelled `perf-root` run as root, in a step of their own (#108,
D-340). `perf-root-tests.json` in the build directory names, for each
share, the tests that must carry that label (the ROOT_TESTS of
`scada_perf_share`); a share whose `perf-root` tests are not exactly those
fails the check too, so that a lost label cannot empty the root step
unseen.

Usage:
  perf_shares.py verify --build-dir DIR --shares N
  perf_shares.py list --build-dir DIR [--share K]
  perf_shares.py root --build-dir DIR --share K

`verify` reads the tests of the build directory from
`ctest --show-only=json-v1` and exits 0 if the shares are sound, 1 with one
line per fault otherwise, 2 if it cannot run. `list` prints the perf tests,
one per line with its share, sorted: the record of which tests a share runs.
`root` checks share K's `perf-root` tests as `verify` does and prints their
number: 0 exit and the number if they match, 1 with the faults otherwise.
"""

import argparse
import json
import os
import re
import subprocess
import sys

SHARE_LABEL = re.compile(r"perf-share-(.*)")


def labels_of(test):
    """The labels of one test of ctest's JSON."""
    for prop in test.get("properties", []):
        if prop.get("name") == "LABELS":
            return list(prop.get("value", []))
    return []


def read_tests(build_dir):
    """Every test of `build_dir`: (name, labels)."""
    result = subprocess.run(
        ["ctest", "--test-dir", build_dir, "--show-only=json-v1"],
        capture_output=True, text=True, check=False)
    if result.returncode != 0:
        raise RuntimeError(result.stderr.strip() or "ctest failed")
    return [(test["name"], labels_of(test))
            for test in json.loads(result.stdout).get("tests", [])]


def share_of(labels):
    """The share labels of a test, as found: (shares, bad labels)."""
    shares = []
    bad = []
    for label in labels:
        match = SHARE_LABEL.fullmatch(label)
        if match is None:
            continue
        if match.group(1).isdigit() and not match.group(1).startswith("0"):
            shares.append(int(match.group(1)))
        else:
            bad.append(label)
    return shares, bad


def faults(tests, shares):
    """One line for each way `tests` break the rule for `shares` shares."""
    found = []
    used = set()
    for name, labels in tests:
        numbers, bad = share_of(labels)
        for label in bad:
            found.append(f"{name}: share label {label} is not 1 to {shares}")
        if "perf" not in labels:
            if numbers or bad:
                found.append(f"{name}: a share label on a test that is not perf")
            continue
        if len(numbers) + len(bad) != 1:
            found.append(f"{name}: {len(numbers) + len(bad)} share labels, "
                         "not exactly one")
        for number in numbers:
            if not 1 <= number <= shares:
                found.append(f"{name}: share {number} is not 1 to {shares}")
            used.add(number)
    for share in range(1, shares + 1):
        if share not in used:
            found.append(f"share {share} selects no test")
    return found


def root_faults(tests, expected):
    """One line for each way the `perf-root` tests of `tests` differ from
    `expected`, share number to the names that must carry the label."""
    found = []
    labelled = {}
    for name, labels in tests:
        if "perf-root" not in labels:
            continue
        numbers, _ = share_of(labels)
        if "perf" not in labels or len(numbers) != 1:
            found.append(f"{name}: perf-root on a test in no one perf share")
            continue
        labelled[name] = numbers[0]
    wanted = {name: share for share, names in expected.items()
              for name in names}
    for name, share in sorted(labelled.items()):
        if wanted.get(name) != share:
            found.append(f"{name}: labelled perf-root in share {share}, "
                         "not one of its ROOT_TESTS")
    for name, share in sorted(wanted.items()):
        if labelled.get(name) != share:
            found.append(f"{name}: a ROOT_TESTS of share {share} without "
                         "the label perf-root in that share")
    return found


def read_expected(build_dir):
    """`perf-root-tests.json` of `build_dir`: share number to names."""
    with open(os.path.join(build_dir, "perf-root-tests.json"),
              encoding="utf-8") as file:
        return {int(share): list(names)
                for share, names in json.load(file).items()}


def perf_tests(tests):
    """The perf tests with their share, sorted by name."""
    listed = []
    for name, labels in tests:
        if "perf" in labels:
            numbers, _ = share_of(labels)
            listed.append((name, numbers[0] if len(numbers) == 1 else None))
    return sorted(listed)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)
    verify = sub.add_parser("verify")
    verify.add_argument("--build-dir", required=True)
    verify.add_argument("--shares", type=int, required=True)
    listing = sub.add_parser("list")
    listing.add_argument("--build-dir", required=True)
    listing.add_argument("--share", type=int)
    root = sub.add_parser("root")
    root.add_argument("--build-dir", required=True)
    root.add_argument("--share", type=int, required=True)
    args = parser.parse_args(argv)
    try:
        tests = read_tests(args.build_dir)
        expected = ({} if args.command == "list"
                    else read_expected(args.build_dir))
    except (RuntimeError, OSError, ValueError) as error:
        print(f"perf_shares: {error}", file=sys.stderr)
        return 2
    if args.command == "root":
        found = root_faults(tests, expected)
        for line in found:
            print(f"perf_shares: {line}")
        if found:
            return 1
        print(len(expected.get(args.share, [])))
        return 0
    if args.command == "list":
        for name, share in perf_tests(tests):
            if args.share is None or share == args.share:
                print(f"{name} share {share}")
        return 0
    if args.shares < 1:
        print("perf_shares: --shares must be at least 1", file=sys.stderr)
        return 2
    found = faults(tests, args.shares) + root_faults(tests, expected)
    for line in found:
        print(f"perf_shares: {line}")
    if found:
        return 1
    counts = {share: 0 for share in range(1, args.shares + 1)}
    for _, share in perf_tests(tests):
        counts[share] += 1
    print("perf_shares: " + ", ".join(
        f"share {share}: {count} tests" for share, count in counts.items()) +
        ", each perf test in exactly one")
    return 0


if __name__ == "__main__":
    sys.exit(main())
