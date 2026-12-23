#!/usr/bin/env python3
"""Static, non-dispatching checks for Spectr's local-first acceptance lane."""
from functools import lru_cache
from pathlib import Path
import json, os, re, shlex, subprocess, sys, tempfile, tomllib
from validate_release_sdk import (cmake_bool, feature_mismatches, missing_targets,
                                  tracking_gpu_provenance_is_safe, ui_mode_problems,
                                  vellum_editor_problems)
from cmake_parse_check import scan as cmake_scan, PLANTS as CMAKE_PLANTS

ROOT = Path(__file__).resolve().parents[2]
CMAKE_LISTS_TEXT = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
workflow = (ROOT / ".github/workflows/m5-product-acceptance.yml").read_text()
# The focused-behavior step no longer carries its patterns inline. A
# `ctest -R '(a|b|c)'` alternation hides a dead alternative -- ctest runs the
# rest and exits 0 -- and three of them WERE dead, so 12 registered tests never
# ran. The list is data now (tools/ci/acceptance-ctest-patterns.txt), a gate
# asserts every entry matches a registered test, and the same file emits the
# regex ctest is handed. Read the patterns from the file, and require the
# workflow to consume them through that gate rather than by hand.
acceptance_patterns_path = ROOT / "tools/ci/acceptance-ctest-patterns.txt"
acceptance_patterns = [
    line.strip()
    for line in acceptance_patterns_path.read_text().splitlines()
    if line.strip() and not line.strip().startswith("#")
] if acceptance_patterns_path.exists() else []
headless_focused_regex = "|".join(acceptance_patterns)
editor_enabled_artifact = re.search(
    r"env CI=0 PULP_DISABLE_PLUGIN_EDITOR=0 PULP_HEADLESS=0 PULP_TEST_MODE=0[ \t]*\\\r?\n"
    r"[ \t]+ctest --test-dir[^\n]*[ \t]*\\\r?\n"
    r"[ \t]+-R '\^Pulp host loads'", workflow)
# Command lines only: the workflow's own comments discuss `--parallel` and
# `-j` in prose, and a check that cannot tell a comment from a command would
# fail on the sentence explaining why the bound exists.
workflow_commands = "\n".join(
    line for line in workflow.splitlines()
    if not line.lstrip().startswith("#"))
release_workflow = (ROOT / ".github/workflows/release.yml").read_text()
intel_backfill_workflow = (ROOT / ".github/workflows/release-intel-backfill.yml").read_text()


@lru_cache
def parsed_workflow(text):
    """Parse workflow configuration as YAML."""
    return json.loads(subprocess.check_output(
        ["ruby", "-ryaml", "-rjson", "-e", "puts JSON.generate(YAML.safe_load(STDIN.read))"],
        input=text, text=True,
    ))


def release_steps(text):
    return parsed_workflow(text)["jobs"]["publish"]["steps"]


def release_route(text, job):
    config = parsed_workflow(text)["jobs"][job]
    return config["runs-on"], config.get("if", "")


def workflow_step(text, name):
    return next((step.get("run", "") for step in release_steps(text)
                 if step.get("name") == name and "if" not in step
                 and not step.get("continue-on-error", False)), "")


def release_checkout_guard_cases():
    name = "Validate the dispatched release workflow checkout"
    steps = release_steps(release_workflow)
    if not any(first.get("name") == name
               and second.get("name") == "Check out the pinned Pulp installer recipe"
               for first, second in zip(steps, steps[1:])):
        return False
    guard = workflow_step(release_workflow, name)
    if not guard:
        return False
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "CMakeLists.txt").write_text("project(Spectr VERSION 1.2.3)\n")
        git = root / "git"
        git.write_text("""#!/bin/bash
case "$1" in
    rev-parse) echo fixture-head ;;
    status) exit "${FIXTURE_STATUS:-0}" ;;
    *) exit 2 ;;
esac
""")
        git.chmod(0o755)

        def run(ref, status="0", head="fixture-head"):
            env = dict(os.environ, PATH=f"{root}:{os.environ['PATH']}", GITHUB_REF=ref,
                       GITHUB_SHA=head, FIXTURE_STATUS=status, GITHUB_REF_NAME="release/v1.2.3")
            return subprocess.run(["bash", "-c", guard], cwd=root, env=env,
                                  capture_output=True, text=True).returncode

        branch = "refs/heads/release/v1.2.3"
        return (run(branch) == 0 and run("refs/tags/release/v1.2.3") != 0
                and run(branch, status="1") != 0 and run(branch, head="other-head") != 0)


def has_recipe_verifier(text):
    run = workflow_step(text, "Check out the pinned Pulp installer recipe")
    return bool(re.search(
        r'(?m)^python3 "\$GITHUB_WORKSPACE/tools/ci/verify_pulp_recipe\.py" \\$'
        r'\n\s+--root "\$pulp_root" --ref "\$PULP_ROOT_REF" --sha "\$PULP_ROOT_SHA"$',
        run,
    ))


def sdk_pin_cases():
    validator = ROOT / "tools/ci/validate_release_sdk.py"
    release_pin = ROOT / "tools/ci/pulp-sdk-release.json"
    legacy_pin = ROOT / "tools/ci/pulp-sdk-legacy-test.json"

    def check(path):
        return subprocess.run([sys.executable, str(validator), "--pin", str(path), "--pin-only"],
                              capture_output=True, text=True)

    for path in (release_pin, legacy_pin if legacy_pin.exists() else release_pin):
        result = check(path)
        if result.returncode or json.loads(result.stdout) != json.loads(path.read_text()):
            return False

    pin = json.loads(release_pin.read_text())
    with tempfile.TemporaryDirectory() as directory:
        fixture = Path(directory) / "pin.json"
        for field, value in (
            ("asset", "../pulp-sdk-darwin-arm64.tar.gz"),
            ("asset_sha256", "bad digest"),
            ("platform", "linux-arm64"),
            ("release_tag", "v1.2.3/extra"),
            ("source_git_sha", pin["source_git_sha"] + "\nPULP_SDK_SHA=other"),
        ):
            fixture.write_text(json.dumps({**pin, field: value}))
            result = check(fixture)
            if result.returncode == 0 or result.stdout or f"invalid SDK pin field: {field}" not in result.stderr:
                return False
    return True


