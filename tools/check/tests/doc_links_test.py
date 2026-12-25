#!/usr/bin/env python3
"""Self-test of the documentation's link check (#581, D-368): each way a
relative link can break fails, and what is not a link is not checked.

Usage: doc_links_test.py
"""

import pathlib
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent))

import doc_links  # noqa: E402


class Links(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = pathlib.Path(self.temp.name)
        (self.root / "docs" / "sub").mkdir(parents=True)
        (self.root / "docs" / "sub" / "target.md").write_text(
            "# Target\n\n## A `code` heading, with punctuation!\n\n"
            "## Twice\n\n## Twice\n", encoding="utf-8")

    def tearDown(self):
        self.temp.cleanup()

    def check(self, text, name="docs/page.md"):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
        return doc_links.faults(self.root, [path])

    def test_a_good_link_and_anchor_pass(self):
        found, checked = self.check(
            "[a](sub/target.md) [b](sub/target.md#target) "
            "[c](sub/target.md#a-code-heading-with-punctuation) "
            "[d](sub/target.md#twice-1)\n")
        self.assertEqual(found, [])
        self.assertEqual(checked, 4)

    def test_a_missing_file_fails(self):
        found, _ = self.check("[a](sub/missing.md)\n")
        self.assertEqual(found, ["docs/page.md:1: sub/missing.md: no such file"])

    def test_a_missing_anchor_fails(self):
        found, _ = self.check("\n[a](sub/target.md#nowhere)\n")
        self.assertEqual(found, ["docs/page.md:2: sub/target.md#nowhere: "
                                 "no heading #nowhere"])

    def test_a_third_equal_heading_does_not_exist(self):
        found, _ = self.check("[a](sub/target.md#twice-2)\n")
        self.assertEqual(len(found), 1)

    def test_an_anchor_of_the_page_itself(self):
        found, _ = self.check("# Here\n\n[a](#here) [b](#there)\n")
        self.assertEqual(found, ["docs/page.md:3: #there: no heading #there"])

    def test_a_link_out_of_the_repository_fails(self):
        found, _ = self.check("[a](../../outside.md)\n")
        self.assertEqual(found, ["docs/page.md:1: ../../outside.md: "
                                 "outside the repository"])

    def test_a_reference_definition_is_checked(self):
        found, _ = self.check("[a]\n\n[a]: sub/missing.md\n")
        self.assertEqual(found, ["docs/page.md:3: sub/missing.md: no such file"])

    def test_urls_and_code_are_not_checked(self):
        found, checked = self.check(
            "[a](https://example.org/x) [m](mailto:x@example.org)\n"
            "`[b](missing.md)`\n```\n[c](missing.md)\n```\n")
        self.assertEqual((found, checked), ([], 0))

    def test_readmes_and_docs_are_the_files(self):
        (self.root / "libs" / "x").mkdir(parents=True)
        (self.root / "libs" / "x" / "README.md").write_text("", "utf-8")
        (self.root / "libs" / "x" / "notes.md").write_text("", "utf-8")
        (self.root / "third-party" / "y").mkdir(parents=True)
        (self.root / "third-party" / "y" / "README.md").write_text("", "utf-8")
        names = [str(p.relative_to(self.root))
                 for p in doc_links.checked_files(self.root)]
        self.assertIn("libs/x/README.md", names)
        self.assertIn("docs/sub/target.md", names)
        self.assertNotIn("libs/x/notes.md", names)
        self.assertNotIn("third-party/y/README.md", names)


if __name__ == "__main__":
    unittest.main()
