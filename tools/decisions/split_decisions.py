#!/usr/bin/env python3
"""The decisions log as one file per decision (decision D-352, #548).

Usage:
  split_decisions.py split [--source-dir DIR]
  split_decisions.py verify --old FILE_OR_REVISION [--source-dir DIR]

`split` moves every entry of `docs/decisions.md` into its own file,
`docs/decisions/D-<number>.md`, and takes it out of `docs/decisions.md`. An
entry runs from its heading line, `## D-<number>: <title>`, to the next such
heading or the end of the file, and its bytes are copied unchanged, the
blank lines after it included. A heading inside a fenced code block is not
an entry. The rest of `docs/decisions.md` stays as it is.

It is idempotent: an entry whose file already holds the same bytes is only
taken out of `docs/decisions.md`. An entry whose file exists with other
bytes, or two entries of one number, stop it before anything is written. So
a pull request that still adds its entry to `docs/decisions.md` moves it
with the same command.

`verify` puts the entries of the files back together, in number order, and
compares them with the entries of an old `docs/decisions.md`, also in number
order (the old file was not always in number order). `--old` is a file, or
`REVISION:PATH` read with `git show`. It prints a unified diff of the two,
which is empty when they agree, and checks that `docs/decisions.md` holds no
entry.

Exit status: 0 done (verify: no difference), 1 a difference or a refusal,
2 could not run. Standard library only.
"""

import argparse
import difflib
import pathlib
import re
import subprocess
import sys

HEADING = re.compile(rb"^## D-([0-9]+): ")
# A fence opens with three or more backticks or tildes; only a line of the
# same character, at least as many, closes it.
FENCE = re.compile(rb"^(`{3,}|~{3,})")
LOG = pathlib.Path("docs/decisions.md")
DIRECTORY = pathlib.Path("docs/decisions")

EXIT_OK = 0
EXIT_DIFFERENT = 1
EXIT_ERROR = 2


def entries_of(text):
    """The text before the first entry, and each entry as (number, bytes)."""
    lines = text.splitlines(keepends=True)
    starts = []
    opening = None
    for index, line in enumerate(lines):
        marker = FENCE.match(line)
        if opening is None and marker:
            opening = marker.group(1)
            continue
        if opening is not None:
            if (marker and marker.group(1)[:1] == opening[:1] and
                    len(marker.group(1)) >= len(opening) and
                    not line[len(marker.group(1)):].strip()):
                opening = None
            continue
        match = HEADING.match(line)
        if match:
            starts.append((index, int(match.group(1))))
    if opening is not None:
        # Every entry after it would stay in the log unseen.
        raise RuntimeError("an unclosed code fence; nothing split")
    if not starts:
        return text, []
    head = b"".join(lines[:starts[0][0]])
    entries = []
    for position, (first, number) in enumerate(starts):
        end = starts[position + 1][0] if position + 1 < len(starts) else len(lines)
        entries.append((number, b"".join(lines[first:end])))
    return head, entries


def file_of(source, number):
    """The file of decision `number`: no padding, so D-7 is D-7.md."""
    return source / DIRECTORY / "D-{}.md".format(number)


def split(source):
    """Moves the entries of the log into their files; see the module."""
    log = source / LOG
    head, entries = entries_of(log.read_bytes())
    numbers = [number for number, _ in entries]
    twice = sorted({number for number in numbers if numbers.count(number) > 1})
    if twice:
        print("split: two entries of " +
              ", ".join("D-{}".format(n) for n in twice), file=sys.stderr)
        return EXIT_DIFFERENT
    refused = []
    for number, text in entries:
        target = file_of(source, number)
        if target.exists() and target.read_bytes() != text:
            refused.append(target)
    if refused:
        for target in refused:
            print("split: {} exists with other bytes; nothing written".format(
                target.relative_to(source)), file=sys.stderr)
        return EXIT_DIFFERENT
    (source / DIRECTORY).mkdir(parents=True, exist_ok=True)
    written = 0
    for number, text in entries:
        target = file_of(source, number)
        if not target.exists():
            target.write_bytes(text)
            written += 1
    if entries:
        log.write_bytes(head)
    print("split: {} entries, {} files written, {} already there".format(
        len(entries), written, len(entries) - written))
    return EXIT_OK


def read_old(source, old):
    """The bytes of `old`: a file, or REVISION:PATH through git."""
    if ":" in old and not pathlib.Path(old).exists():
        result = subprocess.run(["git", "-C", str(source), "show", old],
                                capture_output=True, check=False)
        if result.returncode != 0:
            raise RuntimeError(result.stderr.decode(errors="replace").strip())
        return result.stdout
    return pathlib.Path(old).read_bytes()


def verify(source, old):
    """Compares the files with the old log's entries; see the module."""
    _, entries = entries_of(read_old(source, old))
    before = b"".join(text for _, text in sorted(entries, key=lambda e: e[0]))
    files = []
    for path in (source / DIRECTORY).glob("D-*.md"):
        match = re.fullmatch(r"D-([1-9][0-9]*)\.md", path.name)
        if match:
            files.append((int(match.group(1)), path))
    old_numbers = {number for number, _ in entries}
    after = b"".join(path.read_bytes()
                     for number, path in sorted(files)
                     if number in old_numbers)
    diff = list(difflib.unified_diff(
        before.decode("utf-8").splitlines(keepends=True),
        after.decode("utf-8").splitlines(keepends=True),
        fromfile="old entries, in number order",
        tofile="docs/decisions/D-*.md, in number order"))
    sys.stdout.writelines(diff)
    missing = sorted(old_numbers - {number for number, _ in files})
    _, left = entries_of((source / LOG).read_bytes())
    print("verify: {} old entries, {} files of them, {} missing, "
          "diff {} lines, {} entries left in {}".format(
              len(entries), len(old_numbers) - len(missing), len(missing),
              len(diff), len(left), LOG))
    if diff or missing or left:
        return EXIT_DIFFERENT
    return EXIT_OK


def main(arguments):
    parser = argparse.ArgumentParser(
        description="The decisions log as one file per decision (D-352).")
    parser.add_argument("command", choices=("split", "verify"))
    parser.add_argument("--source-dir", type=pathlib.Path,
                        default=pathlib.Path("."),
                        help="repository root (default: the current directory)")
    parser.add_argument("--old", help="verify: the old docs/decisions.md, a "
                        "file or REVISION:PATH")
    options = parser.parse_args(arguments)
    try:
        if options.command == "split":
            return split(options.source_dir)
        if not options.old:
            parser.error("verify needs --old")
        return verify(options.source_dir, options.old)
    except (OSError, RuntimeError, UnicodeDecodeError) as error:
        print("split_decisions: {}".format(error), file=sys.stderr)
        return EXIT_ERROR


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
