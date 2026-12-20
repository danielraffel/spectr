#!/usr/bin/env python3
"""Verify the exact Pulp checkout used by the release recipe."""
from __future__ import annotations

import argparse
from pathlib import Path
import os
import subprocess


def git(root: Path, *args: str) -> str:
    return subprocess.check_output(
        ["git", "-C", str(root), *args], text=True, stderr=subprocess.STDOUT
    ).strip()


def verify_recipe(root: Path, ref: str, expected_sha: str) -> None:
    actual_sha = git(root, "rev-parse", "HEAD")
    if actual_sha != expected_sha:
        raise SystemExit(
            f"Pulp recipe checkout mismatch: expected {expected_sha}, got {actual_sha}"
        )
    # Resolve only the fully qualified tag namespace.  An unqualified
    # revision lets a same-named branch satisfy the check when the release tag
    # is absent, which would make the recipe identity depend on ref lookup
    # order rather than the reviewed tag.
    tag_sha = git(root, "rev-parse", "--verify", f"refs/tags/{ref}^{{commit}}")
    if tag_sha != expected_sha:
        raise SystemExit(
            f"Pulp recipe tag mismatch: {ref} resolves to {tag_sha}, expected {expected_sha}"
        )
    recipe = root / "tools/scripts/build_combined_installer.sh"
    if not recipe.is_file() or not os.access(recipe, os.X_OK):
        raise SystemExit(f"Pulp recipe is not executable: {recipe}")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--ref", required=True)
    parser.add_argument("--sha", required=True)
    args = parser.parse_args()
    verify_recipe(args.root, args.ref, args.sha)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
