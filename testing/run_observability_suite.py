# ------------------------------ tabstop = 4 ----------------------------------
#
# If not stated otherwise in this file or this component's LICENSE file the
# following copyright and licenses apply:
#
# Copyright 2026 Comcast Cable Communications Management, LLC
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
# SPDX-License-Identifier: Apache-2.0
#
# ------------------------------ tabstop = 4 ----------------------------------

"""
Do-everything runner for the SBMD observability suite.

The observability characterization / report tests live in ``testing/observability/``
and are deliberately excluded from the CI integration run (they are heavy and
emit a metrics report rather than gate merges).  This script does the whole
dance in one command: build + install BartonCore, bring up the runtime
prerequisites, run the entire observability suite, and point at the consolidated
metrics report it produces.

The report itself is written by the suite to ``testing/.metrics-reports/``
(``sbmd_metrics.txt`` / ``.json`` + per-scenario ``.csv``).  This runner also
tees the console output to ``testing/.metrics-reports/observability_run.log``.

Usage:
    python3 testing/run_observability_suite.py                 # build + deps + run under DEBUG_GC off, restore on
    python3 testing/run_observability_suite.py --no-build      # skip cmake build/install
    python3 testing/run_observability_suite.py --no-deps       # skip dbus + npm ci
    python3 testing/run_observability_suite.py --debug-gc both # on + off into separate report dirs
    python3 testing/run_observability_suite.py --debug-gc on   # run under the dev build, leave it on
    python3 testing/run_observability_suite.py -- -k heap -v   # pass args through to pytest

DEBUG_GC is a compile-time mquickjs flag; this runner flips it for you via
testing/gcflip.sh (cached, so only the first flip rebuilds) so devs never toggle
it by hand.  The dev default (resting state) is DEBUG_GC **on**; tests want the
prod-representative **off** build, so the runner defaults to off — it flips off
for the run and always restores on when finished.
"""

import argparse
import os
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
OBS_DIR = REPO / "testing" / "observability"
# Honor a caller-provided SBMD_REPORT_DIR override (e.g. an outer wrapper that
# wants the report elsewhere) instead of silently overwriting it for every
# child process below.
REPORT_DIR = Path(os.environ.get("SBMD_REPORT_DIR", str(REPO / "testing" / ".metrics-reports")))
GCFLIP = REPO / "testing" / "gcflip.sh"
CMAKE_CACHE = REPO / "build" / "CMakeCache.txt"
# Options the suite needs: without them the GC/live-set tests skip and the run
# still "passes", so the runner refuses to start instead.
REQUIRED_CMAKE_OPTIONS = ("BCORE_SBMD_METRICS", "BCORE_SBMD_GC_INSTRUMENTATION")
_CMAKE_TRUE = {"ON", "TRUE", "YES", "Y", "1"}


def _require_gc_instrumentation():
    """Exit with an error unless build/ is configured with every option in
    REQUIRED_CMAKE_OPTIONS turned on. Raises SystemExit, so callers'
    finally blocks still run."""
    if not CMAKE_CACHE.is_file():
        sys.exit(
            f"ERROR: {CMAKE_CACHE} not found. Configure the build first "
            f"(./build.sh uses the dev profile, which enables GC instrumentation)."
        )

    values = {}
    for line in CMAKE_CACHE.read_text(encoding="utf-8", errors="replace").splitlines():
        name, sep, value = line.partition("=")
        key = name.split(":", 1)[0]
        if sep and key in REQUIRED_CMAKE_OPTIONS:
            values[key] = value.strip().upper()

    missing = [opt for opt in REQUIRED_CMAKE_OPTIONS if values.get(opt) not in _CMAKE_TRUE]
    if missing:
        sys.exit(
            f"ERROR: {CMAKE_CACHE} has {', '.join(missing)} off or unset; the GC and "
            f"live-set tests would silently skip. Reconfigure with "
            + " ".join(f"-D{opt}=ON" for opt in missing)
            + " (or use ./build.sh, whose dev profile enables them)."
        )


def _variant_report_dir(state):
    """Report directory for one half of --debug-gc both: a sibling of
    REPORT_DIR named after it, e.g. testing/.metrics-reports-debug_gc_on, or
    /data/run1-debug_gc_on when SBMD_REPORT_DIR=/data/run1."""
    base = REPORT_DIR.resolve()
    if not base.name:
        # REPORT_DIR is the filesystem root, which has no name to extend.
        return base / f"debug_gc_{state}"
    return base.with_name(f"{base.name}-debug_gc_{state}")


def _run(cmd, check=True):
    print(f"\n$ {' '.join(str(c) for c in cmd)}", flush=True)
    return subprocess.run(cmd, cwd=REPO, check=check)


def _gcflip(state, check=True):
    """Run gcflip.sh *state* (on|off|prepare).  Builds are cached after first."""
    return _run(["bash", str(GCFLIP), state], check=check)


