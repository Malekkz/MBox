#!/usr/bin/env python3
"""The `decisions` check of `scada_check.py` (decision D-352, #548): the
decisions log as one file per decision, `docs/decisions/D-<number>.md`.

The six rules, each finding one line:
1. Each file is named `D-<number>.md` with no leading zero, holds exactly one
   heading `## D-<number>: <title>` outside fenced code, and the two numbers
   agree. Nothing else is in the directory.
2. Each file has the fields of the format of `docs/decisions.md`: `Date:` in
   ISO form, `Phase / issue:`, `Status:` beginning with a word of
   STATUS_WORDS, and `Context:`, `Decision:` and `Consequences:` (in any of
   the forms the entries use: plain, bold, or as a list item).
3. `docs/decisions.md` holds no entry.
4. Every `D-<number>` cited in a file of the repository has a file, or is
   reserved (the table "Reserved numbers" of `docs/decisions.md`), or is a
   known citation without an entry. A reserved number that has a file is a
   finding: the table must lose it.
5. Supersession is two-way: "Superseded [in part] by D-y" or "Amended by
   D-y" in D-x requires D-y to say "supersedes", "amends" or "revises" D-x,
   and the other way round.
6. With a base revision, no file of `docs/decisions/` that the base has is
   deleted or renamed.

What the log held when it was split and breaks rules 2, 4 or 5 is listed in
`decisions_known.json` (KNOWN) and not reported; the content of an entry is
not edited to pass. An exception that no longer applies is a finding, so the
list only shrinks.

Standard library only.
"""

import datetime
import json
import pathlib
import re
import subprocess

LOG = pathlib.Path("docs/decisions.md")
DIRECTORY = pathlib.Path("docs/decisions")
KNOWN = pathlib.Path(__file__).resolve().parent / "decisions_known.json"

NAME = re.compile(r"D-([1-9][0-9]*)\.md")
HEADING = re.compile(r"^## D-([0-9]+): ", re.M)
# A fence opens with three or more backticks or tildes, and only a line of
# the same character, at least as many, closes it (CommonMark): a ``` line
# inside a ~~~ block is text.
FENCE = re.compile(r"^(`{3,}|~{3,})")
# Rule 3: anything that looks like a heading of a decision.
LOOSE_HEADING = re.compile(r"^#{1,6}\s*D-[0-9]+")
CITATION = re.compile(r"\bD-([0-9]+)\b")
RESERVED_ROW = re.compile(r"^\|\s*D-([0-9]+)\s*\|", re.M)

STATUS_WORDS = ("accepted", "proposed", "approved", "decided", "deferred",
                "ruled", "superseded")
FIELDS = ("Date", "Phase / issue", "Status", "Context", "Decision",
          "Consequences")
# A field as a line: "Context:", "**Context:**", "- **Context:**",
# "**Context**:", and with a qualifier before the colon, "Decision (by the
# product owner):" or "Decision, part 1 (this pull request):" (#549).
_FIELD_LINE = r"^(?:- )?(?:\*\*)?{}(?:\*\*)?(?:[ ,][^:\n]*)?:(?:\*\*)?"
FIELD_LINES = {field: re.compile(_FIELD_LINE.format(re.escape(field)), re.M)
               for field in ("Context", "Decision", "Consequences")}
DATE_LINE = re.compile(r"^Date: ([0-9]{4}-[0-9]{2}-[0-9]{2})\b", re.M)
PHASE_LINE = re.compile(r"^Phase / issue: \S", re.M)
STATUS_LINE = re.compile(r"^Status: (\S+)", re.M)

# Rule 5: the phrase, then the D-numbers up to the end of its clause.
BACK = re.compile(r"(?i)\b(?:superseded(?: in part)?|amended) by\b([^.;:\n]*)")
FORWARD = re.compile(r"(?i)\b(?:supersedes|amends|revises)\b([^.;:\n]*)")
# Directories whose files cite numbers for their own reasons: other
# projects' code, and the fixtures of this check's tests.
NOT_CITING = ("third-party/", "tools/check/tests/fixtures/")


def fences(text):
    """`text` with every line of a fenced code block blanked, and whether a
    fence was left open at the end (which would hide all that follows)."""
    kept = []
    opening = None
    for line in text.splitlines(keepends=True):
        marker = FENCE.match(line)
        if opening is None and marker:
            opening = marker.group(1)
            kept.append("\n")
            continue
        if (opening is not None and marker and
                marker.group(1)[0] == opening[0] and
                len(marker.group(1)) >= len(opening) and
                not line[len(marker.group(1)):].strip()):
            opening = None
            kept.append("\n")
            continue
        kept.append("\n" if opening is not None else line)
    return "".join(kept), opening is not None


