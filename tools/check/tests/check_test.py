#!/usr/bin/env python3
"""Tests of scada_check.py. They run the real tools on the fixture files.

Usage: check_test.py --clang-format PATH --clang-tidy PATH --clang-query PATH
"""

import argparse
import json
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

TESTS_DIR = pathlib.Path(__file__).resolve().parent
FIXTURES = TESTS_DIR / "fixtures"
SCRIPT = TESTS_DIR.parent / "scada_check.py"
SOURCE_DIR = TESTS_DIR.parents[2]

EXIT_CLEAN = 0
EXIT_FINDINGS = 1
EXIT_CANNOT_RUN = 2

# Set from the command line before the tests run.
TOOLS = []


def run_check(*arguments, source_dir=SOURCE_DIR):
    return subprocess.run(
        [sys.executable, str(SCRIPT), "--source-dir", str(source_dir)]
        + TOOLS + [str(argument) for argument in arguments],
        capture_output=True, text=True, check=False)


def check_fixture(name, *checks):
    """Runs the named checks on one fixture, compiled on its own."""
    only = [f"--only={check}" for check in checks]
    return run_check(
        *only, "--compile-flag=-std=c++20",
        f"--compile-flag=-I{SOURCE_DIR / 'libs/scada-common/include'}",
        FIXTURES / name)


def expected_lines(name, check):
    """Line numbers of the fixture marked `// expect: <check>`."""
    text = (FIXTURES / name).read_text(encoding="utf-8")
    return {
        number
        for number, line in enumerate(text.splitlines(), start=1)
        if line.rstrip().endswith(f"// expect: {check}")
    }


def reported_lines(result, name, check):
    """Line numbers of the fixture that the output reports for `check`."""
    pattern = re.compile(
        rf"^{re.escape(str(FIXTURES / name))}:(\d+):\d+: error: .* "
        rf"\[{re.escape(check)}\]$", re.MULTILINE)
    return {int(number) for number in pattern.findall(result.stdout)}


class CleanFile(unittest.TestCase):
    def test_every_check_passes(self):
        result = check_fixture("clean.cpp")
        self.assertEqual(result.returncode, EXIT_CLEAN,
                         result.stdout + result.stderr)
        self.assertIn("no findings", result.stdout)


class FormatCheck(unittest.TestCase):
    def test_misformatted_file_fails(self):
        result = check_fixture("misformatted.cpp", "format")
        self.assertEqual(result.returncode, EXIT_FINDINGS, result.stderr)
        self.assertIn("misformatted.cpp", result.stdout)
        self.assertIn("-Wclang-format-violations", result.stdout)

    def test_misformatted_file_is_found_by_search(self):
        """Without file arguments the source roots are searched, and an
        excluded directory is left out."""
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            shutil.copy(SOURCE_DIR / ".clang-format", root)
            for tree in ("libs/a/src", "libs/a/fixtures"):
                (root / tree).mkdir(parents=True)
                shutil.copy(FIXTURES / "misformatted.cpp", root / tree)

            result = run_check("--only=format", source_dir=root)
            self.assertEqual(result.returncode, EXIT_FINDINGS, result.stderr)
            self.assertIn("src/misformatted.cpp", result.stdout)
            self.assertIn("fixtures/misformatted.cpp", result.stdout)

            result = run_check("--only=format", "--exclude=libs/a/fixtures",
                               source_dir=root)
            self.assertEqual(result.returncode, EXIT_FINDINGS, result.stderr)
            self.assertIn("src/misformatted.cpp", result.stdout)
            self.assertNotIn("fixtures/misformatted.cpp", result.stdout)

            result = run_check("--only=format", "--exclude=libs/a",
                               source_dir=root)
            self.assertEqual(result.returncode, EXIT_CLEAN, result.stderr)


class TidyCheck(unittest.TestCase):
    def assert_rejected(self, name, tidy_check):
        result = check_fixture(name, "tidy")
        self.assertEqual(result.returncode, EXIT_FINDINGS, result.stderr)
        self.assertRegex(result.stdout,
                         rf"{re.escape(name)}:\d+:\d+: error: .*{tidy_check}")

    def test_owning_raw_pointer_is_rejected(self):
        self.assert_rejected("owning_raw_pointer.cpp",
                             "cppcoreguidelines-owning-memory")

    def test_narrowing_conversion_is_rejected(self):
        self.assert_rejected("narrowing.cpp",
                             "cppcoreguidelines-narrowing-conversions")

    def test_finding_outside_the_error_groups_is_rejected(self):
        """.clang-tidy makes five groups errors; the check fails on the
        others too. The fixture breaks only the naming rules."""
        result = check_fixture("naming.cpp", "tidy")
        self.assertEqual(result.returncode, EXIT_FINDINGS, result.stderr)
        self.assertNotRegex(result.stdout,
                            r"error: .*\[(?!readability-identifier-naming)")
        for name in ("BadFunction", "BadParameter", "bad_constant",
                     "bad_type", "BadMember", "missing_suffix", "bad_value"):
            self.assertRegex(
                result.stdout,
                rf"invalid case style for .* '{name}' "
                r"\[readability-identifier-naming")


