#!/usr/bin/env python3
"""Self-test of the split of the clang-tidy lint across jobs (D-68, D-264),
and of the banned and rt checks, split by the same costs (D-303).

Tests lint_shares.split, verify and the cost file on made-up lists, and the
split of the translation units of the source tree, found as the check target
finds them, under the cost file of the tree.

Usage: shares_test.py --source-dir DIR [--exclude DIR ...]
"""

import argparse
import json
import pathlib
import subprocess
import sys
import tempfile
import unittest

TESTS_DIR = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(TESTS_DIR.parent))

import lint_shares  # noqa: E402
import scada_check  # noqa: E402

VERIFY = TESTS_DIR.parent / "lint_shares.py"

# Set from the command line before the tests run.
BUILD = {}


def names(count):
    return [f"libs/demo/src/unit{index:03}.cpp" for index in range(count)]


# No cost file: every unit costs the same.
EQUAL = {}


class Split(unittest.TestCase):
    def assert_complete(self, units, shares, split_from):
        parts = lint_shares.split(units, shares, split_from, EQUAL)
        self.assertEqual(len(parts), shares)
        joined = [unit for part in parts for unit in part]
        # Every unit once: no unit lost, none twice.
        self.assertEqual(sorted(joined), sorted(units))
        self.assertEqual(len(joined), len(set(joined)))
        for part in parts:
            self.assertEqual(list(part), sorted(part))
        return parts

    def test_complete_for_many_sizes(self):
        for count in range(0, 60):
            for shares in range(1, 9):
                for split_from in (1, 2, 5, 40):
                    with self.subTest(count=count, shares=shares,
                                      split_from=split_from):
                        self.assert_complete(names(count), shares,
                                             split_from)

    def test_not_a_multiple_of_the_shares(self):
        parts = self.assert_complete(names(10), 4, 1)
        self.assertEqual([len(part) for part in parts], [3, 3, 2, 2])

    def test_fewer_units_than_shares(self):
        parts = self.assert_complete(names(2), 4, 1)
        self.assertEqual([len(part) for part in parts], [1, 1, 0, 0])

    def test_no_units(self):
        self.assertEqual(lint_shares.split([], 4, 1, EQUAL),
                         ((), (), (), ()))

    def test_small_set_is_not_split(self):
        parts = self.assert_complete(names(39), 4, 40)
        self.assertEqual([len(part) for part in parts], [39, 0, 0, 0])
        parts = self.assert_complete(names(40), 4, 40)
        self.assertEqual([len(part) for part in parts], [10, 10, 10, 10])

    def test_deterministic_whatever_the_order(self):
        units = names(45)
        costs = {unit: float(index % 7) for index, unit in enumerate(units)}
        expected = lint_shares.split(units, 4, costs=costs)
        self.assertEqual(lint_shares.split(list(reversed(units)), 4,
                                           costs=costs), expected)
        self.assertEqual(lint_shares.split(units[7:] + units[:7], 4,
                                           costs=costs), expected)

    def test_equal_costs_deal_the_units_in_turn(self):
        parts = lint_shares.split(names(165), 4, costs=EQUAL)
        self.assertEqual([len(part) for part in parts], [42, 41, 41, 41])
        self.assertEqual(parts[0][:2], (names(165)[0], names(165)[4]))

    def test_costs_balance_the_shares(self):
        # Every 4th unit is heavy: the old round-robin put them all in
        # share 1, which then cost about four times the others.
        units = names(80)
        costs = {unit: (20.0 if index % 4 == 0 else 1.0)
                 for index, unit in enumerate(units)}
        parts = lint_shares.split(units, 4, costs=costs)
        loads = [lint_shares.predicted(part, costs) for part in parts]
        self.assertEqual(sorted(joined for part in parts for joined in part),
                         sorted(units))
        self.assertLessEqual(max(loads) - min(loads), max(costs.values()))
        self.assertEqual(loads, [115.0, 115.0, 115.0, 115.0])

    def test_a_unit_without_a_cost_costs_the_median(self):
        costs = {"a.cpp": 1.0, "b.cpp": 3.0, "c.cpp": 10.0}
        self.assertEqual(lint_shares.predicted(["new.cpp"], costs), 3.0)
        self.assertEqual(lint_shares.predicted(["a.cpp", "new.cpp"], costs),
                         4.0)
        self.assertEqual(lint_shares.predicted(["new.cpp"], EQUAL), 1.0)

    def test_cost_file(self):
        with tempfile.TemporaryDirectory() as directory:
            path = pathlib.Path(directory) / "costs.json"
            self.assertEqual(lint_shares.read_costs(path), {})
            path.write_text(json.dumps({"format": 1,
                                        "units": {"a.cpp": 2.5}}),
                            encoding="utf-8")
            self.assertEqual(lint_shares.read_costs(path), {"a.cpp": 2.5})
            for bad in ({"format": 2, "units": {}}, {"format": 1},
                        {"format": 1, "units": {"a.cpp": -1}},
                        {"format": 1, "units": {"a.cpp": "x"}}):
                with self.subTest(bad=bad):
                    path.write_text(json.dumps(bad), encoding="utf-8")
                    with self.assertRaises(lint_shares.ShareError):
                        lint_shares.read_costs(path)
            path.write_text("not json", encoding="utf-8")
            with self.assertRaises(lint_shares.ShareError):
                lint_shares.read_costs(path)

    def test_duplicate_unit_is_an_error(self):
        with self.assertRaises(lint_shares.ShareError):
            lint_shares.split(names(3) + names(1), 2, 1, EQUAL)

    def test_parse_share(self):
        self.assertEqual(lint_shares.parse_share("2/4"), (2, 4))
        self.assertEqual(lint_shares.parse_share("1/1"), (1, 1))
        for text in ("0/4", "5/4", "4", "a/4", "1/0", "-1/4", "1/2/3", ""):
            with self.subTest(text=text), \
                    self.assertRaises(lint_shares.ShareError):
                lint_shares.parse_share(text)