def outside_fences(text):
    """`text` with every line inside a fenced code block blanked."""
    return fences(text)[0]


def load_known(path=KNOWN):
    """The known exceptions; empty ones when the file is missing."""
    known = {"missing_fields": {}, "status": [], "one_way": [],
             "cited_without_entry": {}}
    if path.is_file():
        known.update(json.loads(path.read_text(encoding="utf-8")))
    return known


def read_decisions(source):
    """{number: text} of the files, and the findings of rule 1."""
    findings = []
    decisions = {}
    directory = source / DIRECTORY
    if not directory.is_dir():
        return decisions, [f"{DIRECTORY}: no such directory"]
    for path in sorted(directory.iterdir()):
        where = DIRECTORY / path.name
        match = NAME.fullmatch(path.name)
        if not match or not path.is_file():
            findings.append(f"{where}: not a decision file; the directory "
                            "holds only D-<number>.md, no leading zero")
            continue
        number = int(match.group(1))
        text = path.read_text(encoding="utf-8")
        body, unclosed = fences(text)
        if unclosed:
            findings.append(f"{where}: unclosed code fence")
        headings = [int(n) for n in HEADING.findall(body)]
        if len(headings) != 1:
            findings.append(f"{where}: {len(headings)} headings "
                            "'## D-<number>: ', not one")
        elif headings[0] != number:
            findings.append(f"{where}: its heading is D-{headings[0]}")
        decisions[number] = text
    return decisions, findings


def missing_fields(text):
    """The fields of rule 2 that `text` lacks or has in a wrong form."""
    missing = []
    date = DATE_LINE.search(text)
    try:
        if not date:
            raise ValueError
        datetime.date.fromisoformat(date.group(1))
    except ValueError:
        missing.append("Date")
    if not PHASE_LINE.search(text):
        missing.append("Phase / issue")
    if not STATUS_LINE.search(text):
        missing.append("Status")
    for field, line in FIELD_LINES.items():
        if not line.search(text):
            missing.append(field)
    return missing


def status_word_ok(text):
    """True if the Status line begins with a word of STATUS_WORDS; None if
    there is no Status line (rule 2's missing field reports it)."""
    status = STATUS_LINE.search(text)
    if not status:
        return None
    word = re.match(r"[A-Za-z]+", status.group(1))
    return bool(word) and word.group(0).lower() in STATUS_WORDS


def check_fields(decisions, known):
    """Rule 2, with its known exceptions."""
    findings = []
    excepted = {int(n): set(fields)
                for n, fields in known["missing_fields"].items()}
    bad_status = set(known["status"])
    for number, text in sorted(decisions.items()):
        where = DIRECTORY / f"D-{number}.md"
        missing = set(missing_fields(text))
        allowed = excepted.get(number, set())
        for field in sorted(missing - allowed):
            findings.append(f"{where}: no field '{field}' in the form of "
                            f"{LOG}'s Format")
        for field in sorted(allowed - missing):
            findings.append(f"{where}: has '{field}' now; remove it from the "
                            "known exceptions")
        word_ok = status_word_ok(text)
        if word_ok is False and number not in bad_status:
            findings.append(f"{where}: Status begins with none of "
                            + ", ".join(STATUS_WORDS))
        if word_ok is not False and number in bad_status:
            findings.append(f"{where}: its Status is in the set now; remove "
                            "it from the known exceptions")
    for number in sorted(set(excepted) | bad_status):
        if number not in decisions:
            findings.append(f"known exceptions: D-{number} has no file")
    return findings


def check_log(source):
    """Rule 3."""
    log = source / LOG
    if not log.is_file():
        return [f"{LOG}: missing"]
    body, unclosed = fences(log.read_text(encoding="utf-8"))
    findings = []
    if unclosed:
        findings.append(f"{LOG}: unclosed code fence; it hides every entry "
                        "after it from this check and from the split")
    for line in body.splitlines():
        entry = HEADING.match(line)
        if entry:
            findings.append(f"{LOG}: holds the entry D-{entry.group(1)}; move "
                            f"it into {DIRECTORY} with "
                            "tools/decisions/split_decisions.py split")
        elif LOOSE_HEADING.match(line):
            findings.append(f"{LOG}: a malformed decision heading, "
                            f"'{line.strip()}'; an entry begins "
                            "'## D-<number>: <title>' and is its own file")
    return findings


def reserved_numbers(source):
    """The numbers of the table "Reserved numbers" of the log."""
    log = source / LOG
    if not log.is_file():
        return set()
    text = log.read_text(encoding="utf-8")
    section = re.search(r"^## Reserved numbers\n(.*?)(?=^## |\Z)", text,
                        re.M | re.S)
    if not section:
        return set()
    return {int(n) for n in RESERVED_ROW.findall(section.group(1))}