def tracking_gpu_provenance_cases():
    good = {"gpu_audio": {"capabilities": {"shared_convolver": True,
                                             "shared_provider": True,
                                             "exact_provider_proof": False}},
            "ui_from_vellum": True}
    cases = [tracking_gpu_provenance_is_safe(good)]
    for key in ("shared_convolver", "shared_provider"):
        bad = json.loads(json.dumps(good))
        bad["gpu_audio"]["capabilities"][key] = False
        cases.append(not tracking_gpu_provenance_is_safe(bad))
    bad = json.loads(json.dumps(good))
    bad["ui_from_vellum"] = False
    cases.append(not tracking_gpu_provenance_is_safe(bad))
    return all(cases)


def legacy_sdk_validation_call_shape_is_allowed():
    validator = (ROOT / "tools/ci/validate_release_sdk.py").read_text()
    return ("if args.require_vellum_editor and not tracking_gpu_provenance_is_safe(provenance):" in validator
            and "if args.require_vellum_editor and (config is None" in validator
            and "--require-vellum-editor" in release_workflow)


def release_source_selection_cases():
    script = workflow_step(release_workflow, "Select the exact tagged product source")
    with tempfile.TemporaryDirectory() as directory:
        scratch = Path(directory)
        root = scratch / "release checkout"
        root.mkdir()

        def git(*args):
            return subprocess.check_output(["git", "-C", str(root), *args], text=True).strip()

        git("init", "-q")
        git("config", "user.name", "Spectr fixture")
        git("config", "user.email", "test@example.com")
        git("remote", "add", "origin", str(root))
        (root / "tools/ci").mkdir(parents=True)
        (root / "tools/ship").mkdir()
        (root / "tools/ci/validate_release_sdk.py").touch()
        (root / "tools/ship/publish.py").touch()
        (root / "CMakeLists.txt").write_text("project(Spectr VERSION 1.2.3)\n")
        pin = {"release_tag": "v1.2.3", "source_git_sha": "a" * 40}
        (root / "tools/ci/pulp-sdk-release.json").write_text(json.dumps(pin))
        (root / "notes.md").write_text("Reviewed notes\n")
        outside = scratch / "outside.md"
        outside.write_text("Outside the release checkout\n")
        (root / "linked.md").symlink_to(outside)
        git("add", ".")
        git("commit", "-qm", "product")
        product = git("rev-parse", "HEAD")
        git("tag", "-a", "v1.2.3", "-m", "fixture release")
        git("commit", "--allow-empty", "-qm", "release workflow")
        workflow_head = git("rev-parse", "HEAD")
        fake_gh = scratch / "gh"
        fake_gh.write_text('#!/bin/bash\nprintf "%s\\n" "$FIXTURE_API_SHA"\n')
        fake_gh.chmod(0o755)

        def run(notes, api_sha):
            git("checkout", "-q", "--detach", workflow_head)
            env = dict(os.environ, PATH=f"{scratch}:{os.environ['PATH']}",
                       GITHUB_SHA=workflow_head, RELEASE_NOTES_FILE=notes,
                       FIXTURE_API_SHA=api_sha, RUNNER_TEMP=str(scratch),
                       GITHUB_RUN_ID="fixture", GITHUB_ENV=str(scratch / "env"),
                       GITHUB_OUTPUT=str(scratch / "output"),
                       PULP_ROOT_REF=pin["release_tag"], PULP_ROOT_SHA=pin["source_git_sha"])
            return subprocess.run(["bash", "-c", script], cwd=root, env=env,
                                  capture_output=True, text=True)

        accepted = run("notes.md", product)
        staged = (scratch / "spectr-release-notes-fixture.md").read_text()
        escaped = run(str(outside), product)
        linked = run("linked.md", product)
        mismatch = run("notes.md", workflow_head)
        return (accepted.returncode == 0 and staged == "Reviewed notes\n"
                and escaped.returncode != 0 and "repository-relative" in escaped.stderr
                and linked.returncode != 0 and "tracked regular file" in linked.stderr
                and mismatch.returncode != 0 and "differs from its API commit" in mismatch.stderr)


def recipe_verifier_rejects_mismatch():
    """HEAD and tag mismatches fail independently before recipe execution."""
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        recipe = root / "tools/scripts/build_combined_installer.sh"
        recipe.parent.mkdir(parents=True)
        marker = root / "recipe-ran"
        recipe.write_text(f"#!/bin/sh\ntouch {shlex.quote(str(marker))}\n")
        recipe.chmod(0o755)
        subprocess.run(["git", "-C", str(root), "init", "-q"], check=True)
        subprocess.run(["git", "-C", str(root), "config", "user.email", "test@example.com"], check=True)
        subprocess.run(["git", "-C", str(root), "config", "user.name", "Test"], check=True)
        subprocess.run(["git", "-C", str(root), "add", "."], check=True)
        subprocess.run(["git", "-C", str(root), "commit", "-qm", "fixture"], check=True)
        tagged_sha = subprocess.check_output(
            ["git", "-C", str(root), "rev-parse", "HEAD"], text=True
        ).strip()
        subprocess.run(["git", "-C", str(root), "tag", "v-fixture", tagged_sha], check=True)

        def run(expected_sha):
            marker.unlink(missing_ok=True)
            runner = root / "run-recipe.sh"
            runner.write_text(
                f"#!/bin/sh\npython3 {shlex.quote(str(ROOT / 'tools/ci/verify_pulp_recipe.py'))} "
                f"--root {shlex.quote(str(root))} --ref v-fixture --sha {expected_sha} || exit $?\n"
                f"{shlex.quote(str(recipe))}\n"
            )
            runner.chmod(0o755)
            result = subprocess.run([str(runner)], capture_output=True, text=True)
            return result, marker.exists()

        # The checkout HEAD differs while the reviewed tag still matches.
        (root / "head-mismatch.txt").write_text("head mismatch\n")
        subprocess.run(["git", "-C", str(root), "add", "."], check=True)
        subprocess.run(["git", "-C", str(root), "commit", "-qm", "head mismatch"], check=True)
        head_mismatch, head_ran = run(tagged_sha)

        # The checkout HEAD matches while the tag resolves to another commit.
        subprocess.run(["git", "-C", str(root), "checkout", "-q", tagged_sha, "--", "."], check=True)
        subprocess.run(["git", "-C", str(root), "checkout", "-q", tagged_sha], check=True)
        (root / "tag-mismatch.txt").write_text("tag mismatch\n")
        subprocess.run(["git", "-C", str(root), "add", "."], check=True)
        subprocess.run(["git", "-C", str(root), "commit", "-qm", "tag mismatch"], check=True)
        other_sha = subprocess.check_output(
            ["git", "-C", str(root), "rev-parse", "HEAD"], text=True
        ).strip()
        subprocess.run(["git", "-C", str(root), "tag", "-f", "v-fixture", other_sha], check=True)
        subprocess.run(["git", "-C", str(root), "checkout", "-q", tagged_sha], check=True)
        tag_mismatch, tag_ran = run(tagged_sha)
        return (
            head_mismatch.returncode != 0
            and "checkout mismatch" in head_mismatch.stderr
            and not head_ran
            and tag_mismatch.returncode != 0
            and "tag mismatch" in tag_mismatch.stderr
            and not tag_ran
        )


