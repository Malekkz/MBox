#!/usr/bin/env python3
"""The contracts' versions (#581 part C, decision D-368): one change-log
file per version, the header's version the newest of them, and no version
missing unless withdrawn.

Each contract `docs/contracts/<contract>.md` that has a directory
`docs/contracts/changes/<contract>/` keeps one file there per version,
`<major>.<minor>.md` or `<major>.<minor>.<patch>.md`, with a line
`Date: YYYY-MM-DD`. A version the lead reserved and then withdrew has a file
with the line `Status: withdrawn (never published)`. The check fails when:

- the header's `| Contract version | X |` is not the highest version whose
  file is not withdrawn;
- a file's name is not a version, or it has no `Date:` line;
- a version is missing: within a major version the minors run on by one
  from 0.1 or N.0, a new major starts at .0 after a version of the one
  before, and a patch x.y.z needs x.y and, above 1, x.y.(z-1);
- a version in the reservation table of `docs/contracts/README.md`
  ("Reserved versions") already has a file, is not above its contract's
  header, or names a contract that has no directory.

Usage:
  contract_versions.py --source-dir DIR

Exits 0 with one line per contract, 1 with one line per finding, 2 if it
cannot run.
"""

import argparse
import pathlib
import re
import sys

CONTRACTS = pathlib.Path("docs/contracts")
CHANGES = CONTRACTS / "changes"
VERSION = re.compile(r"^(\d+)\.(\d+)(?:\.(\d+))?$")
HEADER = re.compile(r"^\|\s*Contract version\s*\|\s*([0-9.]+)\s*\|\s*$")
DATE = re.compile(r"^Date: \d{4}-\d{2}-\d{2}\s*$", re.MULTILINE)
WITHDRAWN = re.compile(r"^Status: withdrawn \(never published\)",
                       re.MULTILINE)
RESERVED = "## Reserved versions"


def parse(text):
    """`text` as a version tuple, (major, minor) or (major, minor, patch),
    or None."""
    match = VERSION.match(text)
    if not match:
        return None
    return tuple(int(part) for part in match.groups() if part is not None)


def show(version):
    return ".".join(str(part) for part in version)


def header_version(path):
    """The contract's `Contract version`, as text, or None."""
    for line in path.read_text(encoding="utf-8").splitlines():
        match = HEADER.match(line)
        if match:
            return match.group(1)
    return None


def missing(versions):
    """The rule each version of `versions` breaks by its neighbours, one
    message per version."""
    found = []
    majors = {version[0] for version in versions}
    for version in sorted(versions):
        major, minor = version[0], version[1]
        if len(version) == 3:
            patch = version[2]
            if patch == 0:
                found.append(f"{show(version)}: a patch starts at 1")
            elif (major, minor) not in versions:
                found.append(f"{show(version)}: {major}.{minor} has no file")
            elif patch > 1 and (major, minor, patch - 1) not in versions:
                found.append(
                    f"{show(version)}: {major}.{minor}.{patch - 1} has no "
                    "file")
            continue
        if major == 0 and minor == 0:
            found.append("0.0: a draft starts at 0.1")
        elif minor > 1 or (major > 0 and minor == 1):
            if (major, minor - 1) not in versions:
                found.append(
                    f"{show(version)}: {major}.{minor - 1} has no file")
        elif major > 0 and minor == 0 and major - 1 not in majors:
            found.append(
                f"{show(version)}: no version {major - 1}.x before it")
    return found


def reservations(text):
    """The rows of the "Reserved versions" table: (contract, version, line)."""
    rows = []
    inside = False
    for number, line in enumerate(text.splitlines(), start=1):
        if line.startswith("## "):
            inside = line.strip() == RESERVED
            continue
        if not inside or not line.startswith("|"):
            continue
        cells = [cell.strip() for cell in line.strip().strip("|").split("|")]
        if len(cells) < 2 or cells[0] in ("Contract", "") or \
                set(cells[0]) <= set("- :"):
            continue
        rows.append((cells[0].strip("`"), cells[1], number))
    return rows


def check(root):
    """(findings, summary lines) for the tree at `root`."""
    findings = []
    summary = []
    headers = {}
    changes = root / CHANGES
    directories = sorted(path for path in changes.iterdir()
                         if path.is_dir()) if changes.is_dir() else []
    for directory in directories:
        name = directory.name
        contract = root / CONTRACTS / f"{name}.md"
        where = f"{CHANGES}/{name}"
        if not contract.is_file():
            findings.append(f"{where}: no contract {CONTRACTS}/{name}.md")
            continue
        versions = {}
        for path in sorted(directory.iterdir()):
            version = parse(path.stem) if path.suffix == ".md" else None
            if version is None:
                findings.append(f"{where}/{path.name}: not a version's file "
                                "(<major>.<minor>[.<patch>].md)")
                continue
            text = path.read_text(encoding="utf-8")
            if not DATE.search(text):
                findings.append(f"{where}/{path.name}: no 'Date: YYYY-MM-DD' "
                                "line")
            versions[version] = bool(WITHDRAWN.search(text))
        findings += [f"{where}: {each}" for each in missing(set(versions))]
        published = [version for version, gone in versions.items()
                     if not gone]
        newest = max(published) if published else None
        stated = header_version(contract)
        headers[name] = parse(stated) if stated else None
        if stated is None:
            findings.append(f"{CONTRACTS}/{name}.md: no '| Contract version "
                            "| X |' line")
        elif newest is None or parse(stated) != newest:
            findings.append(
                f"{CONTRACTS}/{name}.md: the header says {stated}, the "
                "newest change-log file is "
                f"{show(newest) if newest else 'none'}")
        summary.append(f"{name}: {len(versions)} versions, "
                       f"{sum(versions.values())} withdrawn, header "
                       f"{stated}")
    readme = root / CONTRACTS / "README.md"
    if readme.is_file():
        for name, text, number in reservations(
                readme.read_text(encoding="utf-8")):
            where = f"{CONTRACTS}/README.md:{number}"
            version = parse(text)
            if name not in headers:
                findings.append(f"{where}: {name} has no {CHANGES}/{name}/")
            elif version is None:
                findings.append(f"{where}: {text} is not a version")
            elif (root / CHANGES / name / f"{text}.md").is_file():
                findings.append(f"{where}: {name} {text} is reserved and "
                                "already has its file")
            elif headers[name] is not None and version <= headers[name]:
                findings.append(f"{where}: {name} {text} is reserved but "
                                f"not above the header's "
                                f"{show(headers[name])}")
    return findings, summary


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--source-dir", required=True, type=pathlib.Path)
    args = parser.parse_args()
    if not (args.source_dir / CONTRACTS).is_dir():
        print(f"contract_versions: no {CONTRACTS} under {args.source_dir}",
              file=sys.stderr)
        return 2
    findings, summary = check(args.source_dir)
    for line in findings:
        print(line)
    if findings:
        print(f"contract_versions: {len(findings)} findings")
        return 1
    for line in summary:
        print(f"contract_versions: {line}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
