#!/usr/bin/env python3
"""The split of the clang-tidy lint across parallel jobs (decision D-68).

The pipeline runs the `tidy` check as N jobs, the shares. Each share works
out the same selection of translation units (lint_selection.py) and lints
its part of it (`scada_check.py --tidy-share K/N`):

- the units are split by their measured cost, the seconds clang-tidy took
  on each, read from COSTS_FILE (decision D-264): longest first, each unit
  to the share with the least cost so far, ties to the lower share, the
  units of a cost in the order of their path relative to the source
  directory. A unit not in the file costs the median of the file;
- a selection of fewer than SPLIT_FROM units is not split: share 1 takes all
  of it and the other shares lint nothing.

Each share writes a record of what it linted (`--tidy-record`), with the
seconds of each unit and the cost the file predicted for the share. The job
`check` runs `lint_shares.py verify` on all records: it passes only if
every share 1 to N wrote a clean record, all records hold the same
selection, and together they lint every selected unit exactly once. It
prints each share's measured seconds against the predicted ones, and says
when the file has gone stale.

`lint_shares.py costs FILE RECORDS...` writes FILE from the seconds of the
records, for example those of a full lint in the pipeline.

The banned and SCADA_RT checks are split the same way (decision D-303):
`scada_check.py --query-share K/N` runs them on share K of N of every unit,
weighted by the same costs, as their time is mostly the parse that
clang-tidy also pays. Their records name the check `banned-rt`, and
`verify --check banned-rt` checks them as `verify` checks the lint's.

Exit status of `verify` and `costs`: 0 done, 1 not.
"""

import argparse
import json
import pathlib
import statistics
import sys

# A selection of fewer units is linted by one share. 40 units take about as
# long as one share of a full lint (D-68).
SPLIT_FROM = 40

RECORD_FORMAT = 2

# What a record's shares ran: the name in the record, the name printed and
# the tool whose seconds the record holds. A record without the key is the
# lint's.
CHECKS = {
    "tidy": ("tidy", "clang-tidy"),
    "banned-rt": ("banned, rt", "clang-query"),
}

# The measured cost of each unit, in seconds (D-264).
COSTS_FILE = pathlib.Path(__file__).resolve().parent / "tidy_costs.json"
COSTS_FORMAT = 1

# A share whose measured seconds per predicted second differ from the whole
# lint's by more than this fraction says that the cost file may be stale. The
# runners themselves differ in speed by up to 1.65 times (D-264), so one such
# line is not enough: refresh only when it repeats over two or three full
# lints.
STALE_FRACTION = 0.5


class ShareError(Exception):
    """A share specification or a record is not valid."""


def parse_share(text):
    """Parses "K/N" into (K, N), 1 <= K <= N."""
    parts = text.split("/")
    if len(parts) != 2 or not all(part.isdigit() for part in parts):
        raise ShareError(f"'{text}' is not a share; expected K/N, for "
                         "example 2/4")
    share, shares = int(parts[0]), int(parts[1])
    if not 1 <= share <= shares:
        raise ShareError(f"share '{text}': K must be from 1 to N")
    return share, shares


def read_costs(path=COSTS_FILE):
    """The cost file at `path` as a dict of unit to seconds; empty if there
    is no file. Raises ShareError on a file that is not valid."""
    try:
        with open(path, encoding="utf-8") as stream:
            data = json.load(stream)
    except FileNotFoundError:
        return {}
    except (OSError, ValueError) as error:
        raise ShareError(f"cannot read the costs '{path}': {error}") \
            from error
    if not isinstance(data, dict) or data.get("format") != COSTS_FORMAT or \
            not isinstance(data.get("units"), dict):
        raise ShareError(f"the costs '{path}' are not of format "
                         f"{COSTS_FORMAT}")
    costs = {}
    for unit, seconds in data["units"].items():
        if not isinstance(seconds, (int, float)) or seconds < 0:
            raise ShareError(f"the costs '{path}' give '{unit}' no "
                             "valid cost")
        costs[unit] = float(seconds)
    return costs


def cost_of(costs):
    """The cost of a unit under `costs`: its own, or the median of all."""
    default = statistics.median(costs.values()) if costs else 1.0
    return lambda unit: costs.get(unit, default)


