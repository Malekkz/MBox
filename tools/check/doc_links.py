#!/usr/bin/env python3
"""Relative links in the documentation (#581, decision D-368): every
Markdown link under `docs/` and in every `README.md` that points into the
repository names a file that exists, and its `#anchor`, if any, a heading
of that file.

Links with a scheme (`https:`, `mailto:` and so on) are not checked; nor is
text in code: fenced blocks and inline code spans. Anchors follow GitHub's
rule: the heading's text in lower case, with every character but letters,
digits, spaces, hyphens and underscores dropped, and spaces made hyphens;
the second of two equal headings is `<anchor>-1`, and so on.

Usage:
  doc_links.py --source-dir DIR

Exits 0 with the number of links checked, 1 with one line per broken link,
2 if it cannot run.
"""

import argparse
import pathlib
import re
import sys

SKIPPED = ("third-party/", "build/", "stage/", ".git/")
FENCE = re.compile(r"^\s*(`{3,}|~{3,})")
INLINE_CODE = re.compile(r"(`+)(?:(?!\1).)+?\1")
LINK = re.compile(r"(?<!\!)\[[^\]]*\]\(\s*<?([^)\s>]+)>?(?:\s+\"[^\"]*\")?\s*\)")
IMAGE = re.compile(r"!\[[^\]]*\]\(\s*<?([^)\s>]+)>?(?:\s+\"[^\"]*\")?\s*\)")
REFERENCE = re.compile(r"^\s{0,3}\[[^\]]+\]:\s*<?(\S+?)>?(?:\s+.*)?$")
HEADING = re.compile(r"^\s{0,3}#{1,6}\s+(.*?)\s*#*\s*$")
SCHEME = re.compile(r"^[A-Za-z][A-Za-z0-9+.-]*:")


def outside_fences(text):
    """The lines of `text` outside fenced blocks, with their numbers."""
    lines = []
    fence = None
    for number, line in enumerate(text.splitlines(), start=1):
        match = FENCE.match(line)
        if match:
            marker = match.group(1)
            if fence is None:
                fence = marker[0] * len(marker)
            elif marker.startswith(fence):
                fence = None
            continue
        if fence is None:
            lines.append((number, line))
    return lines


def slug(heading):
    """GitHub's anchor of a heading's text."""
    text = re.sub(r"`([^`]*)`", r"\1", heading)
    text = re.sub(r"\[([^\]]*)\]\([^)]*\)", r"\1", text)
    text = text.strip().lower()
    text = "".join(c for c in text if c.isalnum() or c in " -_")
    return text.replace(" ", "-")


def anchors(text):
    """Every anchor the headings of `text` give."""
    found = set()
    counts = {}
    for _, line in outside_fences(text):
        match = HEADING.match(line)
        if not match:
            continue
        base = slug(match.group(1))
        count = counts.get(base, 0)
        counts[base] = count + 1
        found.add(base if count == 0 else f"{base}-{count}")
    return found


def links(text):
    """(line, target) of every link and reference definition of `text`."""
    found = []
    for number, raw in outside_fences(text):
        line = INLINE_CODE.sub("", raw)
        for pattern in (LINK, IMAGE):
            found.extend((number, match.group(1))
                         for match in pattern.finditer(line))
        match = REFERENCE.match(line)
        if match:
            found.append((number, match.group(1)))
    return found


def checked_files(source):
    """The Markdown files to check: docs/ and every README.md."""
    files = set(source.glob("docs/**/*.md"))
    files.update(source.glob("**/README.md"))
    return sorted(path for path in files
                  if not any(str(path.relative_to(source)).startswith(skip)
                             for skip in SKIPPED))


def faults(source, files):
    """One line per broken link of `files`, and the number checked."""
    found = []
    checked = 0
    cache = {}
    for path in files:
        text = path.read_text(encoding="utf-8")
        name = path.relative_to(source)
        for number, target in links(text):
            if SCHEME.match(target):
                continue
            checked += 1
            file_part, _, anchor = target.partition("#")
            if file_part:
                linked = (path.parent / file_part).resolve()
                try:
                    linked.relative_to(source.resolve())
                except ValueError:
                    found.append(f"{name}:{number}: {target}: outside the "
                                 "repository")
                    continue
                if not linked.exists():
                    found.append(f"{name}:{number}: {target}: no such file")
                    continue
            else:
                linked = path.resolve()
            if anchor and linked.is_file() and linked.suffix == ".md":
                if linked not in cache:
                    cache[linked] = anchors(linked.read_text(encoding="utf-8"))
                if anchor not in cache[linked]:
                    found.append(f"{name}:{number}: {target}: no heading "
                                 f"#{anchor}")
    return found, checked


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--source-dir", required=True)
    args = parser.parse_args(argv)
    source = pathlib.Path(args.source_dir)
    if not (source / "docs").is_dir():
        print(f"doc_links: {source} has no docs/", file=sys.stderr)
        return 2
    files = checked_files(source)
    found, checked = faults(source, files)
    for line in found:
        print(f"doc_links: {line}")
    if found:
        return 1
    print(f"doc_links: {len(files)} files, {checked} relative links, "
          "none broken")
    return 0


if __name__ == "__main__":
    sys.exit(main())
