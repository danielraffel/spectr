#!/usr/bin/env python3
"""Prove the materialized runtime artifacts are the replay of reviewed patch scripts.

`native-ui/materialized/runtime.js` and `materialized-document.runtime.json` are
minified, machine-patched output: each change is made by a `tools/patch_materialized_*.py`
script that applies exact substitutions in place. A reviewer cannot read the artifact,
but can read the script. This check makes that review sufficient: the head artifacts
must equal the base artifacts after the pull request's own changed or added patch scripts
are applied, byte for byte. An artifact edited by hand, or by a script that is not in
the change, does not replay and fails.

Usage: verify_materialized_replay.py --base <rev> [--root DIR]

`--base` is the revision the change is measured against (the pull request base). The
base artifacts are read from it with `git show`; nothing else of the base is used.

Exit codes: 0 unchanged or replayed exactly, 1 not reproduced or not provable.
"""
from __future__ import annotations

import argparse
import itertools
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ARTIFACTS = (
    "native-ui/materialized/materialized-document.runtime.json",
    "native-ui/materialized/runtime.js",
)
SCRIPT_RE = re.compile(r"^tools/patch_materialized_[A-Za-z0-9_]+\.py$")
MAX_SCRIPTS = 4  # every order is tried, so the cap bounds the work
SCRIPT_TIMEOUT = 120


class Unprovable(Exception):
    pass


def git(root: pathlib.Path, *args: str) -> bytes:
    done = subprocess.run(["git", "-C", str(root), *args], capture_output=True, check=False)
    if done.returncode != 0:
        raise Unprovable(f"git {' '.join(args)} failed: {done.stderr.decode(errors='replace').strip()}")
    return done.stdout


def changed_scripts(root: pathlib.Path, base: str) -> list[str]:
    names = git(root, "diff", "--name-only", "--no-renames", "-z", f"{base}", "HEAD").decode().split("\0")
    deleted = set(git(root, "diff", "--name-only", "--diff-filter=D", "--no-renames", "-z", base, "HEAD")
                  .decode().split("\0"))
    return sorted(n for n in names if SCRIPT_RE.match(n) and n not in deleted)


def replay(root: pathlib.Path, base: str, scripts: list[str], order: tuple[str, ...]) -> dict[str, bytes]:
    with tempfile.TemporaryDirectory(prefix="spectr-materialized-replay-") as temp:
        work = pathlib.Path(temp)
        for rel in ARTIFACTS:
            target = work / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(git(root, "show", f"{base}:{rel}"))
        for rel in scripts:
            target = work / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(root / rel, target)
        env = {"PATH": os.environ.get("PATH", ""), "LC_ALL": "C", "PYTHONHASHSEED": "0",
               "PYTHONDONTWRITEBYTECODE": "1"}
        for rel in order:
            done = subprocess.run([sys.executable, "-I", rel], cwd=work, env=env,
                                  capture_output=True, text=True, timeout=SCRIPT_TIMEOUT, check=False)
            if done.returncode != 0:
                raise Unprovable(f"{rel} exited {done.returncode}: {(done.stderr or done.stdout).strip()[:300]}")
        return {rel: (work / rel).read_bytes() for rel in ARTIFACTS}


def verify(root: pathlib.Path, base: str) -> str:
    head = {rel: (root / rel).read_bytes() for rel in ARTIFACTS}
    original = {rel: git(root, "show", f"{base}:{rel}") for rel in ARTIFACTS}
    scripts = changed_scripts(root, base)
    if head == original and not scripts:
        return "unchanged: the artifacts equal the base"
    if not scripts:
        changed = [rel for rel in ARTIFACTS if head[rel] != original[rel]]
        raise Unprovable("artifact changed with no patch script in the change: " + ", ".join(changed))
    if len(scripts) > MAX_SCRIPTS:
        raise Unprovable(f"{len(scripts)} patch scripts changed; at most {MAX_SCRIPTS} can be replayed")
    failures = []
    for order in itertools.permutations(scripts):
        try:
            result = replay(root, base, scripts, order)
        except Unprovable as error:
            failures.append(str(error))
            continue
        if result == head:
            return "replayed: " + " then ".join(order)
        failures.append("replay of " + " then ".join(order) + " differs in " +
                        ", ".join(rel for rel in ARTIFACTS if result[rel] != head[rel]))
    raise Unprovable("; ".join(failures[:3]))


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--base", required=True)
    parser.add_argument("--root", default=str(pathlib.Path(__file__).resolve().parents[2]))
    args = parser.parse_args(argv)
    try:
        print("materialized replay " + verify(pathlib.Path(args.root).resolve(), args.base))
    except (Unprovable, subprocess.TimeoutExpired, OSError) as error:
        print(f"materialized replay FAILED: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