def recipe_verifier_tag_cases():
    """Exercise good tags and reject a same-named branch without a tag."""
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        recipe = root / "tools/scripts/build_combined_installer.sh"
        recipe.parent.mkdir(parents=True)
        recipe.write_text("#!/bin/sh\nexit 0\n")
        recipe.chmod(0o755)
        for args in (("init", "-q"),):
            subprocess.run(["git", "-C", str(root), *args], check=True)
        subprocess.run(["git", "-C", str(root), "config", "user.email", "test@example.com"], check=True)
        subprocess.run(["git", "-C", str(root), "config", "user.name", "Test"], check=True)
        subprocess.run(["git", "-C", str(root), "add", "."], check=True)
        subprocess.run(["git", "-C", str(root), "commit", "-qm", "fixture"], check=True)
        actual = subprocess.check_output(
            ["git", "-C", str(root), "rev-parse", "HEAD"], text=True
        ).strip()
        subprocess.run(["git", "-C", str(root), "tag", "v-light"], check=True)
        subprocess.run(["git", "-C", str(root), "tag", "-a", "v-annotated", "-m", "fixture"], check=True)
        verifier = ROOT / "tools/ci/verify_pulp_recipe.py"

        def run(ref, sha=actual):
            return subprocess.run(
                [sys.executable, str(verifier), "--root", str(root), "--ref", ref, "--sha", sha],
                capture_output=True, text=True,
            )

        good_light = run("v-light").returncode == 0
        good_annotated = run("v-annotated").returncode == 0
        subprocess.run(["git", "-C", str(root), "checkout", "-qb", "refs/tags/v-missing"], check=True)
        missing_tag = run("v-missing").returncode != 0
        return good_light and good_annotated and missing_tag


def enables_aax(text):
    """Whether any command line in `text` opts a build into AAX."""
    commands = "\n".join(
        line for line in text.splitlines() if not line.lstrip().startswith("#"))
    return bool(re.search(r"PULP_ENABLE_AAX=(ON|1|TRUE|YES)|PULP_AAX_SDK_DIR=",
                          commands, re.IGNORECASE))

EXEMPT_FROM_SCOPE_GATE = (
    "Gate - shared runner caches deny writes",
    "Check out exact admitted Spectr head",
    "Scope - classify the change",
)


def scope_gate_violations(text):
    """Names of steps whose scope guard is wrong.

    Two different mistakes, reported together. A heavy step missing the guard
    only wastes a build on a docs-only PR. The checkout or the scope step
    CARRYING the guard is the dangerous one: the job could then never classify
    anything, and every PR would skip the gate it is supposed to enforce.
    """
    steps = re.findall(
        r"(?m)^      - name: (.+?)\s*$\n((?:        .*\n|\n)*)", text)
    bad = []
    for name, body in steps:
        guarded = "if: steps.scope.outputs.docs_only != 'true'" in body
        exempt = name in EXEMPT_FROM_SCOPE_GATE
        if exempt and guarded:
            bad.append(f"{name} (must NOT be gated)")
        elif not exempt and not guarded:
            bad.append(f"{name} (missing scope guard)")
    return bad


config_text = (ROOT / ".shipyard/config.toml").read_text()
config = tomllib.loads(config_text)
pin = json.loads((ROOT / "tools/ci/pulp-sdk-release.json").read_text())
cmake = (ROOT / "CMakeLists.txt").read_text()
package = (ROOT / "package.sh").read_text()

def generated_path_declaration_is_live(config_value=None, workflow_text=None):
    """Validate declarations when present, while allowing the gate to land first."""
    review = config if config_value is None else config_value
    current_workflow = workflow if workflow_text is None else workflow_text
    declared = review.get("review", {}).get("generated_paths", [])
    required = set(review.get("governance", {}).get("required_status_checks", []))
    if not declared:
        return True
    for item in declared:
        if set(item) != {"path", "proof_check", "proof_step", "proof_inputs"}:
            return False
        if item["proof_check"] not in required or not (ROOT / item["path"]).is_file():
            return False
        if not item["proof_inputs"] or not all((ROOT / rel).is_file() for rel in item["proof_inputs"]):
            return False
        match = re.search(r"(?m)^      - name: " + re.escape(item["proof_step"]) + r"\s*$\n((?:        .*\n|\n)*)",
                          current_workflow)
        if not match or "if: steps.scope.outputs.docs_only != 'true'" not in match.group(1):
            return False
        if "tools/ci/verify_materialized_replay.py" not in match.group(1):
            return False
    return True


def replay_declaration_fixture():
    item = {
        "path": "native-ui/materialized/runtime.js",
        "proof_check": "Spectr M5 product-acceptance gate",
        "proof_step": "Gate - materialized artifact replay proof",
        "proof_inputs": ["tools/ci/verify_materialized_replay.py"],
    }
    fixture = {"review": {"generated_paths": [item]},
               "governance": {"required_status_checks": [item["proof_check"]]}}
    return fixture, item