class BannedCheck(unittest.TestCase):
    def assert_reports_marked_lines(self, name):
        result = check_fixture(name, "banned")
        self.assertEqual(result.returncode, EXIT_FINDINGS, result.stderr)
        expected = expected_lines(name, "scada-banned")
        self.assertTrue(expected, "fixture marks no line")
        self.assertEqual(reported_lines(result, name, "scada-banned"),
                         expected)

    def test_strcpy_is_rejected(self):
        self.assert_reports_marked_lines("banned_strcpy.cpp")
        result = check_fixture("banned_strcpy.cpp", "banned")
        self.assertIn("std::strcpy(destination, source);", result.stdout)

    def test_owning_raw_pointer_is_rejected(self):
        self.assert_reports_marked_lines("owning_raw_pointer.cpp")

    def test_only_the_new_of_the_test_framework_macro_is_allowed(self):
        self.assert_reports_marked_lines("banned_test_macro.cpp")

    def test_every_entry_of_the_banned_list_is_rejected(self):
        self.assert_reports_marked_lines("banned_all.cpp")

    def test_using_namespace_in_a_header_is_rejected(self):
        result = check_fixture("banned_all.cpp", "banned")
        self.assertEqual(
            reported_lines(result, "banned_using.h", "scada-banned"),
            expected_lines("banned_using.h", "scada-banned"))

    def test_only_a_suppression_naming_the_check_is_honoured(self):
        self.assert_reports_marked_lines("suppressed.cpp")


class SharedMemoryIncludeCheck(unittest.TestCase):
    """Coding standard, section 9 (D-309): the helpers are included only in
    libs/scada-tag/ and in libs/scada-io/src/sim_state.cpp."""

    def test_a_stray_include_is_rejected(self):
        name = "shared_memory_include.cpp"
        result = check_fixture(name, "banned")
        self.assertEqual(result.returncode, EXIT_FINDINGS, result.stderr)
        expected = expected_lines(name, "scada-shared-memory")
        self.assertEqual(len(expected), 2)
        self.assertEqual(
            reported_lines(result, name, "scada-shared-memory"), expected)

    def test_only_the_allowed_places_may_include_it(self):
        line = '#include "scada/common/shared_memory.h"\n'
        allowed = ("libs/scada-tag/src/layout.h",
                   "libs/scada-tag/tests/layout_test.h",
                   "libs/scada-io/src/sim_state.h")
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            for relative in allowed:
                (root / relative).parent.mkdir(parents=True, exist_ok=True)
                (root / relative).write_text(line, encoding="utf-8")
            result = run_check("--only=banned", "--compile-flag=-std=c++20",
                               source_dir=root)
            # sim_state.h is not the one file: only sim_state.cpp is.
            self.assertEqual(result.returncode, EXIT_FINDINGS, result.stderr)
            self.assertIn("libs/scada-io/src/sim_state.h:1:1:",
                          result.stdout)
            self.assertNotIn("layout.h:", result.stdout)
            self.assertNotIn("layout_test.h:", result.stdout)

            (root / "libs/scada-io/src/sim_state.h").unlink()
            result = run_check("--only=banned", "--compile-flag=-std=c++20",
                               source_dir=root)
            self.assertEqual(result.returncode, EXIT_CLEAN, result.stderr)

            stray = root / "libs/scada-io/src/io_hal.h"
            stray.write_text(line, encoding="utf-8")
            result = run_check("--only=banned", "--compile-flag=-std=c++20",
                               source_dir=root)
            self.assertEqual(result.returncode, EXIT_FINDINGS, result.stderr)
            self.assertIn("libs/scada-io/src/io_hal.h:1:1:", result.stdout)


