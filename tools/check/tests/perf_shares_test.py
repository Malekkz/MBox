#!/usr/bin/env python3
"""Self-test of the perf tests' shares (D-270): `perf_shares.faults` on
made-up test lists, each way of breaking the rule failing closed.

Usage: perf_shares_test.py
"""

import pathlib
import sys
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent))

import perf_shares  # noqa: E402


def perf(name, *shares):
    return (name, ["perf"] + [f"perf-share-{share}" for share in shares])


class Faults(unittest.TestCase):
    def test_each_perf_test_in_one_share_of_two_is_sound(self):
        tests = [perf("a", 1), perf("b", 2), perf("c", 2), ("u", ["unit"])]
        self.assertEqual(perf_shares.faults(tests, 2), [])

    def test_a_perf_test_without_a_share_fails(self):
        found = perf_shares.faults([perf("a", 1), perf("b", 2), perf("c")], 2)
        self.assertEqual(found, ["c: 0 share labels, not exactly one"])

    def test_a_perf_test_in_two_shares_fails(self):
        found = perf_shares.faults([perf("a", 1, 2), perf("b", 2)], 2)
        self.assertEqual(found, ["a: 2 share labels, not exactly one"])

    def test_a_share_outside_the_count_fails(self):
        found = perf_shares.faults([perf("a", 1), perf("b", 2), perf("c", 3)],
                                   2)
        self.assertEqual(found, ["c: share 3 is not 1 to 2"])

    def test_a_share_without_a_test_fails(self):
        found = perf_shares.faults([perf("a", 1), perf("b", 1)], 2)
        self.assertEqual(found, ["share 2 selects no test"])

    def test_a_malformed_share_label_fails(self):
        tests = [("a", ["perf", "perf-share-x"]), perf("b", 1), perf("c", 2)]
        self.assertEqual(perf_shares.faults(tests, 2),
                         ["a: share label perf-share-x is not 1 to 2"])

    def test_a_share_label_on_a_test_that_is_not_perf_fails(self):
        tests = [perf("a", 1), perf("b", 2), ("u", ["unit", "perf-share-1"])]
        self.assertEqual(perf_shares.faults(tests, 2),
                         ["u: a share label on a test that is not perf"])

    def test_no_perf_test_at_all_fails_every_share(self):
        self.assertEqual(perf_shares.faults([("u", ["unit"])], 2),
                         ["share 1 selects no test", "share 2 selects no test"])


class Listing(unittest.TestCase):
    def test_lists_perf_tests_sorted_with_their_share(self):
        tests = [perf("b", 2), ("u", ["unit"]), perf("a", 1)]
        self.assertEqual(perf_shares.perf_tests(tests), [("a", 1), ("b", 2)])


if __name__ == "__main__":
    unittest.main()