class BuildUnits(unittest.TestCase):
    """The split of the translation units of the build."""

    @classmethod
    def setUpClass(cls):
        source_dir = BUILD["source_dir"]
        excluded = [(source_dir / tree).resolve()
                    for tree in BUILD["exclude"]]
        files = scada_check.discover_sources(source_dir, excluded)
        cls.units = [
            path.relative_to(source_dir).as_posix() for path in files
            if path.name.endswith(scada_check.UNIT_SUFFIXES)]

    # Whether each unit is part of the build is the check's own test: it
    # refuses a unit without a compile command (scada_check.select_files).
    # Not every preset builds every unit, so this test does not ask.
    def test_the_build_has_units(self):
        self.assertGreater(len(self.units), 0)

    def test_split_of_the_build_is_complete(self):
        count = len(self.units)
        for shares in range(1, 13):
            # The threshold of the pipeline, every unit split, and a
            # threshold above the number of units.
            for split_from in (lint_shares.SPLIT_FROM, 1, count + 1):
                with self.subTest(shares=shares, split_from=split_from):
                    parts = lint_shares.split(self.units, shares, split_from)
                    joined = [unit for part in parts for unit in part]
                    self.assertEqual(sorted(joined), sorted(self.units))
                    self.assertEqual(len(joined), len(set(joined)))
                    self.assertEqual(
                        lint_shares.split(list(reversed(self.units)),
                                          shares, split_from), parts)

    def test_the_cost_file_is_valid(self):
        costs = lint_shares.read_costs()
        self.assertGreater(len(costs), 0, "no tools/check/tidy_costs.json")

    def test_shares_of_the_build_differ_by_one_unit_at_most_in_cost(self):
        # Longest first, each to the least: the predicted costs of two
        # shares differ by no more than the costliest unit.
        if len(self.units) < lint_shares.SPLIT_FROM:
            self.skipTest("the build has fewer units than SPLIT_FROM")
        costs = lint_shares.read_costs()
        cost = lint_shares.cost_of(costs)
        loads = [lint_shares.predicted(part, costs)
                 for part in lint_shares.split(self.units, 4, costs=costs)]
        self.assertLessEqual(max(loads) - min(loads),
                             max(cost(unit) for unit in self.units))


def records_of(units, shares, split_from=1, mode="everything",
               took=1.0, check="tidy", ran=None):
    parts = lint_shares.split(units, shares, split_from, EQUAL)
    if ran is None:
        ran = ("banned", "rt") if check == "banned-rt" else ("tidy",)
    return [lint_shares.make_record(
                number, shares, split_from, mode, "no base revision given",
                units, parts[number - 1], clean=True,
                seconds={unit: took for unit in parts[number - 1]},
                predicted_seconds=lint_shares.predicted(parts[number - 1],
                                                        EQUAL),
                check=check, ran=ran)
            for number in range(1, shares + 1)]


