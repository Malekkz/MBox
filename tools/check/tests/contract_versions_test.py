#!/usr/bin/env python3
"""Self-test of the contracts' version check (#581 part C, D-368): each
way the change-log files and the header can disagree fails, and a version
marked withdrawn fills its gap.

Usage: contract_versions_test.py
"""

import pathlib
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent))

import contract_versions  # noqa: E402

README = """# Interface contracts

## Reserved versions

| Contract | Version | PR | Issue | Ruling |
| --- | --- | --- | --- | --- |
{rows}
## Outline
"""


class Versions(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = pathlib.Path(self.temp.name)
        self.contracts = self.root / "docs" / "contracts"
        self.changes = self.contracts / "changes" / "demo"
        self.changes.mkdir(parents=True)
        self.header("0.3")
        for version in ("0.1", "0.2", "0.3"):
            self.version(version)
        self.reserve("")

    def tearDown(self):
        self.temp.cleanup()

    def header(self, version):
        (self.contracts / "demo.md").write_text(
            f"# Demo\n\n| Field | Value |\n| --- | --- |\n"
            f"| Contract version | {version} |\n", encoding="utf-8")

    def version(self, version, withdrawn=False, dated=True):
        text = f"# Demo {version}\n\n"
        if dated:
            text += "Date: 2026-12-26\n\n"
        if withdrawn:
            text += "Status: withdrawn (never published)\n\n"
        (self.changes / f"{version}.md").write_text(text + "A change.\n",
                                                    encoding="utf-8")

    def reserve(self, rows):
        (self.contracts / "README.md").write_text(
            README.format(rows=rows), encoding="utf-8")

    def findings(self):
        return contract_versions.check(self.root)[0]

    def test_the_tree_as_it_should_be_passes(self):
        self.assertEqual(self.findings(), [])

    def test_a_header_behind_the_newest_file_fails(self):
        self.version("0.4")
        self.assertEqual(self.findings(), [
            "docs/contracts/demo.md: the header says 0.3, the newest "
            "change-log file is 0.4"])

    def test_a_header_ahead_of_the_newest_file_fails(self):
        self.header("0.4")
        self.assertEqual(len(self.findings()), 1)

    def test_a_gap_fails_and_a_withdrawn_file_fills_it(self):
        self.version("0.5")
        self.header("0.5")
        self.assertEqual(self.findings(), [
            "docs/contracts/changes/demo: 0.5: 0.4 has no file"])
        self.version("0.4", withdrawn=True)
        self.assertEqual(self.findings(), [])

    def test_a_withdrawn_newest_version_is_not_the_header(self):
        self.version("0.4", withdrawn=True)
        self.assertEqual(self.findings(), [])
        self.header("0.4")
        self.assertEqual(len(self.findings()), 1)

    def test_versions_order_as_numbers_not_text(self):
        for version in range(4, 11):
            self.version(f"0.{version}")
        self.header("0.10")
        self.assertEqual(self.findings(), [])

    def test_a_new_major_starts_at_zero_after_the_one_before(self):
        self.version("1.0")
        self.version("1.1")
        self.header("1.1")
        self.assertEqual(self.findings(), [])
        self.version("3.0")
        self.header("3.0")
        self.assertEqual(self.findings(), [
            "docs/contracts/changes/demo: 3.0: no version 2.x before it"])

    def test_a_major_that_starts_above_zero_fails(self):
        self.version("1.1")
        self.header("1.1")
        self.assertEqual(self.findings(), [
            "docs/contracts/changes/demo: 1.1: 1.0 has no file"])

    def test_a_patch_needs_its_minor_and_the_patch_before(self):
        self.version("0.2.1")
        self.assertEqual(self.findings(), [])
        self.version("0.2.3")
        self.assertEqual(self.findings(), [
            "docs/contracts/changes/demo: 0.2.3: 0.2.2 has no file"])

    def test_a_patch_of_a_missing_minor_or_zero_fails(self):
        self.version("0.4.1")
        self.version("0.2.0")
        self.assertEqual(sorted(self.findings()), [
            "docs/contracts/changes/demo: 0.2.0: a patch starts at 1",
            "docs/contracts/changes/demo: 0.4.1: 0.4 has no file",
            "docs/contracts/demo.md: the header says 0.3, the newest "
            "change-log file is 0.4.1"])

    def test_a_patch_above_the_newest_minor_is_the_header(self):
        self.version("0.3.1")
        self.assertEqual(len(self.findings()), 1)
        self.header("0.3.1")
        self.assertEqual(self.findings(), [])

    def test_a_file_without_a_date_or_a_version_name_fails(self):
        self.version("0.2", dated=False)
        (self.changes / "notes.md").write_text("x\n", encoding="utf-8")
        self.assertEqual(sorted(self.findings()), [
            "docs/contracts/changes/demo/0.2.md: no 'Date: YYYY-MM-DD' line",
            "docs/contracts/changes/demo/notes.md: not a version's file "
            "(<major>.<minor>[.<patch>].md)"])

    def test_a_directory_without_its_contract_fails(self):
        (self.contracts / "changes" / "ghost").mkdir()
        self.assertEqual(self.findings(), [
            "docs/contracts/changes/ghost: no contract "
            "docs/contracts/ghost.md"])

    def test_a_contract_without_its_header_line_fails(self):
        (self.contracts / "demo.md").write_text("# Demo\n", encoding="utf-8")
        self.assertEqual(self.findings(), [
            "docs/contracts/demo.md: no '| Contract version | X |' line"])

    def test_a_reservation_above_the_header_passes(self):
        self.reserve("| `demo` | 0.4 | #1 | #2 | D-1 |\n")
        self.assertEqual(self.findings(), [])

    def test_a_reservation_that_has_its_file_or_is_not_above_fails(self):
        self.reserve("| `demo` | 0.3 | #1 | #2 | D-1 |\n"
                     "| `demo` | 0.2.1 | #1 | #2 | D-1 |\n")
        self.assertEqual(self.findings(), [
            "docs/contracts/README.md:7: demo 0.3 is reserved and already "
            "has its file",
            "docs/contracts/README.md:8: demo 0.2.1 is reserved but not "
            "above the header's 0.3"])

    def test_a_reservation_of_an_unknown_contract_or_version_fails(self):
        self.reserve("| `ghost` | 0.1 | #1 | #2 | D-1 |\n"
                     "| `demo` | next | #1 | #2 | D-1 |\n")
        self.assertEqual(self.findings(), [
            "docs/contracts/README.md:7: ghost has no "
            "docs/contracts/changes/ghost/",
            "docs/contracts/README.md:8: next is not a version"])

    def test_the_command_exits_1_with_findings_and_0_without(self):
        self.assertEqual(self.run_main(), 0)
        self.version("0.5")
        self.assertEqual(self.run_main(), 1)

    def run_main(self):
        argv = sys.argv
        sys.argv = ["contract_versions.py", "--source-dir", str(self.root)]
        try:
            with open("/dev/null", "w", encoding="utf-8") as sink:
                stdout = sys.stdout
                sys.stdout = sink
                try:
                    return contract_versions.main()
                finally:
                    sys.stdout = stdout
        finally:
            sys.argv = argv


if __name__ == "__main__":
    unittest.main()