class SystemInterfaceIncludeCheck(unittest.TestCase):
    """The kernel's interface headers (D-345): an include of <linux/...>,
    <asm/...> or <asm-generic/...>, with angle brackets or quotes, only for a
    header third-party/system-interfaces.json lists."""

    def test_an_unlisted_header_is_rejected(self):
        name = "system_interface_include.cpp"
        result = check_fixture(name, "banned")
        self.assertEqual(result.returncode, EXIT_FINDINGS, result.stderr)
        expected = expected_lines(name, "scada-system-interface")
        self.assertEqual(len(expected), 6)
        self.assertEqual(
            reported_lines(result, name, "scada-system-interface"), expected)
        self.assertIn("<linux/kvm.h> is a kernel interface header not listed",
                      result.stdout)
        self.assertIn("<asm-generic/ioctl.h> is a kernel interface header",
                      result.stdout)

    def test_the_list_of_the_tree_decides(self):
        listed = {"schema_version": 1, "system_interfaces": [
            {"header": "linux/futex.h",
             "licence": "GPL-2.0 WITH Linux-syscall-note",
             "purpose": "The futex"}]}
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            source = root / "libs/demo/src/demo.h"
            source.parent.mkdir(parents=True)
            source.write_text("#include <linux/futex.h>\n"
                              "#include <linux/kvm.h>\n", encoding="utf-8")
            # Without the list, no header is listed.
            result = run_check("--only=banned", "--compile-flag=-std=c++20",
                               source_dir=root)
            self.assertEqual(result.returncode, EXIT_FINDINGS, result.stderr)
            self.assertIn("demo.h:1:1:", result.stdout)
            self.assertIn("demo.h:2:1:", result.stdout)

            (root / "third-party").mkdir()
            (root / "third-party/system-interfaces.json").write_text(
                json.dumps(listed), encoding="utf-8")
            result = run_check("--only=banned", "--compile-flag=-std=c++20",
                               source_dir=root)
            self.assertEqual(result.returncode, EXIT_FINDINGS, result.stderr)
            self.assertNotIn("demo.h:1:1:", result.stdout)
            self.assertIn("demo.h:2:1:", result.stdout)

            source.write_text("#include <linux/futex.h>\n", encoding="utf-8")
            result = run_check("--only=banned", "--compile-flag=-std=c++20",
                               source_dir=root)
            self.assertEqual(result.returncode, EXIT_CLEAN,
                             result.stdout + result.stderr)

            # A list that cannot be read stops the check, never passes it.
            (root / "third-party/system-interfaces.json").write_text(
                "{", encoding="utf-8")
            result = run_check("--only=banned", "--compile-flag=-std=c++20",
                               source_dir=root)
            self.assertEqual(result.returncode, EXIT_CANNOT_RUN,
                             result.stdout + result.stderr)


class RealTimeCheck(unittest.TestCase):
    def test_allocation_lock_and_output_are_reported(self):
        name = "rt_violations.cpp"
        result = check_fixture(name, "rt")
        self.assertEqual(result.returncode, EXIT_FINDINGS, result.stderr)
        self.assertEqual(reported_lines(result, name, "scada-rt"),
                         expected_lines(name, "scada-rt"))
        self.assertIn("allocation", result.stdout)

    def test_unannotated_code_is_not_reported(self):
        result = check_fixture("banned_all.cpp", "rt")
        self.assertEqual(result.returncode, EXIT_CLEAN,
                         result.stdout + result.stderr)


