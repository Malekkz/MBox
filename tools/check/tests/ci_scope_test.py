#!/usr/bin/env python3
"""Self-test of the pipeline's scope (#581, D-368): `ci_scope.decide`.

Usage: ci_scope_test.py
"""

import pathlib
import sys
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent))

import ci_scope  # noqa: E402


def decide(paths, event="pull_request", labels=(), requested="full",
           draft=False):
    return ci_scope.decide(event, list(labels), requested, paths, draft)[0]


class Scope(unittest.TestCase):
    def test_only_docs_is_docs(self):
        self.assertEqual(decide(["docs/decisions/D-1.md", "docs/a.md"]), "docs")

    def test_one_path_outside_docs_is_full(self):
        self.assertEqual(decide(["docs/a.md", "README.md"]), "full")

    def test_a_readme_under_a_library_is_full(self):
        self.assertEqual(decide(["libs/scada-tag/README.md"]), "full")

    def test_a_name_that_only_starts_with_docs_is_full(self):
        self.assertEqual(decide(["docs.md"]), "full")
        self.assertEqual(decide(["docsx/a.md"]), "full")

    def test_no_path_is_full(self):
        self.assertEqual(decide([]), "full")

    def test_an_unreadable_diff_is_full(self):
        self.assertEqual(decide(None), "full")

    def test_the_full_label_forces_full(self):
        self.assertEqual(decide(["docs/a.md"], labels=["ci: full"]), "full")

    def test_another_label_does_not(self):
        self.assertEqual(decide(["docs/a.md"], labels=["docs"]), "docs")

    def test_a_push_is_full(self):
        self.assertEqual(decide(["docs/a.md"], event="push"), "full")

    def test_a_change_to_the_rule_itself_is_full(self):
        self.assertEqual(decide(["tools/check/ci_scope.py"]), "full")
        self.assertEqual(decide(["docs/a.md", "tools/check/ci_scope.py"],
                                event="workflow_dispatch", requested="auto"),
                         "full")

    def test_a_dispatch_is_full_unless_it_asks_for_auto(self):
        self.assertEqual(decide(["docs/a.md"], event="workflow_dispatch"),
                         "full")
        self.assertEqual(decide(["docs/a.md"], event="workflow_dispatch",
                                requested="auto"), "docs")

    def test_a_draft_is_the_check_only(self):
        self.assertEqual(decide(["libs/a.cpp"], draft=True), "check")

    def test_a_draft_of_docs_only_is_docs(self):
        self.assertEqual(decide(["docs/a.md"], draft=True), "docs")

    def test_a_draft_with_the_full_label_is_full(self):
        self.assertEqual(decide(["libs/a.cpp"], draft=True,
                                labels=["ci: full"]), "full")


if __name__ == "__main__":
    unittest.main()
