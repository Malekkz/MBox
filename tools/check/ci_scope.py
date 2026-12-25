#!/usr/bin/env python3
"""The scope of a pipeline run (#581, decision D-368): `docs` when every path
a pull request changes is under `docs/`, `check` for a draft pull request,
`full` otherwise.

A run is `full` whenever it is not a pull request's (a push to main, a
dispatch that does not ask for `auto`), when the pull request carries the
label `ci: full`, when the diff cannot be read, when it names no path, and
when it changes this script. The pipeline runs the base's copy of this
script, so that a pull request never judges itself with its own rule.
Under `docs` the pipeline builds and tests nothing: the source-only checks
run, and the checks with the required names pass with "docs only: not
built" (README.md, "Pipeline"). Under `check`, a draft's, the lint runs
as well and nothing is built; marking the draft ready runs it in full. A
draft that changes only docs/ is `docs`.

Usage:
  ci_scope.py --event NAME [--base SHA --head SHA] [--labels JSON]
              [--requested full|auto] [--draft true|false]

Prints `scope=<docs|check|full>` for $GITHUB_OUTPUT on standard output and the
reason and the paths counted on standard error. Exits 0, or 2 if the
arguments are wrong.
"""

import argparse
import json
import subprocess
import sys

FULL_LABEL = "ci: full"
DOCS = "docs/"
SELF = "tools/check/ci_scope.py"


def scope_of(paths):
    """`docs` if every path is under docs/, `full` otherwise or if none."""
    if not paths:
        return "full"
    return "docs" if all(path.startswith(DOCS) for path in paths) else "full"


def changed_paths(base, head):
    """The paths `git diff --name-only --no-renames base...head` names, or
    None if git cannot tell."""
    result = subprocess.run(
        ["git", "diff", "--name-only", "--no-renames", f"{base}...{head}"],
        capture_output=True, text=True, check=False)
    if result.returncode != 0:
        print(f"ci_scope: git diff failed: {result.stderr.strip()}",
              file=sys.stderr)
        return None
    return [line for line in result.stdout.splitlines() if line]


def decide(event, labels, requested, paths, draft=False):
    """The scope and why, from the event, the pull request's labels, the
    dispatch's request, the changed paths (None: unknown) and whether the
    pull request is a draft."""
    if event == "workflow_dispatch" and requested != "auto":
        return "full", "a dispatch runs in full unless it asks for auto"
    if event not in ("pull_request", "workflow_dispatch"):
        return "full", f"a {event} runs in full"
    if FULL_LABEL in labels:
        return "full", f"the label '{FULL_LABEL}' asks for a full run"
    if paths is None:
        return "full", "the diff could not be read"
    if not paths:
        return "full", "the diff names no path"
    if SELF in paths:
        return "full", f"the diff changes {SELF}, the rule of the scope"
    scope = scope_of(paths)
    if scope == "docs":
        return scope, f"all {len(paths)} paths are under {DOCS}"
    outside = [path for path in paths if not path.startswith(DOCS)]
    if draft and event == "pull_request":
        return "check", (f"a draft, {len(outside)} of {len(paths)} paths "
                         f"outside {DOCS}: the check only, until it is ready")
    return scope, f"{len(outside)} of {len(paths)} paths are outside {DOCS}"


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--event", required=True)
    parser.add_argument("--base", default="")
    parser.add_argument("--head", default="")
    parser.add_argument("--labels", default="[]")
    parser.add_argument("--requested", default="full",
                        choices=("full", "auto"))
    parser.add_argument("--draft", default="false", choices=("true", "false"))
    args = parser.parse_args(argv)
    try:
        labels = json.loads(args.labels)
    except ValueError:
        print("ci_scope: --labels is not JSON", file=sys.stderr)
        return 2
    if not isinstance(labels, list):
        print("ci_scope: --labels is not a list", file=sys.stderr)
        return 2
    paths = None
    if args.base and args.head:
        paths = changed_paths(args.base, args.head)
    scope, why = decide(args.event, labels, args.requested, paths,
                        draft=args.draft == "true")
    print(f"ci_scope: scope {scope}: {why}", file=sys.stderr)
    for path in paths or []:
        print(f"ci_scope:   {path}", file=sys.stderr)
    print(f"scope={scope}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