def split(units, shares, split_from=SPLIT_FROM, costs=None):
    """Splits `units` (relative path strings) into `shares` sorted tuples,
    balanced by `costs` (unit to seconds; COSTS_FILE when None).

    Every unit is in exactly one tuple, whatever the order of `units`. A
    list shorter than `split_from` is all in the first tuple."""
    if shares < 1:
        raise ShareError("the number of shares must be at least 1")
    ordered = sorted(units)
    if len(set(ordered)) != len(ordered):
        raise ShareError("the list of units holds a unit twice")
    if len(ordered) < split_from:
        return (tuple(ordered),) + ((),) * (shares - 1)
    cost = cost_of(read_costs() if costs is None else costs)
    loads = [0.0] * shares
    parts = [[] for _ in range(shares)]
    for unit in sorted(ordered, key=lambda name: (-cost(name), name)):
        least = min(range(shares), key=lambda index: (loads[index], index))
        loads[least] += cost(unit)
        parts[least].append(unit)
    return tuple(tuple(sorted(part)) for part in parts)


def predicted(units, costs=None):
    """The seconds `units` cost together under `costs` (COSTS_FILE when
    None)."""
    cost = cost_of(read_costs() if costs is None else costs)
    return sum(cost(unit) for unit in units)


def make_record(share, shares, split_from, mode, reason, selected, linted,
                clean, seconds=None, predicted_seconds=0.0, check="tidy",
                ran=("tidy",)):
    """The record of one share. `check` names the split (CHECKS), `ran` the
    checks the share ran (for banned-rt, banned and rt both)."""
    if check not in CHECKS:
        raise ShareError(f"unknown check '{check}'")
    return {
        "format": RECORD_FORMAT,
        "check": check,
        "ran": sorted(ran),
        "share": share,
        "shares": shares,
        "split_from": split_from,
        "mode": mode,
        "reason": reason,
        "selected": sorted(selected),
        "linted": list(linted),
        "clean": clean,
        "seconds": {unit: round(time, 2)
                    for unit, time in (seconds or {}).items()},
        "predicted_seconds": round(predicted_seconds, 2),
    }


def check_of(record):
    return record.get("check", "tidy")


def verify(records, costs=None, check="tidy"):
    """Checks that `records` are the clean records of one complete split of
    `check` under `costs` (COSTS_FILE when None).

    Returns the lines of the summary; raises ShareError on any gap."""
    if check not in CHECKS:
        raise ShareError(f"unknown check '{check}'")
    label, _ = CHECKS[check]
    if not records:
        raise ShareError(f"no record of any share of {label}")
    first = records[0]
    for record in records:
        if not isinstance(record, dict) or \
                record.get("format") != RECORD_FORMAT:
            raise ShareError("a record is not of format "
                             f"{RECORD_FORMAT}")
        if check_of(record) != check:
            raise ShareError(f"a record is of the check "
                             f"'{check_of(record)}', not '{check}'")
    shares = first["shares"]
    for key in ("shares", "split_from", "mode", "selected", "ran"):
        if any(record.get(key) != first.get(key) for record in records):
            raise ShareError(f"the records differ in '{key}'")
    # A split of banned and rt must run both: one alone would leave the
    # other unchecked while the aggregate passed.
    if check == "banned-rt" and first.get("ran") != ["banned", "rt"]:
        raise ShareError("the banned and rt shares did not run both checks: "
                         f"{first.get('ran')}")
    numbers = sorted(record["share"] for record in records)
    if numbers != list(range(1, shares + 1)):
        raise ShareError(f"expected the records of shares 1 to {shares}, "
                         f"found {numbers}")
    selected = first["selected"]
    expected = split(selected, shares, first["split_from"], costs)
    linted = []
    for record in sorted(records, key=lambda item: item["share"]):
        number = record["share"]
        if not record.get("clean"):
            raise ShareError(f"share {number} of {shares} has findings or "
                             "did not finish")
        if tuple(record["linted"]) != expected[number - 1]:
            raise ShareError(f"share {number} of {shares} did not lint its "
                             "part of the selection")
        linted += record["linted"]
    if sorted(linted) != sorted(selected) or len(set(linted)) != len(linted):
        raise ShareError("the shares do not lint every selected unit "
                         "exactly once")
    ordered = sorted(records, key=lambda item: item["share"])
    counts = " + ".join(str(len(record["linted"])) for record in ordered)
    return [
        f"check: {label}: {first['mode']} ({first['reason']})",
        f"check: {label}: {len(selected)} translation units in {shares} "
        f"shares: {counts} = {len(linted)}, each linted exactly once, no "
        "findings",
    ] + timing_lines(ordered, check)


