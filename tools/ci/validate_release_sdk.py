#!/usr/bin/env python3
"""Fail closed unless Spectr resolved the exact official Release Pulp SDK."""
import argparse, json, re
from pathlib import Path

def fail(message): raise SystemExit(f"release SDK validation failed: {message}")

def cmake_bool(value):
    normalized = value.strip().upper()
    if normalized in {"1", "ON", "YES", "TRUE", "Y"}: return True
    if normalized in {"", "0", "OFF", "NO", "FALSE", "N", "IGNORE", "NOTFOUND"}:
        return False
    if normalized.endswith("-NOTFOUND"): return False
    fail(f"invalid CMake boolean value: {value!r}")

REQUIRED_FEATURES = {"audio_probes": False, "inspector": True}

def feature_mismatches(features):
    """Reasons these SDK capabilities are unsafe to ship, or [] when they are safe.

    Every capability the contract names must carry its exact expected value. A
    key the contract does not name is tolerated only while it is off, so an SDK
    that merely grows a new disabled flag still validates, while one that turns
    an unrecognised capability on is still rejected."""
    if not isinstance(features, dict):
        return [f"features is {features!r}, expected an object"]
    reasons = [f"features.{key}={features.get(key)!r}, expected {expected!r}"
               for key, expected in sorted(REQUIRED_FEATURES.items())
               if features.get(key) != expected]
    reasons += [f"features.{key}={value!r}: an unrecognised capability must be disabled"
                for key, value in sorted(features.items())
                if key not in REQUIRED_FEATURES and value is not False]
    return reasons

def vellum_editor_problems(cache, sdk_root, platform):
    """Reasons a build may not ship as the Vellum-hosted editor, or [] when it may.

    A published Apple Silicon package hosts its editor with Vellum, resolved
    from the Vellum SDK the Pulp release stages inside its own prefix
    (share/pulp/vellum-sdk/<version>), never from a Vellum found elsewhere."""
    if platform != "darwin-arm64":
        return [f"the Vellum editor ships only on darwin-arm64, not {platform}"]
    problems = []
    if not cmake_bool(cache.get("SPECTR_VELLUM_EDITOR_PACKAGE", "")):
        problems.append("SPECTR_VELLUM_EDITOR_PACKAGE is not ON")
    staged = (Path(sdk_root) / "share/pulp/vellum-sdk").resolve()
    vellum_dir = Path(cache.get("Vellum_DIR", "") or "/nonexistent").resolve()
    if staged not in vellum_dir.parents:
        problems.append(f"Vellum_DIR {vellum_dir} is not the Vellum SDK staged in the Pulp SDK")
    return problems

# The one form an installed PulpConfig.cmake records the SDK's UI mode in.
UI_MODE_LINE = re.compile(r'set\(PULP_SDK_UI_FROM_VELLUM "([^"]*)"\)')

# Every required target is matched against the names PulpTargets.cmake declares
# with add_library, never as text: a name that only appears inside another
# target's link list, or as the prefix of a longer target name such as
# Pulp::standalone-contract, is not an export.
#
# Exported targets every release SDK carries, whatever its UI mode.
COMMON_TARGETS = ("Pulp::clap", "Pulp::vst3-sdk", "Pulp::ausdk", "Pulp::format")
# An SDK with Pulp's own UI hosts the editor with the legacy native view, and
# builds the standalone app on Pulp::standalone and Pulp::render.
PULP_UI_TARGETS = ("Pulp::render", "Pulp::standalone", "Pulp::view-native")
# An SDK whose UI comes from Vellum exports no Pulp view layer, Pulp::render or
# Pulp::standalone. Spectr's editor there is a UI package, and for a UI package
# pulp_add_plugin builds the standalone app on the view-free
# Pulp::standalone-contract. Pulp::render is not required: that SDK defines it
# only as an optional compatibility name at configure time, links it only when
# it exists, and a UI package keeps Pulp's view and render out of the plug-in.
# Spectr's CMakeLists links the rest: pulp::vellum for
# the editor package, and the editor bridge, Vellum audio widgets, Vellum
# components and data plane for the processor core.
VELLUM_UI_TARGETS = ("Pulp::standalone-contract", "Pulp::vellum", "Pulp::editor-bridge",
                     "Pulp::vellum-audio", "Pulp::vellum-components", "Pulp::dataplane")

