#!/usr/bin/env python3
"""Self-test of the fuzz build's check (D-280): `fuzz_targets.faults` on
made-up test lists, each way of missing an executable failing closed.

Usage: fuzz_targets_test.py
"""

import pathlib
import sys
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent))

import fuzz_targets  # noqa: E402

BUILT = {"/b/a_fuzz", "/b/b_fuzz"}


def built(path):
    return path in BUILT


def fuzz(name, *required):
    return (name, ["fuzz"], list(required))


class Faults(unittest.TestCase):
    def test_every_fuzz_executable_built_is_sound(self):
        tests = [fuzz("a_fuzz", "/b/a_fuzz"), fuzz("b_fuzz", "/b/b_fuzz"),
                 ("u", ["unit"], [])]
        self.assertEqual(fuzz_targets.faults(tests, built), [])

    def test_a_fuzz_executable_not_built_fails(self):
        tests = [fuzz("a_fuzz", "/b/a_fuzz"), fuzz("c_fuzz", "/b/c_fuzz")]
        self.assertEqual(fuzz_targets.faults(tests, built), [
            "c_fuzz: /b/c_fuzz was not built; "
            "is it a dependency of scada-fuzz-targets?"])

    def test_a_fuzz_test_without_its_executable_named_fails(self):
        tests = [fuzz("a_fuzz", "/b/a_fuzz"), fuzz("c_fuzz")]
        self.assertEqual(fuzz_targets.faults(tests, built), [
            "c_fuzz: 0 files in REQUIRED_FILES, not exactly its executable"])

    def test_a_fuzz_test_naming_two_files_fails(self):
        tests = [fuzz("a_fuzz", "/b/a_fuzz", "/b/b_fuzz")]
        self.assertEqual(fuzz_targets.faults(tests, built), [
            "a_fuzz: 2 files in REQUIRED_FILES, not exactly its executable"])

    def test_no_fuzz_test_at_all_fails(self):
        self.assertEqual(fuzz_targets.faults([("u", ["unit"], [])], built),
                         ["no test is labelled fuzz"])

    def test_tests_of_other_labels_are_not_checked(self):
        tests = [fuzz("a_fuzz", "/b/a_fuzz"),
                 ("a_fuzz-corpus", ["unit"], ["/b/missing"])]
        self.assertEqual(fuzz_targets.faults(tests, built), [])


if __name__ == "__main__":
    unittest.main()
