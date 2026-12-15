#!/usr/bin/env python3
"""The Clang presets pick the compiler and nothing else (decision D-295).
The pipeline builds the whole tree with Clang through the configure and
build presets whose names start with `clang-`. Each must be the project's
normal flags with Clang, not a new set of flags, so this check fails closed:
- no configure preset named `clang-*` fails it;
- a `clang-<P>` configure preset fails it unless it inherits exactly one
  preset, `<P>` itself (so `clang-dev` inherits `dev`: a preset that a GCC
  job also builds, so that a flag weakened there weakens GCC too), which
  exists, and has no key but `name`, `displayName`, `description`,
  `inherits` and `cacheVariables`;
- its `cacheVariables` may hold only CMAKE_C_COMPILER and
  CMAKE_CXX_COMPILER, and must set CMAKE_CXX_COMPILER to `clang++` (and
  CMAKE_C_COMPILER, if set, to `clang`);
- each `clang-*` configure preset needs a build preset of the same name with
  that configure preset and no key but `name`, `displayName`, `description`
  and `configurePreset`, so that it builds the whole tree;
- a `clang-*` build preset without its configure preset fails it.

Usage:
  clang_presets.py verify --presets CMakePresets.json

`verify` exits 0 if the rule holds, 1 with one line per fault otherwise, and
2 if the file cannot be read.
"""

import argparse
import json
import sys

PREFIX = "clang-"
CONFIGURE_KEYS = {"name", "displayName", "description", "inherits",
                  "cacheVariables"}
BUILD_KEYS = {"name", "displayName", "description", "configurePreset"}
COMPILERS = {"CMAKE_CXX_COMPILER": "clang++", "CMAKE_C_COMPILER": "clang"}


def configure_faults(preset, names):
    """The faults of one `clang-*` configure preset."""
    name = preset.get("name", "")
    found = []
    extra = sorted(set(preset) - CONFIGURE_KEYS)
    if extra:
        found.append(f"configure preset {name}: keys other than the "
                     f"compiler: {', '.join(extra)}")
    inherits = preset.get("inherits")
    if isinstance(inherits, str):
        inherits = [inherits]
    if not isinstance(inherits, list) or len(inherits) != 1:
        found.append(f"configure preset {name}: must inherit exactly one "
                     "preset")
    elif inherits[0] != name[len(PREFIX):]:
        found.append(f"configure preset {name}: inherits {inherits[0]}, "
                     f"not {name[len(PREFIX):]}")
    elif inherits[0] not in names:
        found.append(f"configure preset {name}: inherits {inherits[0]}, "
                     "which is not a configure preset")
    variables = preset.get("cacheVariables", {})
    if not isinstance(variables, dict):
        found.append(f"configure preset {name}: cacheVariables is not an "
                     "object")
        return found
    others = sorted(set(variables) - set(COMPILERS))
    if others:
        found.append(f"configure preset {name}: cacheVariables other than "
                     f"the compiler: {', '.join(others)}")
    for variable, wanted in COMPILERS.items():
        value = variables.get(variable)
        if variable == "CMAKE_CXX_COMPILER" and value is None:
            found.append(f"configure preset {name}: CMAKE_CXX_COMPILER "
                         "is not set")
        elif value is not None and value != wanted:
            found.append(f"configure preset {name}: {variable} is "
                         f"{value!r}, not {wanted!r}")
    return found


def faults(presets):
    """One line for each way the `clang-*` presets break the rule."""
    configure = presets.get("configurePresets", [])
    build = presets.get("buildPresets", [])
    names = {p.get("name") for p in configure}
    clang = [p for p in configure if p.get("name", "").startswith(PREFIX)]
    found = []
    if not clang:
        found.append("no configure preset is named clang-*")
    builds = {p.get("name"): p for p in build}
    for preset in clang:
        found.extend(configure_faults(preset, names))
        name = preset["name"]
        mate = builds.get(name)
        if mate is None:
            found.append(f"build preset {name}: missing")
            continue
        if mate.get("configurePreset") != name:
            found.append(f"build preset {name}: configurePreset is "
                         f"{mate.get('configurePreset')!r}, not {name!r}")
        extra = sorted(set(mate) - BUILD_KEYS)
        if extra:
            found.append(f"build preset {name}: keys that narrow or change "
                         f"the build: {', '.join(extra)}")
    clang_names = {p["name"] for p in clang}
    for name in builds:
        if name and name.startswith(PREFIX) and name not in clang_names:
            found.append(f"build preset {name}: no configure preset of "
                         "that name")
    return found


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)
    verify = sub.add_parser("verify")
    verify.add_argument("--presets", required=True)
    args = parser.parse_args(argv)
    try:
        with open(args.presets, encoding="utf-8") as stream:
            presets = json.load(stream)
    except (OSError, ValueError) as error:
        print(f"clang_presets: cannot read {args.presets}: {error}",
              file=sys.stderr)
        return 2
    found = faults(presets)
    for line in found:
        print(line)
    if found:
        return 1
    clang = sorted(p["name"] for p in presets["configurePresets"]
                   if p["name"].startswith(PREFIX))
    print(f"{len(clang)} clang presets ({', '.join(clang)}): "
          "the compiler and nothing else")
    return 0


if __name__ == "__main__":
    sys.exit(main())