def ui_mode_problems(config_text, provenance):
    """(ui_from_vellum, reasons) for an installed SDK; reasons is [] when the mode is known.

    PulpConfig.cmake must record PULP_SDK_UI_FROM_VELLUM exactly once as ON or
    OFF; every release this validator accepts writes that line, so an SDK
    without it is refused rather than guessed. The provenance marker's
    ui_from_vellum, absent on markers minted before it existed and then meaning
    Pulp's own UI, must be a boolean that agrees with the config."""
    if config_text is None:
        return False, ["PulpConfig.cmake is missing, so the SDK UI mode is unknown"]
    found = [match.group(1) for line in config_text.splitlines()
             if (match := UI_MODE_LINE.fullmatch(line.split("#", 1)[0].strip()))]
    if len(found) != 1:
        return False, [f"PulpConfig.cmake records PULP_SDK_UI_FROM_VELLUM {len(found)} times, expected once"]
    if found[0] not in ("ON", "OFF"):
        return False, [f"PulpConfig.cmake records PULP_SDK_UI_FROM_VELLUM {found[0]!r}, not ON or OFF"]
    from_vellum = found[0] == "ON"
    if not isinstance(provenance, dict):
        return from_vellum, [f"provenance is {provenance!r}, expected an object"]
    claimed = provenance.get("ui_from_vellum", False)
    if not isinstance(claimed, bool):
        return from_vellum, [f"provenance ui_from_vellum={claimed!r} is not a boolean"]
    if claimed != from_vellum:
        return from_vellum, [f"provenance ui_from_vellum={claimed!r} disagrees with "
                             f"PulpConfig.cmake PULP_SDK_UI_FROM_VELLUM {found[0]}"]
    return from_vellum, []

EXPORTED_TARGET = re.compile(r"^add_library\((Pulp::[A-Za-z0-9_.+-]+)\s", re.M)

def missing_targets(targets_text, ui_from_vellum):
    """Exported targets Spectr needs that this SDK's PulpTargets.cmake lacks."""
    exported = set(EXPORTED_TARGET.findall(targets_text))
    required = COMMON_TARGETS + (VELLUM_UI_TARGETS if ui_from_vellum else PULP_UI_TARGETS)
    return [target for target in required if target not in exported]

def cache_values(path):
    result = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        match = re.match(r"^([^#/:=]+):[^=]+=(.*)$", line)
        if not match: continue
        key, value = match.groups()
        if key in result: fail(f"duplicate CMake cache key: {key}")
        result[key] = value
    return result

def read_sdk_pin(path):
    pin = json.loads(path.read_text(encoding="utf-8"))
    patterns = {
        "asset": r"pulp-sdk-darwin-arm64\.tar\.gz",
        "asset_sha256": r"[0-9a-f]{64}",
        "platform": r"darwin-arm64",
        "release_tag": r"v[0-9]+\.[0-9]+\.[0-9]+",
        "source_git_sha": r"[0-9a-f]{40}",
    }
    if not isinstance(pin, dict) or pin.keys() != patterns.keys():
        fail("SDK pin must contain exactly the declared fields")
    for key, pattern in patterns.items():
        value = pin[key]
        if not isinstance(value, str) or not re.fullmatch(pattern, value):
            fail(f"invalid SDK pin field: {key}")
    return pin


