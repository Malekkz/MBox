#!/usr/bin/env python3
"""One-off: splits each contract's change-log table into one file per
version (#581 part C, D-368). Re-runnable against a fresh checkout of main
until part C merges, and removed from the tree in that last regeneration:

  split_change_logs.py --source-dir DIR

For each of config-schemas, driver-interface, tag-database it reads the
table under "## N. Change log", writes docs/contracts/changes/<c>/<v>.md,
replaces the table with a pointer paragraph, and verifies that every row's
text is in exactly one file, unchanged. Erratum and editorial rows become
dated lines in their version's file. TD 0.21 gets a withdrawn file (the
lead's ruling on #581 C, 2026-12-26).
"""

import argparse
import pathlib
import re
import sys

CONTRACTS = {
    "config-schemas": "Configuration schemas",
    "driver-interface": "Driver interface",
    "tag-database": "Tag database",
}
WITHDRAWN = {
    ("tag-database", "0.21"): (
        "2026-12-26",
        "Never published: the history went from 0.20 to 0.22 on 2026-11-16, "
        "and the migration notes of 0.22 and 0.23 say 0.21 was never used. "
        "Recorded for the version check (#581 part C, D-368; the lead's "
        "ruling)."),
}
SECTION = re.compile(r"^## (\d+)\. Change log\s*$")
ROW_VERSION = re.compile(
    r"^(\d+\.\d+(?:\.\d+)?)(?:\s+\((erratum|editorial)\))?$")


def cells(line):
    """The cells of a table row, split on unescaped pipes."""
    parts = re.split(r"(?<!\\)\|", line.strip())
    return [part.strip() for part in parts[1:-1]]


def split(root, name, title):
    path = root / "docs" / "contracts" / f"{name}.md"
    lines = path.read_text(encoding="utf-8").split("\n")
    start = next(i for i, line in enumerate(lines) if SECTION.match(line))
    number = SECTION.match(lines[start]).group(1)
    first = start + 1
    while not lines[first].startswith("|"):
        first += 1
    # The table may hold blank lines (TD 18), which GitHub shows as
    # several tables; it ends at the first line that is neither a row nor
    # a blank line before one.
    last = first
    while last < len(lines):
        if lines[last].startswith("|"):
            last += 1
            continue
        ahead = last
        while ahead < len(lines) and not lines[ahead].strip():
            ahead += 1
        if ahead < len(lines) and lines[ahead].startswith("|") and \
                ahead > last:
            last = ahead
            continue
        break
    head = cells(lines[first])
    assert head == ["Version", "Date", "Change"], head
    entries = {}
    order = []
    rows = []
    for line in lines[first + 2:last]:
        if not line.strip() or cells(line) == head or \
                set(line.replace("|", "").strip()) <= set("- :"):
            continue
        version_cell, date, change = cells(line)
        match = ROW_VERSION.match(version_cell)
        assert match, (name, version_cell)
        version, kind = match.groups()
        rows.append((version, kind, date, change))
        entry = entries.setdefault(version, {"date": None, "change": None,
                                             "extra": []})
        if version not in order:
            order.append(version)
        if kind:
            entry["extra"].append((kind, date, change))
        else:
            assert entry["change"] is None, (name, version)
            entry["date"], entry["change"] = date, change
    # After the table, TD keeps one "Migration, A to B" note per step, to
    # the end of the section; each goes to B's file, whole.
    end = last
    while end < len(lines) and not lines[end].startswith("## "):
        end += 1
    notes = {}
    current = None
    for line in lines[last:end]:
        match = re.match(r"^Migration, (\S+) to (\d+\.\d+(?:\.\d+)?)\b",
                         line)
        if match:
            current = match.group(2)
            assert current not in notes, (name, current)
            notes[current] = [line]
        elif current is not None:
            notes[current].append(line)
        else:
            assert not line.strip(), (name, "text before a note", line)
    notes = {version: "\n".join(body).strip()
             for version, body in notes.items()}
    out = root / "docs" / "contracts" / "changes" / name
    out.mkdir(parents=True, exist_ok=True)
    for old in out.glob("*.md"):
        old.unlink()
    for version, entry in entries.items():
        kind_line = []
        if entry["change"] is None:
            # A version published as an erratum only (CS 0.26.1).
            kind, entry["date"], entry["change"] = entry["extra"].pop(0)
            kind_line = [f"Kind: {kind}", ""]
        text = [f"# {title} {version}", "", f"Date: {entry['date']}", ""] + \
            kind_line + [entry["change"].replace("\\|", "|")]
        if version in notes:
            text += ["", notes.pop(version)]
        for kind, date, change in entry["extra"]:
            text += ["", f"{kind.capitalize()} ({date}): "
                     + change.replace("\\|", "|")]
        (out / f"{version}.md").write_text("\n".join(text) + "\n",
                                           encoding="utf-8")
    for (contract, version), (date, why) in WITHDRAWN.items():
        if contract == name:
            assert version not in entries
            (out / f"{version}.md").write_text(
                f"# {title} {version}\n\nDate: {date}\n\n"
                "Status: withdrawn (never published)\n\n" + why + "\n",
                encoding="utf-8")
    pointer = [
        f"Each version's change is in its own file, "
        f"`docs/contracts/changes/{name}/<version>.md`: its date, the change "
        "and its migration note, and any erratum or editorial note, dated. "
        "A version that was reserved and never published has a file that "
        "says it was withdrawn. The header's `Contract version` is the "
        "newest published file; `tools/check/contract_versions.py` checks "
        "that and that no version is missing (#581, D-368). A new version "
        "takes the number the lead reserved for it in "
        "`docs/contracts/README.md` (\"Reserved versions\").",
    ]
    assert not notes, (name, "notes for no version", list(notes))
    lines[first:end] = pointer + ([""] if end < len(lines) else [])
    path.write_text("\n".join(lines), encoding="utf-8")
    # Every row arrives whole, once.
    for version, kind, date, change in rows:
        body = (out / f"{version}.md").read_text(encoding="utf-8")
        assert body.count(change.replace("\\|", "|")) == 1, (name, version)
        assert date in body, (name, version, date)
    return number, len(rows), len(entries)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--source-dir", required=True, type=pathlib.Path)
    args = parser.parse_args()
    for name, title in CONTRACTS.items():
        number, rows, versions = split(args.source_dir, name, title)
        print(f"{name}: section {number}, {rows} rows, {versions} versions")
    return 0


if __name__ == "__main__":
    sys.exit(main())
