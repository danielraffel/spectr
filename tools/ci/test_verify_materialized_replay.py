#!/usr/bin/env python3
"""Positive and planted-negative controls for the materialized replay proof."""
from __future__ import annotations

import pathlib
import subprocess
import sys
import tempfile
import textwrap
import unittest

HERE = pathlib.Path(__file__).resolve().parent
VERIFIER = HERE / "verify_materialized_replay.py"
JSON_REL = "native-ui/materialized/materialized-document.runtime.json"
JS_REL = "native-ui/materialized/runtime.js"

PATCH = textwrap.dedent('''
    import os, sys
    ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    D = os.path.join(ROOT, "native-ui", "materialized")
    for name, old, new in (("materialized-document.runtime.json", "alpha", "beta"),
                           ("runtime.js", "one", "two")):
        path = os.path.join(D, name)
        text = open(path, encoding="utf-8").read()
        if old in text:
            open(path, "w", encoding="utf-8").write(text.replace(old, new))
''')
PATCH_REL = "tools/patch_materialized_toy.py"
SECOND_REL = "tools/patch_materialized_second.py"


def git(root, *args):
    subprocess.run(["git", "-C", str(root), "-c", "user.name=t", "-c", "user.email=t@example.invalid",
                    *args], check=True, capture_output=True)


class ReplayProof(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="spectr-replay-test-")
        self.addCleanup(temp.cleanup)
        self.root = pathlib.Path(temp.name)
        git(self.root, "init", "-q")
        self.write(JSON_REL, '{"a":"alpha"}')
        self.write(JS_REL, "var x = 'one';")
        git(self.root, "add", "-A")
        git(self.root, "commit", "-q", "-m", "base")
        git(self.root, "tag", "base")

    def write(self, rel, text):
        path = self.root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def commit(self):
        git(self.root, "add", "-A")
        git(self.root, "commit", "-q", "-m", "head")

    def run_verifier(self):
        return subprocess.run([sys.executable, str(VERIFIER), "--root", str(self.root), "--base", "base"],
                              capture_output=True, text=True, check=False)

    def test_unchanged_artifacts_pass(self):
        self.write("docs/x.md", "x")
        self.commit()
        done = self.run_verifier()
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertIn("unchanged", done.stdout)

    def test_artifacts_equal_to_the_script_replay_pass(self):
        self.write(PATCH_REL, PATCH)
        self.write(JSON_REL, '{"a":"beta"}')
        self.write(JS_REL, "var x = 'two';")
        self.commit()
        done = self.run_verifier()
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertIn("replayed", done.stdout)

    def test_a_hand_edit_with_no_script_fails(self):
        self.write(JSON_REL, '{"a":"beta"}')
        self.commit()
        done = self.run_verifier()
        self.assertEqual(done.returncode, 1)
        self.assertIn("no patch script", done.stderr)

    def test_an_extra_hand_edit_beyond_the_script_fails(self):
        self.write(PATCH_REL, PATCH)
        self.write(JSON_REL, '{"a":"beta","smuggled":"payload"}')
        self.write(JS_REL, "var x = 'two';")
        self.commit()
        done = self.run_verifier()
        self.assertEqual(done.returncode, 1)
        self.assertIn("differs", done.stderr)

    def test_a_script_that_does_not_produce_the_artifact_fails(self):
        self.write(PATCH_REL, PATCH)
        self.write(JSON_REL, '{"a":"beta"}')   # runtime.js left as in the base
        self.commit()
        done = self.run_verifier()
        self.assertEqual(done.returncode, 1)

    def test_a_failing_script_fails(self):
        self.write(PATCH_REL, "import sys\nsys.exit(1)\n")
        self.write(JSON_REL, '{"a":"beta"}')
        self.commit()
        self.assertEqual(self.run_verifier().returncode, 1)

    def test_an_order_dependent_pair_is_replayed_in_the_order_that_matches(self):
        self.write(PATCH_REL, PATCH)
        second = PATCH.replace('"alpha", "beta"', '"beta", "gamma"').replace('"one", "two"', '"two", "three"')
        self.write(SECOND_REL, second)
        self.write(JSON_REL, '{"a":"gamma"}')
        self.write(JS_REL, "var x = 'three';")
        self.commit()
        done = self.run_verifier()
        self.assertEqual(done.returncode, 0, done.stderr)

    def test_a_script_outside_the_patch_name_pattern_is_not_run(self):
        self.write("tools/other_patch.py", PATCH)
        self.write(JSON_REL, '{"a":"beta"}')
        self.write(JS_REL, "var x = 'two';")
        self.commit()
        self.assertEqual(self.run_verifier().returncode, 1)

    def test_an_unknown_base_fails_closed(self):
        done = subprocess.run([sys.executable, str(VERIFIER), "--root", str(self.root), "--base", "0" * 40],
                              capture_output=True, text=True, check=False)
        self.assertEqual(done.returncode, 1)


if __name__ == "__main__":
    unittest.main()