class QueryShares(unittest.TestCase):
    """The banned and rt checks split across jobs (D-303): each share checks
    its part of every unit of the build, its findings fail it, and the
    records of all shares verify as one complete split."""

    UNITS = {
        "libs/demo/src/alpha.cpp": "int alpha() { return 1; }\n",
        "libs/demo/src/beta.cpp": "int beta() { return 2; }\n",
        "libs/demo/src/gamma.cpp": "int gamma_value() { return 3; }\n",
        "libs/demo/src/bad.cpp": "#include <cstdlib>\n"
                                 "int bad() { return std::atoi(\"1\"); }\n",
    }

    def make_tree(self, root):
        source = root / "source"
        build = root / "build"
        build.mkdir()
        entries = []
        for name, text in self.UNITS.items():
            path = source / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
            entries.append({"directory": str(build), "file": str(path),
                            "arguments": ["c++", "-std=c++20", "-c",
                                          str(path)]})
        (build / "compile_commands.json").write_text(
            json.dumps(entries), encoding="utf-8")
        return source, build

    def test_shares_check_every_unit_once_and_report_findings(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            source, build = self.make_tree(root)
            records = []
            results = []
            for share in (1, 2):
                record = root / f"query-{share}.json"
                result = run_check(
                    "--only=banned", "--only=rt", "--build-dir", build,
                    f"--query-share={share}/2", "--query-record", record,
                    source_dir=source)
                self.assertNotEqual(result.returncode, EXIT_CANNOT_RUN,
                                    result.stderr)
                self.assertIn(f"check: banned, rt: share {share} of 2",
                              result.stdout)
                results.append(result)
                records.append(json.loads(record.read_text("utf-8")))
            checked = sorted(name for record in records
                             for name in record["linted"])
            self.assertEqual(checked, sorted(self.UNITS))
            # The share that holds bad.cpp fails on it, and only that one.
            for record, result in zip(records, results):
                holds_bad = "libs/demo/src/bad.cpp" in record["linted"]
                self.assertEqual(result.returncode,
                                 EXIT_FINDINGS if holds_bad else EXIT_CLEAN,
                                 result.stdout + result.stderr)
                self.assertEqual(record["clean"], not holds_bad)
                self.assertEqual("std::atoi" in result.stdout, holds_bad)
                self.assertEqual(record["check"], "banned-rt")
                self.assertEqual(record["ran"], ["banned", "rt"])
            verify = subprocess.run(
                [sys.executable, str(SCRIPT.parent / "lint_shares.py"),
                 "verify", "--check", "banned-rt",
                 *[str(root / f"query-{share}.json") for share in (1, 2)]],
                capture_output=True, text=True, check=False)
            self.assertEqual(verify.returncode, 1)
            self.assertIn("has findings", verify.stderr)

    def test_a_share_needs_both_checks_and_the_build(self):
        for arguments, text in (
                (["--only=banned"], "needs --only banned and --only rt"),
                (["--only=banned", "--only=rt", "--only=tidy"],
                 "needs --only banned and --only rt"),
                (["--only=banned", "--only=rt", "--compile-flag=-std=c++20",
                  FIXTURES / "clean.cpp"], "give no files")):
            result = run_check(*arguments, "--query-share=1/2")
            self.assertEqual(result.returncode, 2, arguments)
            self.assertIn(text, result.stderr, arguments)
        result = run_check("--only=banned", "--only=rt", "--query-record",
                           "record.json")
        self.assertIn("--query-record needs --query-share", result.stderr)


class Failures(unittest.TestCase):
    """The checks must not pass when they could not run."""

    def test_file_that_does_not_compile(self):
        with tempfile.TemporaryDirectory(dir=FIXTURES) as directory:
            broken = pathlib.Path(directory) / "broken.cpp"
            broken.write_text("int broken( {\n", encoding="utf-8")
            for check in ("tidy", "banned", "rt"):
                result = run_check(f"--only={check}",
                                   "--compile-flag=-std=c++20", broken)
                self.assertNotEqual(result.returncode, EXIT_CLEAN, check)

    def test_missing_file(self):
        result = run_check("--only=format", FIXTURES / "no_such_file.cpp")
        self.assertEqual(result.returncode, EXIT_CANNOT_RUN)
        self.assertIn("no such file", result.stderr)

    def test_missing_tool(self):
        result = subprocess.run(
            [sys.executable, str(SCRIPT), "--source-dir", str(SOURCE_DIR),
             "--only=format", "--clang-format", "/nonexistent/clang-format",
             str(FIXTURES / "clean.cpp")],
            capture_output=True, text=True, check=False)
        self.assertEqual(result.returncode, EXIT_CANNOT_RUN)

    def test_file_outside_the_build(self):
        """A source file that the build does not compile cannot be analysed;
        that is an error, not a silent pass."""
        with tempfile.TemporaryDirectory() as directory:
            build = pathlib.Path(directory)
            (build / "compile_commands.json").write_text(
                "[]", encoding="utf-8")
            result = run_check("--only=banned", "--build-dir", build,
                               FIXTURES / "clean.cpp")
            self.assertEqual(result.returncode, EXIT_CANNOT_RUN)
            self.assertIn("not part of the build", result.stderr)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for tool in ("clang-format", "clang-tidy", "clang-query"):
        parser.add_argument(f"--{tool}", required=True)
    options, remaining = parser.parse_known_args()
    TOOLS.extend([
        "--clang-format", options.clang_format,
        "--clang-tidy", options.clang_tidy,
        "--clang-query", options.clang_query,
    ])
    unittest.main(argv=sys.argv[:1] + remaining, verbosity=2)


if __name__ == "__main__":
    main()