def _run_suite(extra, report_dir):
    """Run the observability suite once, routing its report into *report_dir*."""
    report_dir.mkdir(parents=True, exist_ok=True)
    log_path = report_dir / "observability_run.log"

    print(
        f"\n{'=' * 72}\nRunning observability suite: {OBS_DIR}\n"
        f"report dir: {report_dir}\n{'=' * 72}",
        flush=True,
    )
    pytest_cmd = ["./testing/py_test.sh", str(OBS_DIR), "-v", *extra]
    print(f"$ {' '.join(pytest_cmd)}", flush=True)

    env = {
        **os.environ,
        "SBMD_VERBOSE": "1",  # surface passing-test report output
        "SBMD_REPORT_DIR": str(report_dir),  # route the consolidated report here
    }
    with log_path.open("w", encoding="utf-8") as log:
        proc = subprocess.Popen(
            pytest_cmd,
            cwd=REPO,
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        for line in proc.stdout:
            sys.stdout.write(line)
            log.write(line)
        rc = proc.wait()

    report_txt = report_dir / "sbmd_metrics.txt"
    print(f"\n{'=' * 72}")
    print(f"pytest exit code : {rc}")
    print(f"console log      : {log_path}")
    if report_txt.exists():
        print(f"metrics report   : {report_txt}")
        print(
            f"                   (+ sbmd_metrics.json and <scenario>.csv in {report_dir})"
        )
    else:
        print(f"WARNING: no report at {report_txt} — did any report scenario run?")
    print(f"{'=' * 72}")
    return rc


def main():
    parser = argparse.ArgumentParser(
        description="Build, prep, run the SBMD observability suite, and emit a report."
    )
    parser.add_argument("--no-build", action="store_true", help="skip cmake build + install")
    parser.add_argument("--no-deps", action="store_true", help="skip dbus start + matter.js npm ci")
    parser.add_argument(
        "--debug-gc",
        choices=["on", "off", "both"],
        default="off",
        help="which mquickjs DEBUG_GC build to run the suite under. Default 'off' "
        "gives prod-representative magnitudes; the runner flips off for the run and "
        "restores the 'on' dev default afterwards, so you never toggle by hand. "
        "'both' runs on+off into separate report dirs; 'on' runs under the dev build "
        "and leaves it on (default: off)",
    )
    parser.add_argument(
        "pytest_args",
        nargs=argparse.REMAINDER,
        help="args after `--` are passed through to pytest (e.g. -- -k heap)",
    )
    args = parser.parse_args()

    # Strip a leading `--` separator if argparse kept it.
    extra = args.pytest_args[1:] if args.pytest_args[:1] == ["--"] else args.pytest_args

    rc = 0
    try:
        if not args.no_build:
            _run(["cmake", "--build", "build", "--target", "install"])

        # Validate the cache the build just used (or the existing one with
        # --no-build). Inside the try so the DEBUG_GC-on restore below still
        # runs if this fails.
        _require_gc_instrumentation()

        if not args.no_deps:
            # BartonCore's client needs the D-Bus session bus; best-effort (already up is fine).
            _run(["sudo", "-n", "service", "dbus", "start"], check=False)
            _run(["npm", "--prefix", "testing/mocks/devices/matterjs", "ci"])

        REPORT_DIR.mkdir(parents=True, exist_ok=True)

        if args.debug_gc in ("off", "both"):
            # Build and cache both variants before flipping anything, so the
            # restore to "on" in the finally below is a local swap that needs
            # no network rebuild. If this fails, nothing has been flipped yet.
            _gcflip("prepare")

        if args.debug_gc == "on":
            _gcflip("on")
            rc = _run_suite(extra, REPORT_DIR)
        elif args.debug_gc == "off":
            _gcflip("off")
            rc = _run_suite(extra, REPORT_DIR)
        elif args.debug_gc == "both":
            _gcflip("on")
            rc_on = _run_suite(extra, _variant_report_dir("on"))
            _gcflip("off")
            rc_off = _run_suite(extra, _variant_report_dir("off"))
            rc = rc_on or rc_off
    finally:
        # Never leave a dev checkout on the non-default build. This covers the
        # build/deps setup above too, not just the suite run: if setup fails
        # while the checkout happens to already be on DEBUG_GC-off, we still
        # want to attempt the restore rather than exit silently off-default.
        # check=False: a restore failure must not raise out of finally and mask
        # the suite's real exit code — surface it as a loud warning instead.
        if args.debug_gc in ("off", "both"):
            print("\nRestoring DEBUG_GC-on dev default...", flush=True)
            restore = _gcflip("on", check=False)
            if restore.returncode != 0:
                print(
                    f"WARNING: failed to restore DEBUG_GC-on (gcflip exit "
                    f"{restore.returncode}) — checkout may be left on the off build; "
                    f"run 'testing/gcflip.sh on' manually.",
                    file=sys.stderr,
                    flush=True,
                )

    return rc


if __name__ == "__main__":
    sys.exit(main())