class Verify(unittest.TestCase):
    def assert_fails(self, records, text):
        with self.assertRaises(lint_shares.ShareError) as caught:
            lint_shares.verify(records, EQUAL)
        self.assertIn(text, str(caught.exception))

    def test_complete_records_pass_and_give_the_totals(self):
        lines = lint_shares.verify(records_of(names(10), 4), EQUAL)
        self.assertIn("10 translation units in 4 shares: 3 + 3 + 2 + 2 = "
                      "10, each linted exactly once", lines[1])
        self.assertIn("share 1: 3 units, 3 s of clang-tidy, predicted 3 s, "
                      "1.00 of predicted", lines[2])
        self.assertFalse(any("stale" in line for line in lines))

    def test_a_share_far_from_its_prediction_says_the_costs_are_stale(self):
        records = records_of(names(40), 4)
        records[2]["seconds"] = {unit: 2.0 for unit in records[2]["linted"]}
        lines = lint_shares.verify(records, EQUAL)
        self.assertTrue(any("the cost file is stale: share(s) 3" in line
                            for line in lines), lines)

    def test_a_uniformly_slower_runner_is_not_stale(self):
        lines = lint_shares.verify(records_of(names(40), 4, took=3.0), EQUAL)
        self.assertFalse(any("stale" in line for line in lines), lines)

    def test_small_set_in_share_one(self):
        lines = lint_shares.verify(records_of(names(3), 4, split_from=40,
                                              mode="changed files"), EQUAL)
        self.assertIn("3 + 0 + 0 + 0 = 3", lines[1])

    def test_no_records(self):
        self.assert_fails([], "no record")

    def test_missing_share(self):
        self.assert_fails(records_of(names(10), 4)[:3],
                          "expected the records of shares 1 to 4")

    def test_share_twice(self):
        records = records_of(names(10), 4)
        self.assert_fails(records + [records[0]],
                          "expected the records of shares 1 to 4")

    def test_share_with_findings(self):
        records = records_of(names(10), 4)
        records[3]["clean"] = False
        self.assert_fails(records, "share 4 of 4 has findings")

    def test_share_that_linted_less(self):
        records = records_of(names(10), 4)
        records[3]["linted"] = records[3]["linted"][:-1]
        self.assert_fails(records, "share 4 of 4 did not lint its part")

    def test_shares_that_disagree_on_the_selection(self):
        records = records_of(names(10), 4)
        records[1]["selected"] = names(9)
        self.assert_fails(records, "the records differ in 'selected'")

    def test_shares_that_disagree_on_the_number(self):
        records = records_of(names(10), 4)
        records[1]["shares"] = 3
        self.assert_fails(records, "the records differ in 'shares'")

    def test_unknown_format(self):
        records = records_of(names(10), 2)
        records[0]["format"] = 99
        self.assert_fails(records, "format")

    def test_command_line(self):
        with tempfile.TemporaryDirectory() as directory:
            paths = []
            for record in records_of(names(10), 4):
                path = pathlib.Path(directory) / f"{record['share']}.json"
                path.write_text(json.dumps(record), encoding="utf-8")
                paths.append(str(path))
            result = subprocess.run(
                [sys.executable, str(VERIFY), "verify"] + paths,
                capture_output=True, text=True, check=False)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("3 + 3 + 2 + 2 = 10", result.stdout)
            result = subprocess.run(
                [sys.executable, str(VERIFY), "verify"] + paths[:-1],
                capture_output=True, text=True, check=False)
            self.assertEqual(result.returncode, 1)
            self.assertIn("the shares are not complete", result.stderr)
            result = subprocess.run(
                [sys.executable, str(VERIFY), "verify"],
                capture_output=True, text=True, check=False)
            self.assertEqual(result.returncode, 1)

    def test_costs_from_the_records_of_a_full_lint(self):
        with tempfile.TemporaryDirectory() as directory:
            paths = []
            for record in records_of(names(10), 2, took=2.5):
                path = pathlib.Path(directory) / f"{record['share']}.json"
                path.write_text(json.dumps(record), encoding="utf-8")
                paths.append(str(path))
            costs = pathlib.Path(directory) / "costs.json"
            # A unit the full lint no longer selects is left out.
            costs.write_text(json.dumps({"format": 1, "units": {
                "gone.cpp": 9.0, names(10)[0]: 1.0}}), encoding="utf-8")
            result = subprocess.run(
                [sys.executable, str(VERIFY), "costs", str(costs)] + paths,
                capture_output=True, text=True, check=False)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(lint_shares.read_costs(costs),
                             {unit: 2.5 for unit in names(10)})


