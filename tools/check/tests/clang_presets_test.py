#!/usr/bin/env python3
"""Self-test of the Clang presets' rule (D-295): `clang_presets.faults` on
made-up preset files, each way of adding a flag failing closed, and the
project's own CMakePresets.json passing.

Usage: clang_presets_test.py --presets CMakePresets.json
"""

import argparse
import copy
import json
import pathlib
import sys
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent))

import clang_presets  # noqa: E402

PROJECT_PRESETS = None

SOUND = {
    "configurePresets": [
        {"name": "base", "hidden": True},
        {"name": "dev", "inherits": "base",
         "cacheVariables": {"CMAKE_BUILD_TYPE": "Debug"}},
        {"name": "release", "inherits": "base",
         "cacheVariables": {"CMAKE_BUILD_TYPE": "Release"}},
        {"name": "clang-dev", "inherits": "dev",
         "cacheVariables": {"CMAKE_CXX_COMPILER": "clang++"}},
        {"name": "clang-release", "inherits": "release",
         "cacheVariables": {"CMAKE_CXX_COMPILER": "clang++"}},
    ],
    "buildPresets": [
        {"name": "dev", "configurePreset": "dev"},
        {"name": "clang-dev", "configurePreset": "clang-dev"},
        {"name": "clang-release", "configurePreset": "clang-release"},
    ],
}


def changed(edit):
    presets = copy.deepcopy(SOUND)
    edit(presets)
    return clang_presets.faults(presets)


def clang_dev(presets):
    return presets["configurePresets"][3]