def timing_lines(records, check="tidy"):
    """Each share's measured seconds against the predicted ones, and for the
    lint a line when the cost file has gone stale (D-264). The banned and
    rt shares only borrow the lint's costs, so they print their seconds and
    the predicted clang-tidy seconds of their units, and no stale line."""
    label, tool = CHECKS[check]
    measured = [sum(record.get("seconds", {}).values()) for record in records]
    expected = [record.get("predicted_seconds", 0.0) for record in records]
    lines = []
    for record, took, forecast in zip(records, measured, expected):
        if check != "tidy":
            lines.append(f"check: {label}: share {record['share']}: "
                         f"{len(record['linted'])} units, {took:.0f} s of "
                         f"{tool}, weighted at {forecast:.0f} s of "
                         "clang-tidy")
            continue
        ratio = f", {took / forecast:.2f} of predicted" if forecast else ""
        lines.append(f"check: tidy: share {record['share']}: "
                     f"{len(record['linted'])} units, {took:.0f} s of "
                     f"clang-tidy, predicted {forecast:.0f} s{ratio}")
    if check != "tidy" or sum(expected) <= 0 or sum(measured) <= 0 or \
            len(records) < 2:
        return lines
    overall = sum(measured) / sum(expected)
    stale = [record["share"] for record, took, forecast in
             zip(records, measured, expected)
             if forecast and abs(took / forecast / overall - 1) >
             STALE_FRACTION]
    if stale:
        lines.append(
            "check: tidy: the cost file is stale: share(s) "
            + ", ".join(str(number) for number in stale)
            + f" differ from the whole lint's {overall:.2f} measured per "
            f"predicted second by more than {STALE_FRACTION:.0%}; refresh "
            "tools/check/tidy_costs.json with `lint_shares.py costs` "
            "(D-264)")
    return lines


def write_costs(path, records):
    """Writes the cost file `path` from the seconds of `records`. Units the
    records do not time keep their cost from the file at `path`; after a
    lint of everything, units no longer selected are left out."""
    if any(check_of(record) != "tidy" for record in records):
        raise ShareError("only the records of the lint hold clang-tidy "
                         "seconds")
    costs = read_costs(path)
    for record in records:
        costs.update(record.get("seconds", {}))
    if records and all(record.get("mode") == "everything"
                       for record in records):
        selected = set(records[0].get("selected", []))
        costs = {unit: time for unit, time in costs.items()
                 if unit in selected}
    data = {"format": COSTS_FORMAT,
            "units": {unit: round(costs[unit], 2) for unit in sorted(costs)}}
    try:
        with open(path, "w", encoding="utf-8") as stream:
            json.dump(data, stream, indent=1)
            stream.write("\n")
    except OSError as error:
        raise ShareError(f"cannot write the costs '{path}': {error}") \
            from error
    return [f"check: tidy: {len(data['units'])} unit costs written to "
            f"{path}"]


def read_records(paths):
    records = []
    for path in paths:
        try:
            with open(path, encoding="utf-8") as stream:
                records.append(json.load(stream))
        except (OSError, ValueError) as error:
            raise ShareError(f"cannot read the record '{path}': {error}") \
                from error
    return records


def main(arguments):
    parser = argparse.ArgumentParser(
        description="Checks the records of the shares of the clang-tidy "
        "lint, or of the banned and rt checks. Exit status: 0 complete and "
        "clean, 1 not.")
    subcommands = parser.add_subparsers(dest="command", required=True)
    verify_parser = subcommands.add_parser(
        "verify", help="check that the records cover the selection exactly "
        "once, without findings")
    verify_parser.add_argument("--check", choices=sorted(CHECKS),
                               default="tidy", help="the check whose shares "
                               "the records are of (default: tidy)")
    verify_parser.add_argument("records", nargs="*", type=pathlib.Path,
                               help="the record files of all shares")
    costs_parser = subcommands.add_parser(
        "costs", help="write the cost file from the seconds of records, "
        "for example those of a full lint (D-264)")
    costs_parser.add_argument("output", type=pathlib.Path,
                              help="the cost file to write, normally "
                              "tools/check/tidy_costs.json")
    costs_parser.add_argument("records", nargs="+", type=pathlib.Path,
                              help="the record files to take seconds from")
    options = parser.parse_args(arguments)
    try:
        records = read_records(options.records)
        lines = (verify(records, check=options.check)
                 if options.command == "verify"
                 else write_costs(options.output, records))
        for line in lines:
            print(line)
    except (ShareError, KeyError, TypeError) as error:
        what = ("the shares are not complete" if options.command == "verify"
                else "the costs were not written")
        label = CHECKS[getattr(options, "check", "tidy")][0]
        print(f"check: {label}: {what}: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