class VerifyBannedRt(unittest.TestCase):
    """The records of the banned and rt shares (D-303)."""

    def assert_fails(self, records, text, check="banned-rt"):
        with self.assertRaises(lint_shares.ShareError) as caught:
            lint_shares.verify(records, EQUAL, check)
        self.assertIn(text, str(caught.exception))

    def test_complete_records_pass_and_give_the_totals(self):
        records = records_of(names(10), 2, check="banned-rt")
        lines = lint_shares.verify(records, EQUAL, "banned-rt")
        self.assertIn("check: banned, rt: 10 translation units in 2 shares: "
                      "5 + 5 = 10, each linted exactly once", lines[1])
        self.assertIn("check: banned, rt: share 1: 5 units, 5 s of "
                      "clang-query, weighted at 5 s of clang-tidy", lines[2])

    def test_an_uneven_share_is_not_called_stale(self):
        # The costs are the lint's, borrowed: no stale line for them.
        records = records_of(names(40), 4, check="banned-rt")
        records[2]["seconds"] = {unit: 9.0 for unit in records[2]["linted"]}
        lines = lint_shares.verify(records, EQUAL, "banned-rt")
        self.assertFalse(any("stale" in line for line in lines), lines)

    def test_records_of_the_lint_are_not_the_banned_and_rt_shares(self):
        self.assert_fails(records_of(names(10), 2),
                          "a record is of the check 'tidy', not 'banned-rt'")

    def test_records_of_banned_and_rt_are_not_the_lint(self):
        self.assert_fails(records_of(names(10), 2, check="banned-rt"),
                          "a record is of the check 'banned-rt', not 'tidy'",
                          check="tidy")

    def test_shares_that_ran_only_one_check_fail(self):
        self.assert_fails(records_of(names(10), 2, check="banned-rt",
                                     ran=("banned",)),
                          "did not run both checks")

    def test_shares_that_ran_different_checks_fail(self):
        records = records_of(names(10), 2, check="banned-rt")
        records[1]["ran"] = ["rt"]
        self.assert_fails(records, "the records differ in 'ran'")

    def test_a_missing_share_fails(self):
        self.assert_fails(records_of(names(10), 2, check="banned-rt")[:1],
                          "expected the records of shares 1 to 2")

    def test_a_share_with_findings_fails(self):
        records = records_of(names(10), 2, check="banned-rt")
        records[0]["clean"] = False
        self.assert_fails(records, "share 1 of 2 has findings")

    def test_the_costs_are_not_written_from_clang_query_seconds(self):
        with tempfile.TemporaryDirectory() as directory:
            costs = pathlib.Path(directory) / "costs.json"
            costs.write_text(json.dumps({"format": 1, "units": {}}),
                             encoding="utf-8")
            with self.assertRaises(lint_shares.ShareError):
                lint_shares.write_costs(
                    costs, records_of(names(10), 2, check="banned-rt"))

    def test_command_line(self):
        with tempfile.TemporaryDirectory() as directory:
            paths = []
            for record in records_of(names(10), 2, check="banned-rt"):
                path = pathlib.Path(directory) / f"{record['share']}.json"
                path.write_text(json.dumps(record), encoding="utf-8")
                paths.append(str(path))
            result = subprocess.run(
                [sys.executable, str(VERIFY), "verify", "--check",
                 "banned-rt"] + paths,
                capture_output=True, text=True, check=False)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("check: banned, rt: 10 translation units",
                          result.stdout)
            # Without --check the records are taken for the lint's.
            result = subprocess.run(
                [sys.executable, str(VERIFY), "verify"] + paths,
                capture_output=True, text=True, check=False)
            self.assertEqual(result.returncode, 1)
            self.assertIn("check: tidy: the shares are not complete",
                          result.stderr)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-dir", type=pathlib.Path, required=True)
    parser.add_argument("--exclude", action="append", default=[])
    options, remaining = parser.parse_known_args()
    BUILD.update(source_dir=options.source_dir.resolve(),
                 exclude=options.exclude)
    unittest.main(argv=sys.argv[:1] + remaining, verbosity=2)


if __name__ == "__main__":
    main()