class Faults(unittest.TestCase):
    def test_the_compiler_and_nothing_else_is_sound(self):
        self.assertEqual(clang_presets.faults(SOUND), [])

    def test_the_c_compiler_too_is_sound(self):
        self.assertEqual(changed(lambda p: clang_dev(p)["cacheVariables"]
                                 .update(CMAKE_C_COMPILER="clang")), [])

    def test_another_cache_variable_fails(self):
        self.assertEqual(
            changed(lambda p: clang_dev(p)["cacheVariables"]
                    .update(CMAKE_CXX_FLAGS="-Wno-unused")),
            ["configure preset clang-dev: cacheVariables other than the "
             "compiler: CMAKE_CXX_FLAGS"])

    def test_a_build_type_of_its_own_fails(self):
        self.assertEqual(
            changed(lambda p: clang_dev(p)["cacheVariables"]
                    .update(CMAKE_BUILD_TYPE="Release")),
            ["configure preset clang-dev: cacheVariables other than the "
             "compiler: CMAKE_BUILD_TYPE"])

    def test_an_environment_fails(self):
        self.assertEqual(
            changed(lambda p: clang_dev(p)
                    .update(environment={"CXXFLAGS": "-w"})),
            ["configure preset clang-dev: keys other than the compiler: "
             "environment"])

    def test_another_compiler_fails(self):
        self.assertEqual(
            changed(lambda p: clang_dev(p)["cacheVariables"]
                    .update(CMAKE_CXX_COMPILER="g++")),
            ["configure preset clang-dev: CMAKE_CXX_COMPILER is 'g++', "
             "not 'clang++'"])

    def test_no_compiler_fails(self):
        self.assertEqual(
            changed(lambda p: clang_dev(p).update(cacheVariables={})),
            ["configure preset clang-dev: CMAKE_CXX_COMPILER is not set"])

    def test_two_parents_fail(self):
        self.assertEqual(
            changed(lambda p: clang_dev(p)
                    .update(inherits=["dev", "release"])),
            ["configure preset clang-dev: must inherit exactly one preset"])

    def test_a_clang_parent_fails(self):
        self.assertEqual(
            changed(lambda p: clang_dev(p).update(inherits="clang-release")),
            ["configure preset clang-dev: inherits clang-release, not dev"])

    def test_a_lax_parent_fails(self):
        # A hidden preset of dev's flags plus -w would silence Clang; only
        # dev itself, which a GCC job also builds, may be the parent.
        def lax(p):
            p["configurePresets"].append(
                {"name": "lax", "hidden": True, "inherits": "dev",
                 "cacheVariables": {"CMAKE_CXX_FLAGS": "-w"}})
            clang_dev(p).update(inherits="lax")
        self.assertEqual(changed(lax), [
            "configure preset clang-dev: inherits lax, not dev"])

    def test_another_project_parent_fails(self):
        for parent in ("base", "release"):
            with self.subTest(parent=parent):
                self.assertEqual(
                    changed(lambda p: clang_dev(p).update(inherits=parent)),
                    [f"configure preset clang-dev: inherits {parent}, "
                     "not dev"])

    def test_the_release_share_on_dev_fails(self):
        self.assertEqual(
            changed(lambda p: p["configurePresets"][4]
                    .update(inherits="dev")),
            ["configure preset clang-release: inherits dev, not release"])

    def test_an_unknown_parent_fails(self):
        def unknown(p):
            p["configurePresets"].append(
                {"name": "clang-perf", "inherits": "perf",
                 "cacheVariables": {"CMAKE_CXX_COMPILER": "clang++"}})
            p["buildPresets"].append(
                {"name": "clang-perf", "configurePreset": "clang-perf"})
        self.assertEqual(changed(unknown), [
            "configure preset clang-perf: inherits perf, which is not a "
            "configure preset"])

    def test_cache_variables_not_an_object_fail(self):
        self.assertEqual(
            changed(lambda p: clang_dev(p).update(
                cacheVariables=["CMAKE_CXX_COMPILER=clang++"])),
            ["configure preset clang-dev: cacheVariables is not an object"])

    def test_another_c_compiler_fails(self):
        self.assertEqual(
            changed(lambda p: clang_dev(p)["cacheVariables"]
                    .update(CMAKE_C_COMPILER="gcc")),
            ["configure preset clang-dev: CMAKE_C_COMPILER is 'gcc', "
             "not 'clang'"])

    def test_a_build_preset_that_inherits_fails(self):
        self.assertEqual(
            changed(lambda p: p["buildPresets"][1]
                    .update(inherits="dev")),
            ["build preset clang-dev: keys that narrow or change the "
             "build: inherits"])

    def test_a_missing_build_preset_fails(self):
        self.assertEqual(
            changed(lambda p: p["buildPresets"].pop()),
            ["build preset clang-release: missing"])

    def test_a_build_preset_with_targets_fails(self):
        self.assertEqual(
            changed(lambda p: p["buildPresets"][1]
                    .update(targets=["scada-tagd"])),
            ["build preset clang-dev: keys that narrow or change the "
             "build: targets"])

    def test_a_build_preset_of_another_configure_preset_fails(self):
        self.assertEqual(
            changed(lambda p: p["buildPresets"][1]
                    .update(configurePreset="dev")),
            ["build preset clang-dev: configurePreset is 'dev', not "
             "'clang-dev'"])

    def test_a_clang_build_preset_alone_fails(self):
        self.assertEqual(
            changed(lambda p: p["buildPresets"].append(
                {"name": "clang-perf", "configurePreset": "perf"})),
            ["build preset clang-perf: no configure preset of that name"])

    def test_no_clang_preset_fails(self):
        presets = {"configurePresets": SOUND["configurePresets"][:3],
                   "buildPresets": SOUND["buildPresets"][:1]}
        self.assertEqual(clang_presets.faults(presets),
                         ["no configure preset is named clang-*"])

    def test_the_project_presets_are_sound(self):
        self.assertEqual(clang_presets.faults(PROJECT_PRESETS), [])


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--presets", required=True)
    args, rest = parser.parse_known_args()
    with open(args.presets, encoding="utf-8") as stream:
        PROJECT_PRESETS = json.load(stream)
    unittest.main(argv=[sys.argv[0]] + rest)
