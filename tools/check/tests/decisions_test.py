#!/usr/bin/env python3
"""Self-test of the `decisions` check (decisions_check.py, D-352) and of the
split (tools/decisions/split_decisions.py): each rule on a made-up log in a
temporary directory, failing on the fault and passing without it, and each
kind of known exception refused once it no longer applies.

Usage: decisions_test.py
"""

import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
sys.path.insert(0, str(HERE.parent.parent / "decisions"))

import decisions_check  # noqa: E402
import split_decisions  # noqa: E402

LOG = """# Decisions log

Intro.

## Format

```
## D-<number>: <short title>
Status: accepted | superseded by D-<n>
```

## Reserved numbers

| Number | Reserved for |
| --- | --- |
| D-9 | later |

## Decisions

"""


def entry(number, title="a title", status="accepted", extra="",
          date="2026-12-24"):
    """A sound entry, with `extra` lines before its Consequences."""
    return (f"## D-{number}: {title}\n"
            f"Date: {date}\n"
            f"Phase / issue: 2, #{number}\n"
            f"Status: {status}\n\n"
            f"Context: why.\n"
            f"Decision: what.\n"
            f"{extra}"
            f"Consequences: then.\n\n")


def no_known():
    return {"missing_fields": {}, "status": [], "one_way": [],
            "cited_without_entry": {}}


class Repository:
    """A made-up repository: the log and its decision files."""

    def __init__(self):
        self.root = pathlib.Path(tempfile.mkdtemp(prefix="decisions-test-"))
        (self.root / "docs" / "decisions").mkdir(parents=True)
        (self.root / "docs" / "decisions.md").write_text(LOG)

    def add(self, number, text=None, name=None):
        path = self.root / "docs" / "decisions" / (name or f"D-{number}.md")
        path.write_text(entry(number) if text is None else text)
        return path

    def write(self, relative, text):
        path = self.root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    def check(self, known=None, base=None):
        return decisions_check.check(self.root, base,
                                     no_known() if known is None else known)

    def remove(self):
        shutil.rmtree(self.root)