def tracking_gpu_provenance_is_safe(provenance):
    """Return false for every missing or disabled Tracking GPU capability."""
    gpu_audio = provenance.get("gpu_audio") if isinstance(provenance, dict) else None
    capabilities = gpu_audio.get("capabilities") if isinstance(gpu_audio, dict) else None
    return (isinstance(capabilities, dict)
            and capabilities.get("shared_convolver") is True
            and capabilities.get("shared_provider") is True
            and capabilities.get("exact_provider_proof") is False
            and provenance.get("ui_from_vellum") is True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--sdk-root", type=Path)
    parser.add_argument("--build-dir", type=Path)
    parser.add_argument("--pin", type=Path, required=True)
    parser.add_argument("--product-sha")
    parser.add_argument("--pin-only", action="store_true", help="print a validated SDK pin")
    parser.add_argument("--require-vellum-editor", action="store_true",
                        help="refuse a build without the Vellum-hosted editor")
    args = parser.parse_args()
    pin = read_sdk_pin(args.pin)
    if args.pin_only:
        print(json.dumps(pin))
        return
    if args.sdk_root is None or args.build_dir is None or args.product_sha is None:
        parser.error("--sdk-root, --build-dir and --product-sha are required for build validation")
    version, sha = pin["release_tag"].removeprefix("v"), pin["source_git_sha"]

    cache = cache_values(args.build_dir / "CMakeCache.txt")
    if not re.fullmatch(r"[0-9a-f]{40}", args.product_sha): fail("product SHA is not full lowercase hex")
    expected_cache = {
        "CMAKE_BUILD_TYPE": "Release",
        "PULP_SDK_DISTRIBUTION_ELIGIBLE": True,
        "PULP_SDK_AUDIO_PROBES_ENABLED": False,
        "PULP_SDK_INSPECTOR_ENABLED": True,
        "PULP_SDK_PLATFORM": pin["platform"],
        "PULP_SDK_SOURCE_GIT_SHA": sha,
        "SPECTR_EXPECTED_PULP_SDK_SHA": sha,
        "SPECTR_EXPECTED_PRODUCT_GIT_SHA": args.product_sha,
        "SPECTR_SOURCE_GIT_SHA": args.product_sha,
        "SPECTR_SOURCE_GIT_DIRTY": False,
    }
    for key, expected in expected_cache.items():
        actual = cache.get(key)
        if isinstance(expected, bool):
            if actual is None or cmake_bool(actual) != expected:
                fail(f"{key}={actual!r}, expected CMake boolean {expected!r}")
        elif actual != expected:
            fail(f"{key}={actual!r}, expected {expected!r}")
    expected_dir = (args.sdk_root / "lib/cmake/Pulp").resolve()
    if Path(cache.get("Pulp_DIR", "")).resolve() != expected_dir: fail("Pulp_DIR is not the extracted SDK")
    if args.require_vellum_editor:
        problems = vellum_editor_problems(cache, args.sdk_root, pin["platform"])
        if problems: fail("; ".join(problems))

    provenance = json.loads((args.sdk_root / "sdk-provenance.json").read_text(encoding="utf-8"))
    expected = {
        "schema": "pulp.sdk-provenance.v1", "kind": "release",
        "profile": "official-release", "distribution_eligible": True,
        "sdk_version": version, "source_git_ref": pin["release_tag"],
        "source_git_sha": sha, "source_git_dirty": False,
        "platform": pin["platform"], "build_type": "Release",
    }
    mismatches = {k: (provenance.get(k), v) for k, v in expected.items() if provenance.get(k) != v}
    if mismatches: fail(f"unsafe provenance contract: {mismatches}")
    unsafe = feature_mismatches(provenance.get("features"))
    if unsafe: fail("unsafe provenance features: " + "; ".join(unsafe))
    if args.require_vellum_editor and not tracking_gpu_provenance_is_safe(provenance):
        gpu_audio = provenance.get("gpu_audio") if isinstance(provenance, dict) else None
        capabilities = gpu_audio.get("capabilities") if isinstance(gpu_audio, dict) else None
        fail("SDK provenance lacks safe Vellum-owned Tracking GPU capabilities: "
             f"capabilities={capabilities!r}, ui_from_vellum={provenance.get('ui_from_vellum')!r}")
    if (args.sdk_root / "sdk_build_type.txt").read_text().strip() != "Release": fail("SDK marker is not Release")
    if (args.sdk_root / "version.txt").read_text().strip() != version: fail("SDK version marker mismatch")

    config_path = args.sdk_root / "lib/cmake/Pulp/PulpConfig.cmake"
    config = config_path.read_text(encoding="utf-8") if config_path.is_file() else None
    if args.require_vellum_editor and (config is None or not all(term in config for term in (
            'set(PULP_SDK_UI_FROM_VELLUM "ON")',
            'set(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO',
            '"TRUE"',
            'set(PULP_GPU_AUDIO_SHARED_CONVOLVER_ENABLED',
            '"ON"'))):
        fail("SDK config lacks the Vellum UI, shared provider, or shared convolver capability")
    ui_from_vellum, unknown = ui_mode_problems(config, provenance)
    if unknown: fail("unknown SDK UI mode: " + "; ".join(unknown))
    targets = (args.sdk_root / "lib/cmake/Pulp/PulpTargets.cmake").read_text()
    missing = missing_targets(targets, ui_from_vellum)
    if missing: fail(f"missing exported targets: {missing}")
    info = (args.sdk_root / "include/pulp/runtime/build_info.hpp").read_text()
    if 'kBuildType   = "Release"' not in info: fail("build info is not Release")
    if "kGitDirty                = false" not in info: fail("build info is dirty")
    match = re.search(r'kGitSha\s*=\s*"([0-9a-f]{7,40})"', info)
    if not match or not sha.startswith(match.group(1)): fail("build info SHA mismatch")
    print(f"official Pulp {pin['release_tag']} ({sha}) Release SDK accepted")

if __name__ == "__main__": main()
