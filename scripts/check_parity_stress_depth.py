#!/usr/bin/env python3
"""Verify each live parity stress registration actually scales its comparisons.

Read CTest's configured registrations and sample their shared compare executable
at two bounded depths. Golden replay/capture and harness controls are deliberately
outside the live comparison classification. The million-case stress runs remain
separate; this is a cheap behavioral regression guard in the ordinary gate.
"""

import argparse
import json
import os
import re
import subprocess
from pathlib import Path

DepthKey = "BROOK_PARITY_CASES"
# Match CaseCount() in src/tests/rust_parity/common/Parity.h.
DefaultDepth = 20000
MaximumDepth = 100000000
LowDepth, HighDepth = 5, 7
Count = re.compile(r"^parity [^:\n]+: OK, ([1-9][0-9]*) cases \(cpp == rust\)$", re.MULTILINE)


def properties(test):
    return {prop["name"]: prop["value"] for prop in test["properties"]}


def environment(test):
    props = properties(test)
    env = {}
    for assignment in props.get("ENVIRONMENT", []):
        key, value = assignment.split("=", 1)
        if key in env:
            raise ValueError(f"duplicate environment assignment: {key}")
        env[key] = value
    if any(mod.split("=", 1)[0] == DepthKey for mod in props.get("ENVIRONMENT_MODIFICATION", [])):
        raise ValueError(f"unexpected modification of {DepthKey}")
    return env


def depth(env):
    value = env.get(DepthKey, str(DefaultDepth))
    if not re.fullmatch(r"[0-9]+", value) or not 0 < int(value) <= MaximumDepth:
        raise ValueError(f"invalid {DepthKey}={value!r}")
    return int(value)


def compare(test, requested):
    command = test["command"]
    env = os.environ.copy()
    env.update(environment(test))
    env[DepthKey] = str(requested)
    run = subprocess.run(command, cwd=properties(test)["WORKING_DIRECTORY"],
                         env=env, text=True, capture_output=True, timeout=120)
    matches = Count.findall(run.stdout)
    if run.returncode != 0 or len(matches) != 1:
        raise ValueError(f"sample depth {requested} failed or missing unique comparison count\n"
                         f"{run.stdout}{run.stderr}")
    return int(matches[0])


def check(build):
    result = subprocess.run(["ctest", "--test-dir", str(build), "--show-only=json-v1"],
                            check=True, text=True, capture_output=True)
    tests = {test["name"]: test for test in json.loads(result.stdout)["tests"]}
    # Consider both the explicit live label and every parity_*_stress name.
    # A missing stress peer or an accidental loss of the classification fails.
    live = set()
    for name, test in tests.items():
        if "parity-scaling" in properties(test).get("LABELS", []) or (
                name.startswith("parity_") and name.endswith("_stress")):
            live.add(name.removesuffix("_stress"))
    if not live:
        raise ValueError("no live parity stress registrations")
    failures = 0
    for name in sorted(live):
        try:
            normal, stress = tests[name], tests[name + "_stress"]
            for test in (normal, stress):
                if not {"rust", "parity", "parity-scaling"} <= set(properties(test).get("LABELS", [])):
                    raise ValueError(f"missing live comparison labels on {test['name']}")
            if ("stress" in properties(normal)["LABELS"] or
                    "stress" not in properties(stress)["LABELS"]):
                raise ValueError("incorrect normal/stress labels")
            if (normal["command"] != stress["command"] or
                    properties(normal)["WORKING_DIRECTORY"] != properties(stress)["WORKING_DIRECTORY"]):
                raise ValueError("normal/stress commands differ")
            normal_env, stress_env = environment(normal), environment(stress)
            if DepthKey not in stress_env or depth(stress_env) <= depth(normal_env):
                raise ValueError("stress registration does not request a higher depth")
            if ({key: value for key, value in normal_env.items() if key != DepthKey} !=
                    {key: value for key, value in stress_env.items() if key != DepthKey}):
                raise ValueError("normal/stress environments differ beyond requested depth")
            low, high = compare(normal, LowDepth), compare(stress, HighDepth)
            if high <= low:
                raise ValueError(f"depth {LowDepth}->{HighDepth}: observed counts {low}->{high} did not increase")
            print(f"{name}: depth {LowDepth}->{HighDepth}, observed counts {low}->{high}", flush=True)
        except (KeyError, OSError, ValueError, subprocess.SubprocessError) as error:
            failures += 1
            print(f"{name}: FAIL: {error}", flush=True)
    print(f"Stress-depth guard: {len(live) - failures}/{len(live)} live pairs passed")
    return 1 if failures else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path, help="configured and built host-test directory")
    args = parser.parse_args()
    try:
        return check(args.build)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f"Stress-depth guard: FAIL: {error}")
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