checks = {
    "exact name": "name: Spectr M5 Product Acceptance" in workflow,
    "no generated-path declarations are valid before the data half lands":
        generated_path_declaration_is_live(),
    "a generated-path declaration with the replay step is valid":
        generated_path_declaration_is_live(replay_declaration_fixture()[0]),
    "a generated-path declaration without the replay step is rejected":
        not generated_path_declaration_is_live(
            replay_declaration_fixture()[0],
            workflow.replace("Gate - materialized artifact replay proof", "Gate - missing replay proof")),
    # The gate runs on demand and on a PR into main -- and on nothing else. A
    # push or schedule trigger would put an unattended 120-minute build on a
    # SHARED self-hosted Mac with no PR to bound it, which is what "manual
    # only" was originally protecting against; a path-filtered pull_request is
    # not that, and without it this repo's one automated check never fires.
    "dispatch and PR only": ("workflow_dispatch:" in workflow
                             and not re.search(r"(?m)^  (push|schedule):", workflow)),
    "PR trigger targets main": bool(re.search(
        r"(?m)^  pull_request:\n(?:.*\n)*?    branches: \[main\]", workflow)),
    # The trigger must carry NO path filter. A workflow skipped by a trigger
    # filter creates no check run at all, so the moment this gate is a required
    # check a docs-only PR waits forever on a status that can never arrive --
    # measured here before the change: PR #94 was docs-only and produced zero
    # check runs, and 4 of the last 113 merges into main were docs-only. Scope
    # is decided inside the job instead, which also keeps ONE source of truth
    # for the check name; a second workflow posting the same name would split
    # it and reintroduce the same class of failure.
    "PR trigger carries no path filter": not re.search(
        r"(?m)^    paths(-ignore)?:", workflow),
    "job classifies scope itself": bool(re.search(
        r"(?m)^      - name: Scope - classify the change\n        id: scope\n",
        workflow)),
    "scope classifier is present": (
        ROOT / "tools/ci/classify_change_scope.py").is_file(),
    # The classifier decides whether an expensive gate is skipped, so it has to
    # be able to return BOTH verdicts. Its own selftest asserts that, and this
    # runs it rather than trusting that it exists.
    "scope classifier can pass and fail": subprocess.run(
        [sys.executable, str(ROOT / "tools/ci/classify_change_scope.py"),
         "--selftest"], capture_output=True).returncode == 0,
    "every product step is scope-gated": not scope_gate_violations(workflow),
    "PR pushes collapse to one run": (
        "cancel-in-progress: ${{ github.event_name == 'pull_request' }}" in workflow),
    # Fork PRs never reach the self-hosted lane. The skipped job is
    # renamed so the required check stays unreported (a skipped job would read
    # as passing); a same-repo PR or dispatch keeps the exact required name.
    "fork PRs are skipped": (
        "    if: ${{ github.event_name != 'pull_request' || "
        "github.event.pull_request.head.repo.full_name == github.repository }}\n" in workflow),
    "required check name kept off fork PRs": (
        "    name: ${{ (github.event_name == 'pull_request' && "
        "github.event.pull_request.head.repo.full_name != github.repository) && "
        "'Spectr M5 product-acceptance gate (fork PR, not run)' || "
        "'Spectr M5 product-acceptance gate' }}\n" in workflow
        and config["governance"]["required_status_checks"] == ["Spectr M5 product-acceptance gate"]),
    "exact labels": "runs-on: [self-hosted, macOS, ARM64, spectr-build, spectr-build-vm, spectr-gate-fast]" in workflow,
    # The native release runner advertises no acceptance or guest labels.
    "release workflows require the native signing runner and a protected release branch": (
        all(labels == ["self-hosted", "macOS", "ARM64", "spectr-release"]
            and condition == (
                "github.repository == 'danielraffel/spectr' && github.ref_protected"
                " && startsWith(github.ref, 'refs/heads/release/v')"
            )
            for labels, condition in (
                release_route(release_workflow, "publish"),
                release_route(intel_backfill_workflow, "backfill"),
            ))
    ),
    # GitHub's macOS images still provide Bash 3.2.  Bash 4-only lowercase
    # parameter expansion (`${VAR,,}`) aborts the release before any artifact
    # is built, so keep the boolean normalization portable.
    "release workflow is Bash 3.2 compatible": (
        "${INCLUDE_LINUX,,}" not in release_workflow
        and "include_linux=$(printf '%s' \"$INCLUDE_LINUX\" | tr '[:upper:]' '[:lower:]')"
        in release_workflow
    ),
    "no hosted label": not re.search(r"runs-on:.*(macos-|ubuntu-|windows-)", workflow, re.I),
    # `runner_provider` MUST be declared, and MUST be inert. Those are two
    # separate requirements and this repo has been burned by the first.
    #
    # Declared: Shipyard's cloud backend unconditionally appends
    # `-f runner_provider=<cloud.provider>` to `gh workflow run` without first
    # asking the workflow which inputs it accepts. Undeclared, GitHub answers
    # HTTP 422 "Unexpected inputs provided" and creates no run at all --
    # and Shipyard stores that dispatch rejection as evidence {"mac": "fail"},
    # so a gate that never ran is indistinguishable from one that failed, and
    # `shipyard auto-merge` refuses the PR forever. This check previously read
    # `"runner_provider" not in workflow`, which forbade the only fix.
    #
    # Inert: the reason that ban existed is still real -- nothing dispatched
    # from outside may steer this job off the self-hosted spectr-gate-* pool.
    # That invariant is now asserted directly rather than by banning a
    # substring: no workflow input may be READ anywhere, so none can route.
    # `runner_selector` and `runner_overrides` stay undeclared on purpose --
    # Shipyard's input-aware dispatch path sends only inputs a workflow
    # declares, so leaving them out is what keeps a selector from ever being
    # sent.
    "runner_provider input is declared": bool(re.search(
        r"(?m)^  workflow_dispatch:\n    inputs:\n(?:.*\n)*?      runner_provider:\n",
        workflow)),
    "runner_provider input is optional": bool(re.search(
        r"(?m)^      runner_provider:\n(?:        .*\n)*?        required: false\n",
        workflow)),
    "no selector input": ("runner_selector" not in workflow
                          and "runner_overrides" not in workflow),
    # Command lines only: the comment above the input explains the 422 in
    # prose, and a check that cannot tell a comment from a command would read
    # that explanation as the thing it forbids.
    "no dispatch input can route anything": (
        "inputs." not in workflow_commands
        and not re.search(r"runs-on:.*\$\{\{", workflow)),
    "clean temp": "$RUNNER_TEMP/spectr-product-acceptance-" in workflow,
    "Release": "-DCMAKE_BUILD_TYPE=Release" in workflow,
    "provenance": ("validate_release_sdk.py" in workflow
                   and "SPECTR_EXPECTED_PULP_SDK_SHA" in workflow
                   and '-DSPECTR_EXPECTED_PRODUCT_GIT_SHA="$GITHUB_SHA"' in workflow
                   and '--product-sha "$GITHUB_SHA"' in workflow),
    "focused tests": ("ctest --test-dir" in workflow
                      and '-R "$SPECTR_ACCEPTANCE_CTEST_REGEX"' in workflow
                      and "^every native dropdown" in headless_focused_regex
                      and "^remaining native modal" in headless_focused_regex
                      and "^native settings" in headless_focused_regex
                      and "^editor resize" in headless_focused_regex),
    # The pattern list is only load-bearing if something proves each entry
    # still matches a test, and if the list that is asserted is the list that
    # runs. Both halves are required so neither can quietly drop out.
    "every focused pattern is proved live": (
        "tools/ci/ctest_pattern_gate.py" in workflow
        and "--patterns tools/ci/acceptance-ctest-patterns.txt" in workflow
        and "--emit-regex" in workflow
        and "SPECTR_ACCEPTANCE_CTEST_REGEX=$regex" in workflow),
    # The two detectors that shipped dead did so because nothing ran them. The
    # fixture self-test is cheap (seconds, no build) and must stay BLOCKING and
    # ahead of the build, so a rotted detector fails fast instead of passing
    # vacuously for months.
    "detector suite self-test is a blocking gate": (
        "python3 tools/ci/detector_selftest.py" in workflow
        and workflow.index("tools/ci/detector_selftest.py")
        < workflow.index("cmake -S ")),
    # The ctest pattern gate is the mirror case: it must run AFTER the build,
    # because catch_discover_tests registers Catch2 cases in a POST_BUILD step.
    # Run earlier, the ctest list holds only statically-registered tests and
    # nearly every pattern reports zero matches -- indistinguishable from a
    # genuinely rotted pattern, which is exactly what the gate exists to catch.
    "ctest pattern gate runs after the build": (
        "tools/ci/ctest_pattern_gate.py" in workflow
        and workflow.index("cmake --build ")
        < workflow.index("tools/ci/ctest_pattern_gate.py")),
    # Every build in this workflow takes a bounded SHARE of the runner, never
    # the whole machine. The job runs on a shared self-hosted Mac that also
    # carries Pulp's required `macos` gate, and a bare `--parallel` (unbounded
    # `make -j`) starves it. build_parallelism_guard.py cannot catch this --
    # it deliberately does not scan .github/workflows/**, because `runs-on`
    # resolves dynamically -- so the assertion has to live here.
    #
    # Stated over the whole file rather than over one line, so a NEW build step
    # cannot land unbounded: every `--parallel` must be followed by a literal
    # count, and no job count may expand to the host's core count.
    "every build takes a bounded share": (
        not re.search(r"--parallel(?!\s+\d)", workflow_commands)
        and not re.search(r"-j\s*\$", workflow_commands)
        and not re.search(
            r"\$\(\s*(?:sysctl\s+-n\s+hw\.(?:ncpu|physicalcpu)"
            r"|nproc|getconf\s+_NPROCESSORS_ONLN)\s*\)", workflow_commands)),
    # A SKIP is never a PASS. The native editor capture must not be allowed to
    # report "Not Run" as green for any reason, tracked blocker included.
    "native capture tolerates no skip": (
        "<skipped" in workflow
        and "::warning::Spectr-native-shot SKIPPED" not in workflow),
    "editor-enabled artifact host gate": (
        bool(editor_enabled_artifact)
        and "Pulp host loads" not in headless_focused_regex),
    "stable AUv2 registrar validation": (
        "killall -KILL AudioComponentRegistrar" in workflow
        and "sleep 5" in workflow
        and "for attempt in 1 2" in workflow
        and "auval -v aufx Spec Pulp" in workflow),
    "PKG": ("pkgbuild --root" in workflow
            and 'ditto "$SPECTR_BUILD_DIR/Spectr.app"' in workflow
            and 'CMAKE_PROJECT_VERSION:STATIC=' in workflow
            and 'project_version" --install-location /' in workflow
            and "--version 1.0.0" not in workflow
            and "actions/upload-artifact@ea165f8d65b6e75b540449e92b4886f43607fa02" in workflow
            and all(pattern in workflow for pattern in (
                r"^(\./)?Applications/Spectr\.app/",
                r"^(\./)?Library/Audio/Plug-Ins/Components/Spectr\.component/",
                r"^(\./)?Library/Audio/Plug-Ins/VST3/Spectr\.vst3/",
                r"^(\./)?Library/Audio/Plug-Ins/CLAP/Spectr\.clap/",
            ))),
    "Shipyard workflow": config["cloud"]["default_workflow"] == "m5-product-acceptance",
    "no Namespace": "namespace" not in config_text.lower(),
    "no warm path": "$HOME/Code/pulp-sdk" not in config_text and "-B build" not in config_text,
    "release SHA": bool(re.fullmatch(r"[0-9a-f]{40}", pin["source_git_sha"])),
    "SDK pin reader accepts configured pins and rejects malformed fields": sdk_pin_cases(),
    "Tracking GPU provenance rejects disabled capability fixtures": tracking_gpu_provenance_cases(),
    "Legacy SDK validation remains allowed without Vellum provenance": legacy_sdk_validation_call_shape_is_allowed(),
    "asset digest": bool(re.fullmatch(r"[0-9a-f]{64}", pin["asset_sha256"])),
    "release recipe ref and commit come from the validated SDK pin": all(
        term in workflow_step(release_workflow, "Check out the pinned Pulp installer recipe")
        for term in ('--pin tools/ci/pulp-sdk-release.json --pin-only',
                     'PULP_ROOT_REF=$(jq -er .release_tag <<< "$validated")',
                     'PULP_ROOT_SHA=$(jq -er .source_git_sha <<< "$validated")')),
    "workflow checkout guard rejects tag dispatch, wrong HEAD and failed git status":
        release_checkout_guard_cases(),
    "tagged product pin must match the verified recipe pin": all(
        term in workflow_step(release_workflow, "Select the exact tagged product source")
        for term in ('json.loads', "'PULP_ROOT_REF'", "'PULP_ROOT_SHA'",
                     're.fullmatch(pattern, value)', 'value != os.environ[env]')),
    "release verifies the recipe after checking out the exact commit":
        has_recipe_verifier(release_workflow)
        and workflow_step(release_workflow, "Check out the pinned Pulp installer recipe")
        .index('git -C "$pulp_root" checkout --detach "$PULP_ROOT_SHA"')
        < workflow_step(release_workflow, "Check out the pinned Pulp installer recipe")
        .index('verify_pulp_recipe.py'),
    "release source rejects external notes and a mismatched fetched tag": release_source_selection_cases(),
    "recipe verifier rejects a mismatched checkout before use": recipe_verifier_rejects_mismatch(),
    "recipe verifier accepts real lightweight and annotated tags and rejects a same-named branch":
        recipe_verifier_tag_cases(),
    "recipe verification check rejects a disabled invocation": not has_recipe_verifier(
        release_workflow.replace(
            '          python3 "$GITHUB_WORKSPACE/tools/ci/verify_pulp_recipe.py"',
            '          # python3 "$GITHUB_WORKSPACE/tools/ci/verify_pulp_recipe.py"')),
    "source root authority": ("rev-parse --show-toplevel" in cmake
                              and "_spectr_git_root STREQUAL _spectr_source_root" in cmake),
    "package rechecks exact head": ("SPECTR_SHA_AFTER_BUILD" in package
                                    and "SPECTR_SHA_CACHED_AFTER_BUILD" in package),
    # PULP_ROOT supplies the signing and packaging recipe, and it was the one
    # input pinned by nothing -- it defaults to a sibling checkout at whatever
    # revision that happens to be. A recipe from before prompt-free installer
    # signing uses `productbuild --sign`, which the signing keychain's ACL
    # denies only after every bundle is signed.
    "package pins the installer recipe revision":
        ("PULP_INSTALLER_FLOOR" in package
         and "merge-base --is-ancestor" in package),
    "package requires an unmodified installer recipe":
        'git -C "$PULP_ROOT" status --porcelain' in package,
    "features: the exact contract is accepted":
        not feature_mismatches({"audio_probes": False, "inspector": True}),
    "features: a new disabled capability is accepted":
        not feature_mismatches({"audio_probes": False, "inspector": True, "tracing": False}),
    "features: a new enabled capability is rejected":
        bool(feature_mismatches({"audio_probes": False, "inspector": True, "tracing": True})),
    "features: an enabled audio probe is rejected":
        bool(feature_mismatches({"audio_probes": True, "inspector": True})),
    "features: a missing required capability is rejected":
        bool(feature_mismatches({"inspector": True})),
    "features: a disabled inspector is rejected":
        bool(feature_mismatches({"audio_probes": False, "inspector": False})),
    "features: a non-object is rejected": bool(feature_mismatches(None)),
    "release requires the Vellum editor": "--require-vellum-editor" in workflow_step(
        release_workflow, "Configure the exact Release build"),
    "Apple Silicon release explicitly enables Tracking GPU":
        "-DSPECTR_EXPERIMENTAL_TRACKING_GPU=ON" in workflow_step(
            release_workflow, "Configure the exact Release build"),
    "Tracking GPU requires Vellum-owned provider provenance": all(term in cmake for term in (
        "PULP_SDK_UI_FROM_VELLUM", "PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO",
        "PULP_GPU_AUDIO_SHARED_CONVOLVER_ENABLED", "TARGET Pulp::gpu-audio")),
    "native acceptance build keeps the native editor host": (
        "-DSPECTR_VELLUM_EDITOR_PACKAGE=OFF" in workflow
        and "-B \"$SPECTR_BUILD_DIR\"" in workflow),
    "Vellum package is qualified in a separate build": (
        any(all(arg in command for arg in (
                '-B "$SPECTR_VELLUM_BUILD_DIR"',
                '-DSPECTR_ENABLE_TEST_SEAMS=ON',
                '-DSPECTR_VELLUM_EDITOR_PACKAGE=ON'))
            for command in workflow_commands.replace('\\\n', " ").splitlines())
        and "--require-vellum-editor" in workflow
        and "cmake --build \"$SPECTR_VELLUM_BUILD_DIR\"" in workflow
        and "Spectr-vellum-editor-test" in workflow_commands
        and "SpectrVellumEditor Spectr-vellum-editor-test" not in workflow_commands
        and "-R '^Vellum:'" in workflow),
    "vellum: the staged Vellum with the editor on is accepted": not vellum_editor_problems(
        {"SPECTR_VELLUM_EDITOR_PACKAGE": "ON",
         "Vellum_DIR": "/sdk/share/pulp/vellum-sdk/0.2.3/sdk/lib/cmake/Vellum"},
        "/sdk", "darwin-arm64"),
    "vellum: the editor off is rejected": bool(vellum_editor_problems(
        {"SPECTR_VELLUM_EDITOR_PACKAGE": "OFF",
         "Vellum_DIR": "/sdk/share/pulp/vellum-sdk/0.2.3/sdk/lib/cmake/Vellum"},
        "/sdk", "darwin-arm64")),
    "vellum: a Vellum outside the Pulp SDK is rejected": bool(vellum_editor_problems(
        {"SPECTR_VELLUM_EDITOR_PACKAGE": "ON", "Vellum_DIR": "/elsewhere/sdk/lib/cmake/Vellum"},
        "/sdk", "darwin-arm64")),
    "vellum: an unresolved Vellum is rejected": bool(vellum_editor_problems(
        {"SPECTR_VELLUM_EDITOR_PACKAGE": "ON"}, "/sdk", "darwin-arm64")),
    "vellum: a non-darwin-arm64 platform is rejected": bool(vellum_editor_problems(
        {"SPECTR_VELLUM_EDITOR_PACKAGE": "ON",
         "Vellum_DIR": "/sdk/share/pulp/vellum-sdk/0.2.3/sdk/lib/cmake/Vellum"},
        "/sdk", "windows-x64")),
    "CMake boolean aliases": (all(cmake_bool(value) for value in ("1", "ON", "YES", "TRUE", "Y"))
                              and not any(cmake_bool(value) for value in
                                          ("", "0", "OFF", "NO", "FALSE", "N", "IGNORE", "NOTFOUND", "x-NOTFOUND"))),

    # CMakeLists.txt PARSES. This runs here, in the workflow's first blocking
    # step, because it is the only gate that executes before the SDK download
    # and the configure -- and an unparseable CMakeLists is otherwise found by
    # the configure itself, tens of minutes in.
    #
    # Twice in one day the same construct broke the same way, both times a
    # conflict resolution. This repository's CMakeLists conflicts cluster on
    # multi-line `set_tests_properties(...)` calls inside a `foreach`, because
    # the lanes that collide all append test registrations to the same block,
    # so the conflict boundary lands INSIDE a call. Resolving such a hunk
    # mechanically splits the construct: the call never closes, the
    # `endforeach()` is swallowed, and the file still LOOKS like CMake. A warm
    # build directory does not re-parse it either, so "it configures locally"
    # can be true of a tree that cannot configure at all.
    "CMakeLists.txt parses": not cmake_scan(CMAKE_LISTS_TEXT)[0],
    # ...and the checker can still fail. Both plants reproduce a real observed
    # break: a call left open, and a block left unclosed. A parse check that
    # cannot redden is indistinguishable from a file that parses.
    "the CMake parse check reports an unclosed call":
        bool(cmake_scan(CMAKE_PLANTS["unclosed-call"](CMAKE_LISTS_TEXT))[0]),
    "the CMake parse check reports an unclosed block":
        bool(cmake_scan(CMAKE_PLANTS["dropped-endforeach"](CMAKE_LISTS_TEXT))[0]),
    # A plant that rewrites nothing proves nothing, so the plants are required
    # to bite on THIS checkout rather than on the file they were written for.
    # AAX is an optional vendor format (docs/aax.md). Neither lane may opt a
    # build into it -- the runners have no Avid SDK and must not need one --
    # and the release packages with SPECTR_AAX_SIGNED pinned empty, so an AAX
    # reaches a release only through an owner's PACE-signed bundle.
    "the acceptance gate never enables AAX": not enables_aax(workflow),
    "the release workflow never enables AAX": not enables_aax(release_workflow),
    "the AAX enable detector reddens on an opt-in":
        enables_aax("cmake -S . -B b -DPULP_ENABLE_AAX=ON")
        and enables_aax("cmake -DPULP_AAX_SDK_DIR=/x"),
    "the release packages with SPECTR_AAX_SIGNED pinned empty":
        any(step.get("name") == "Sign, notarize and verify the installer"
            and step.get("env", {}).get("SPECTR_AAX_SIGNED") == ""
            for step in release_steps(release_workflow)),

    "the acceptance gate selects the AAX option rows":
        {"^Spectr-aax-option$", "^Spectr-aax-configure$"}
        <= set(acceptance_patterns),
    "the AAX option rows are registered in CMakeLists":
        "add_test(NAME Spectr-aax-option" in CMAKE_LISTS_TEXT
        and "add_test(NAME Spectr-aax-configure" in CMAKE_LISTS_TEXT,
    "the release source step separates workflow and product provenance, peels annotated tags and fails on a dirty tree":
        all(x in workflow_step(release_workflow, "Select the exact tagged product source")
            for x in ('commits/refs/tags/v$version',
                      'workflow_head=$(git rev-parse HEAD)',
                      '[[ "$workflow_head" == "$GITHUB_SHA" ]]',
                      'git checkout --detach "$tag_sha"',
                      '[[ "$head_sha" == "$tag_sha" ]]',
                      '[[ -z "$dirty" ]]'))
        and "git/ref/tags" not in workflow_step(release_workflow, "Select the exact tagged product source"),
    "the release asset step uses exported release tools": (
        'python3 "$RELEASE_TOOLS/ship/check_windows_release.py"'
        in workflow_step(release_workflow, "Read the release version and notes")
        and 'python3 "$RELEASE_TOOLS/ship/check_linux_release.py"'
        in workflow_step(release_workflow, "Read the release version and notes")
        and 'python3 "$release_tools/ship/' not in workflow_step(
            release_workflow, "Read the release version and notes")),
    "the CMake parse plants still apply to this CMakeLists":
        all(CMAKE_PLANTS[name](CMAKE_LISTS_TEXT) != CMAKE_LISTS_TEXT
            for name in ("unclosed-call", "dropped-endforeach")),
}
# Fixture text shaped like an installed SDK's PulpTargets.cmake and the one
# PulpConfig.cmake line that records its UI mode.
def sdk_targets(*names):
    return "".join(f"add_library({name} STATIC IMPORTED)\n" for name in names)