def tracked_files(source):
    """The files of the repository: git's list, or every file without git."""
    result = subprocess.run(["git", "-C", str(source), "ls-files", "-z"],
                            capture_output=True, check=False)
    if result.returncode == 0:
        names = [name for name in result.stdout.decode().split("\0") if name]
    else:
        names = [str(path.relative_to(source)) for path in source.rglob("*")
                 if path.is_file() and ".git" not in path.parts]
    return [name for name in names if not name.startswith(NOT_CITING)]


def citations(source):
    """{number: first file citing it} over the repository's text files."""
    cited = {}
    for name in tracked_files(source):
        path = source / name
        try:
            text = path.read_text(encoding="utf-8")
        except (OSError, UnicodeDecodeError):
            continue  # binary, or gone from the work tree
        for match in CITATION.finditer(text):
            cited.setdefault(int(match.group(1)), name)
    return cited


def check_citations(source, decisions, known):
    """Rule 4, with the reserved numbers and the known citations."""
    findings = []
    reserved = reserved_numbers(source)
    without = {int(n) for n in known["cited_without_entry"]}
    for number, name in sorted(citations(source).items()):
        if number in decisions or number in reserved or number in without:
            continue
        findings.append(f"{name}: cites D-{number}, which has no file and is "
                        "not reserved")
    for number in sorted(reserved & set(decisions)):
        findings.append(f"{LOG}: D-{number} is reserved and has a file; "
                        "take it out of 'Reserved numbers'")
    for number in sorted(without & set(decisions)):
        findings.append(f"known exceptions: D-{number} has a file now; "
                        "remove it from cited_without_entry")
    return findings


def links(decisions):
    """(older, newer) pairs each side states: back[x] holds the y of
    "D-x superseded by D-y"; forward holds (x, y) for "D-y amends D-x"."""
    back = set()
    forward = set()
    for number, text in decisions.items():
        body = outside_fences(text)
        # A decision that names itself in such a clause ("amends D-130 and
        # the part of D-185 above", in D-185) links nothing.
        for match in BACK.finditer(body):
            for other in map(int, CITATION.findall(match.group(1))):
                if other != number:
                    back.add((number, other))
        for match in FORWARD.finditer(body):
            for other in map(int, CITATION.findall(match.group(1))):
                if other != number:
                    forward.add((other, number))
    return back, forward


def check_links(decisions, known):
    """Rule 5, with the known one-way links."""
    findings = []
    back, forward = links(decisions)
    one_way = {tuple(pair) for pair in known["one_way"]}
    for older, newer in sorted(back - forward):
        if (older, newer) not in one_way:
            findings.append(f"{DIRECTORY}/D-{older}.md: superseded or "
                            f"amended by D-{newer}, which does not say it "
                            f"supersedes, amends or revises D-{older}")
    for older, newer in sorted(forward - back):
        if (older, newer) not in one_way:
            findings.append(f"{DIRECTORY}/D-{newer}.md: supersedes, amends "
                            f"or revises D-{older}, which does not say it is "
                            f"superseded or amended by D-{newer}")
    for older, newer in sorted(one_way - (back ^ forward)):
        findings.append(f"known exceptions: D-{older} and D-{newer} are "
                        "linked both ways or not at all now; remove the pair "
                        "from one_way")
    return findings


def check_base(source, base):
    """Rule 6: nothing the base has in the directory deleted or renamed."""
    result = subprocess.run(
        ["git", "-C", str(source), "diff", "--name-status", "--find-renames",
         "--diff-filter=DR", base, "--", str(DIRECTORY)],
        capture_output=True, text=True, check=False)
    if result.returncode != 0:
        raise RuntimeError("cannot compare with the base " + base + ": "
                           + result.stderr.strip())
    findings = []
    for line in result.stdout.splitlines():
        fields = line.split("\t")
        what = "renamed" if fields[0].startswith("R") else "deleted"
        findings.append(f"{fields[1]}: {what} since {base}; a decision file "
                        "is never deleted or renamed")
    return findings


def check(source, base=None, known=None):
    """Every finding of the six rules; rule 6 only with `base`. Raises
    RuntimeError when it cannot run."""
    source = pathlib.Path(source)
    known = load_known() if known is None else known
    decisions, findings = read_decisions(source)
    findings += check_fields(decisions, known)
    findings += check_log(source)
    findings += check_citations(source, decisions, known)
    findings += check_links(decisions, known)
    if base:
        findings += check_base(source, base)
    return findings