class DecisionsCheck(unittest.TestCase):
    def setUp(self):
        self.repo = Repository()
        self.repo.add(1)
        self.repo.add(2)

    def tearDown(self):
        self.repo.remove()

    def test_a_sound_log_has_no_finding(self):
        self.assertEqual(self.repo.check(), [])

    # Rule 1.
    def test_a_padded_name_is_refused(self):
        self.repo.add(3, name="D-03.md")
        self.assertTrue(any(
            f.startswith("docs/decisions/D-03.md: not a decision file")
            for f in self.repo.check()))

    def test_a_heading_of_another_number_is_refused(self):
        self.repo.add(3, text=entry(4))
        self.assertIn("its heading is D-4", self.repo.check()[0])

    def test_two_headings_in_one_file_are_refused(self):
        self.repo.add(3, text=entry(3) + entry(5))
        self.assertIn("2 headings", self.repo.check()[0])

    def test_a_heading_in_fenced_code_is_not_a_heading(self):
        self.repo.add(3, text=entry(3, extra="```\n## D-9: x\n```\n"))
        self.assertEqual(self.repo.check(), [])

    def test_another_file_in_the_directory_is_refused(self):
        self.repo.write("docs/decisions/index.md", "x\n")
        self.assertIn("not a decision file", self.repo.check()[0])

    # Rule 2.
    def test_a_missing_field_is_refused_and_a_known_one_passes(self):
        self.repo.add(3, text=entry(3).replace("Context: why.\n", ""))
        self.assertIn("no field 'Context'", self.repo.check()[0])
        known = no_known()
        known["missing_fields"] = {"3": ["Context"]}
        self.assertEqual(self.repo.check(known), [])

    def test_a_date_not_in_iso_form_is_refused(self):
        self.repo.add(3, text=entry(3, date="2026-13-40"))
        self.assertIn("no field 'Date'", self.repo.check()[0])

    def test_bold_and_listed_fields_count(self):
        text = (entry(3).replace("Context:", "- **Context:**")
                .replace("Decision:", "**Decision:**"))
        self.repo.add(3, text=text)
        self.assertEqual(self.repo.check(), [])

    def test_a_field_with_a_qualifier_counts(self):
        text = (entry(3).replace("Decision:", "Decision (by the owner):")
                .replace("Consequences:", "Consequences, part 1 (this PR):"))
        self.repo.add(3, text=text)
        self.assertEqual(self.repo.check(), [])

    def test_a_status_of_another_word_is_refused_unless_known(self):
        self.repo.add(3, text=entry(3, status="For review by a person"))
        self.assertIn("Status begins with none", self.repo.check()[0])
        known = no_known()
        known["status"] = [3]
        self.assertEqual(self.repo.check(known), [])

    def test_the_text_after_the_status_word_is_free(self):
        self.repo.add(3, text=entry(3, status="Accepted (the lead's ruling)"))
        self.assertEqual(self.repo.check(), [])

    def test_a_known_missing_field_now_present_is_refused(self):
        known = no_known()
        known["missing_fields"] = {"1": ["Context"]}
        self.assertIn("remove it from the known", self.repo.check(known)[0])

    def test_a_known_status_now_in_the_set_is_refused(self):
        known = no_known()
        known["status"] = [1]
        self.assertIn("remove it from the known", self.repo.check(known)[0])

    # Rule 3.
    def test_an_entry_left_in_the_log_is_refused(self):
        log = self.repo.root / "docs" / "decisions.md"
        log.write_text(LOG + entry(5))
        self.assertIn("holds the entry D-5", self.repo.check()[0])

    def test_an_unclosed_fence_in_the_log_is_refused(self):
        log = self.repo.root / "docs" / "decisions.md"
        log.write_text(LOG + "```\nsome code\n" + entry(5))
        self.assertIn("docs/decisions.md: unclosed code fence; it hides "
                      "every entry after it from this check and from the "
                      "split", self.repo.check())

    def test_a_backtick_line_inside_a_tilde_fence_does_not_close_it(self):
        log = self.repo.root / "docs" / "decisions.md"
        log.write_text(LOG + "~~~\n```\n~~~\n" + entry(5))
        findings = self.repo.check()
        self.assertTrue(any("holds the entry D-5" in f for f in findings),
                        findings)
        self.assertFalse(any("unclosed" in f for f in findings), findings)

    def test_a_malformed_heading_in_the_log_is_named(self):
        log = self.repo.root / "docs" / "decisions.md"
        log.write_text(LOG + "## D-9 - a title without a colon\n")
        findings = self.repo.check()
        self.assertTrue(any("a malformed decision heading, '## D-9 - a "
                            "title without a colon'" in f for f in findings),
                        findings)

    def test_an_unclosed_fence_in_a_decision_file_is_refused(self):
        self.repo.add(3, text=entry(3, extra="```\ncode\n"))
        self.assertIn("docs/decisions/D-3.md: unclosed code fence",
                      self.repo.check())

    # Rule 4.
    def test_a_citation_without_a_file_is_refused(self):
        self.repo.write("libs/a.cpp", "// as D-7 says\n")
        self.assertIn("cites D-7", self.repo.check()[0])

    def test_a_reserved_or_known_citation_passes(self):
        self.repo.write("libs/a.cpp", "// D-9 and D-8\n")
        known = no_known()
        known["cited_without_entry"] = {"8": "a reason"}
        self.assertEqual(self.repo.check(known), [])

    def test_a_reserved_number_with_a_file_is_refused(self):
        self.repo.add(9)
        self.assertIn("D-9 is reserved and has a file", self.repo.check()[0])

    def test_a_known_citation_that_got_a_file_is_refused(self):
        known = no_known()
        known["cited_without_entry"] = {"2": "a reason"}
        self.assertIn("has a file now", self.repo.check(known)[0])

    # Rule 5.
    def test_a_one_way_back_link_is_refused_and_two_way_passes(self):
        self.repo.add(1, text=entry(1, extra="Superseded in part by D-2.\n"))
        self.assertIn("does not say it supersedes", self.repo.check()[0])
        self.repo.add(2, text=entry(2, extra="Amends D-1.\n"))
        self.assertEqual(self.repo.check(), [])

    def test_a_one_way_forward_link_is_refused_unless_known(self):
        self.repo.add(2, text=entry(2, extra="This revises D-1's rule.\n"))
        self.assertIn("does not say it is superseded", self.repo.check()[0])
        known = no_known()
        known["one_way"] = [[1, 2]]
        self.assertEqual(self.repo.check(known), [])

    def test_amended_by_an_issue_naming_the_decision_counts(self):
        self.repo.add(1, text=entry(1, extra="Amended by #5 (D-2, a day).\n"))
        self.repo.add(2, text=entry(2, extra="Amends D-1.\n"))
        self.assertEqual(self.repo.check(), [])

    def test_a_known_one_way_link_now_two_way_is_refused(self):
        known = no_known()
        known["one_way"] = [[1, 2]]
        self.assertIn("remove the pair", self.repo.check(known)[0])

    # Rule 6.
    def test_a_file_of_the_base_deleted_or_renamed_is_refused(self):
        git = ["git", "-C", str(self.repo.root), "-c", "user.name=t",
               "-c", "user.email=t@t"]
        subprocess.run(git[:3] + ["init", "-q"], check=True)
        subprocess.run(git + ["add", "-A"], check=True)
        subprocess.run(git + ["commit", "-q", "-m", "base"], check=True)
        self.assertEqual(self.repo.check(base="HEAD"), [])
        (self.repo.root / "docs" / "decisions" / "D-2.md").unlink()
        findings = self.repo.check(base="HEAD")
        self.assertTrue(any("deleted since HEAD" in f for f in findings),
                        findings)