SDK_COMMON_TARGETS = ("Pulp::clap", "Pulp::vst3-sdk", "Pulp::ausdk", "Pulp::format")
SDK_PULP_UI_TARGETS = ("Pulp::render", "Pulp::standalone", "Pulp::view-native")
SDK_VELLUM_TARGETS = ("Pulp::standalone-contract", "Pulp::vellum", "Pulp::editor-bridge",
                      "Pulp::vellum-audio", "Pulp::vellum-components", "Pulp::dataplane")
def sdk_ui_line(value): return f'set(PULP_SDK_UI_FROM_VELLUM "{value}")\n'
def without(names, name): return tuple(n for n in names if n != name)
checks.update({
    "sdk ui mode: a Vellum SDK whose marker agrees is read as Vellum":
        ui_mode_problems(sdk_ui_line("ON"), {"ui_from_vellum": True}) == (True, []),
    "sdk ui mode: a Pulp-UI SDK with a marker from before the key is read as Pulp UI":
        ui_mode_problems(sdk_ui_line("OFF"), {}) == (False, []),
    "sdk ui mode: a commented-out line does not count":
        ui_mode_problems("# " + sdk_ui_line("ON") + sdk_ui_line("OFF"), {}) == (False, []),
    "sdk ui mode: a trailing comment on the line is ignored":
        ui_mode_problems(sdk_ui_line("ON").rstrip("\n") + "  # from Vellum\n",
                         {"ui_from_vellum": True}) == (True, []),
    "sdk ui mode: a missing PulpConfig.cmake is refused":
        bool(ui_mode_problems(None, {})[1]),
    "sdk ui mode: a config without the line is refused":
        bool(ui_mode_problems("set(PULP_SDK_HAS_VELLUM_BRIDGE \"ON\")\n", {})[1]),
    "sdk ui mode: a config recording it twice is refused":
        bool(ui_mode_problems(sdk_ui_line("ON") + sdk_ui_line("ON"), {"ui_from_vellum": True})[1]),
    "sdk ui mode: a value other than ON or OFF is refused":
        bool(ui_mode_problems(sdk_ui_line(""), {})[1]),
    "sdk ui mode: a non-boolean marker value is refused":
        bool(ui_mode_problems(sdk_ui_line("ON"), {"ui_from_vellum": 1})[1]),
    "sdk ui mode: a marker that disagrees with the config is refused":
        bool(ui_mode_problems(sdk_ui_line("ON"), {})[1])
        and bool(ui_mode_problems(sdk_ui_line("OFF"), {"ui_from_vellum": True})[1]),
    "sdk targets: a Vellum SDK passes without view-native, Pulp::render or Pulp::standalone":
        missing_targets(sdk_targets(*SDK_COMMON_TARGETS, *SDK_VELLUM_TARGETS), True) == [],
    "sdk targets: a Vellum SDK missing the editor bridge is refused":
        missing_targets(sdk_targets(*SDK_COMMON_TARGETS,
                                    *without(SDK_VELLUM_TARGETS, "Pulp::editor-bridge")),
                        True) == ["Pulp::editor-bridge"],
    "sdk targets: a Vellum SDK missing Pulp::vellum is refused despite Pulp::vellum-audio":
        missing_targets(sdk_targets(*SDK_COMMON_TARGETS,
                                    *without(SDK_VELLUM_TARGETS, "Pulp::vellum")),
                        True) == ["Pulp::vellum"],
    "sdk targets: a Vellum SDK missing Pulp::standalone-contract is refused":
        missing_targets(sdk_targets(*SDK_COMMON_TARGETS, "Pulp::standalone",
                                    *without(SDK_VELLUM_TARGETS, "Pulp::standalone-contract")),
                        True) == ["Pulp::standalone-contract"],
    "sdk targets: Pulp::standalone-contract-x does not stand in for Pulp::standalone-contract":
        missing_targets(sdk_targets(*SDK_COMMON_TARGETS, "Pulp::standalone-contract-x",
                                    *without(SDK_VELLUM_TARGETS, "Pulp::standalone-contract")),
                        True) == ["Pulp::standalone-contract"],
    "sdk targets: a Vellum SDK still requires the common targets":
        missing_targets(sdk_targets(*without(SDK_COMMON_TARGETS, "Pulp::format"),
                                    "Pulp::format-core", *SDK_VELLUM_TARGETS),
                        True) == ["Pulp::format"],
    "sdk targets: a Pulp-UI SDK with view-native passes":
        missing_targets(sdk_targets(*SDK_COMMON_TARGETS, *SDK_PULP_UI_TARGETS), False) == [],
    "sdk targets: a Pulp-UI SDK still requires view-native":
        missing_targets(sdk_targets(*SDK_COMMON_TARGETS,
                                    *without(SDK_PULP_UI_TARGETS, "Pulp::view-native"),
                                    *SDK_VELLUM_TARGETS), False)
        == ["Pulp::view-native"],
    "sdk targets: Pulp::standalone-contract does not stand in for Pulp::standalone":
        missing_targets(sdk_targets(*SDK_COMMON_TARGETS,
                                    *without(SDK_PULP_UI_TARGETS, "Pulp::standalone"),
                                    "Pulp::standalone-contract"),
                        False) == ["Pulp::standalone"],
    "sdk targets: Pulp::render-x does not stand in for Pulp::render":
        missing_targets(sdk_targets(*SDK_COMMON_TARGETS,
                                    *without(SDK_PULP_UI_TARGETS, "Pulp::render"),
                                    "Pulp::render-x"),
                        False) == ["Pulp::render"],
    "sdk targets: Pulp::view-native-extra does not stand in for Pulp::view-native":
        missing_targets(sdk_targets(*SDK_COMMON_TARGETS,
                                    *without(SDK_PULP_UI_TARGETS, "Pulp::view-native"),
                                    "Pulp::view-native-extra"), False)
        == ["Pulp::view-native"],
    "sdk targets: a name only in a link list or the expected-target list is not an export":
        missing_targets(
            "foreach(_cmake_expected_target IN ITEMS Pulp::render Pulp::view-native)\n"
            + sdk_targets(*SDK_COMMON_TARGETS, "Pulp::standalone")
            + 'set_target_properties(Pulp::format PROPERTIES\n'
              '  INTERFACE_LINK_LIBRARIES "Pulp::view-native;Pulp::render;Pulp::state"\n)\n',
            False) == ["Pulp::render", "Pulp::view-native"],
})
failed = [name for name, passed in checks.items() if not passed]
if failed: raise SystemExit("product-acceptance contract failures: " + ", ".join(failed))
print(f"product-acceptance static contract: {len(checks)}/{len(checks)} checks passed")