class Split(unittest.TestCase):
    def setUp(self):
        self.repo = Repository()
        self.log = self.repo.root / "docs" / "decisions.md"
        # Not in number order, as the old log was not.
        self.old = LOG + entry(2) + entry(1) + entry(3).rstrip("\n") + "\n"
        self.log.write_text(self.old)
        self.old_path = self.repo.root / "old.md"
        self.old_path.write_text(self.old)

    def tearDown(self):
        self.repo.remove()

    def files(self):
        return sorted(p.name for p in
                      (self.repo.root / "docs" / "decisions").iterdir())

    def test_split_moves_each_entry_unchanged_and_verify_agrees(self):
        self.assertEqual(split_decisions.split(self.repo.root), 0)
        self.assertEqual(self.files(), ["D-1.md", "D-2.md", "D-3.md"])
        self.assertEqual(self.log.read_text(), LOG)
        self.assertEqual(
            (self.repo.root / "docs" / "decisions" / "D-2.md").read_text(),
            entry(2))
        self.assertEqual(
            split_decisions.verify(self.repo.root, str(self.old_path)), 0)

    def test_split_again_changes_nothing(self):
        split_decisions.split(self.repo.root)
        self.assertEqual(split_decisions.split(self.repo.root), 0)
        self.assertEqual(self.log.read_text(), LOG)

    def test_a_new_entry_added_later_is_moved(self):
        split_decisions.split(self.repo.root)
        self.log.write_text(LOG + entry(4))
        self.assertEqual(split_decisions.split(self.repo.root), 0)
        self.assertIn("D-4.md", self.files())

    def test_a_file_with_other_bytes_stops_the_split(self):
        self.repo.add(2, text=entry(2, title="another"))
        self.assertEqual(split_decisions.split(self.repo.root), 1)
        self.assertEqual(self.log.read_text(), self.old)

    def test_an_unclosed_fence_stops_the_split(self):
        self.log.write_text(LOG + entry(1) + "```\n" + entry(2))
        with self.assertRaises(RuntimeError):
            split_decisions.split(self.repo.root)
        self.assertEqual(self.log.read_text(), LOG + entry(1) + "```\n" +
                         entry(2))
        self.assertEqual(
            split_decisions.main(["split", "--source-dir",
                                  str(self.repo.root)]), 2)

    def test_verify_finds_a_changed_byte(self):
        split_decisions.split(self.repo.root)
        self.repo.add(1, text=entry(1, title="a titlE"))
        self.assertEqual(
            split_decisions.verify(self.repo.root, str(self.old_path)), 1)


if __name__ == "__main__":
    unittest.main()
