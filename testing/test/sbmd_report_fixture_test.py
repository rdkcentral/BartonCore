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
Tests for the sbmd_report fixture and its pytest_runtest_makereport hook in
testing/conftest.py.

Each test runs a small inner pytest session (pytester, in a subprocess) whose
conftest pulls in only the fixture and the hook, then checks which status each
scenario got in the consolidated report and that the tests kept their own
outcomes.
"""

import json
import os

import pytest

pytest_plugins = ["pytester"]

_REPO_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

_INNER_CONFTEST = """
from testing.conftest import pytest_runtest_makereport, sbmd_report  # noqa: F401


def pytest_configure(config):
    config.addinivalue_line("markers", "sbmd_report(scenario, metrics): test marker")
"""

_INNER_TESTS = """
import pytest


@pytest.fixture
def broken_env():
    raise RuntimeError("environment failed to start")


@pytest.fixture
def missing_dependency():
    pytest.skip("dependency unavailable")


@pytest.mark.sbmd_report(scenario="pass", metrics=[])
def test_pass(sbmd_report):
    pass


@pytest.mark.sbmd_report(scenario="fail", metrics=[])
def test_fail(sbmd_report):
    assert 1 == 2, "deliberate failure"


@pytest.mark.sbmd_report(scenario="body_skip", metrics=[])
def test_body_skip(sbmd_report):
    pytest.skip("skipped in the test body")


@pytest.mark.skip(reason="skipped by marker")
@pytest.mark.sbmd_report(scenario="marker_skip", metrics=[])
def test_marker_skip(sbmd_report):
    pass


@pytest.mark.sbmd_report(scenario="setup_skip", metrics=[])
def test_setup_skip(missing_dependency, sbmd_report):
    pass


@pytest.mark.sbmd_report(scenario="setup_error_before_fixture", metrics=[])
def test_setup_error_before_fixture(broken_env, sbmd_report):
    pass


@pytest.mark.sbmd_report(scenario="setup_error_after_fixture", metrics=[])
def test_setup_error_after_fixture(sbmd_report, broken_env):
    pass
"""

_EXPECTED_STATUS = {
    "pass": "PASS",
    "fail": "FAIL",
    "body_skip": "SKIP",
    "marker_skip": "SKIP",
    "setup_skip": "SKIP",
    "setup_error_before_fixture": "FAIL",
    "setup_error_after_fixture": "FAIL",
}


@pytest.fixture
def inner_session(pytester, monkeypatch, tmp_path):
    """Write the inner conftest and tests, and point reporting at tmp_path."""
    monkeypatch.setenv("PYTHONPATH", _REPO_ROOT + os.pathsep + os.environ.get("PYTHONPATH", ""))
    monkeypatch.setenv("SBMD_REPORT_RUN_ID", f"fixture-test-{os.getpid()}")
    monkeypatch.delenv("SBMD_REPORT_DISABLE", raising=False)
    # The inner session must run its tests in-process, not through the repo
    # conftest's per-test subprocess runner (which it does not load anyway).
    monkeypatch.delenv("_PYTEST_SUBPROCESS_INNER", raising=False)
    pytester.makeconftest(_INNER_CONFTEST)
    pytester.makepyfile(test_inner=_INNER_TESTS)
    return pytester


def _report_statuses(report_dir):
    data = json.loads((report_dir / "sbmd_metrics.json").read_text())
    return {name: entry["context"]["check_status"] for name, entry in data["scenarios"].items()}


def test_each_outcome_recorded_with_matching_status(inner_session, monkeypatch, tmp_path):
    report_dir = tmp_path / "report"
    monkeypatch.setenv("SBMD_REPORT_DIR", str(report_dir))

    result = inner_session.runpytest_subprocess("-p", "no:cacheprovider")

    # Test outcomes are pytest's own; the report must not change them.
    result.assert_outcomes(passed=1, failed=1, skipped=3, errors=2)
    assert _report_statuses(report_dir) == _EXPECTED_STATUS

    summary = (report_dir / "sbmd_metrics.txt").read_text()
    assert "1 passed, 3 failed, 3 skipped (of 7)" in summary


def test_nothing_written_when_reporting_disabled(inner_session, monkeypatch, tmp_path):
    report_dir = tmp_path / "report"
    monkeypatch.setenv("SBMD_REPORT_DIR", str(report_dir))
    monkeypatch.setenv("SBMD_REPORT_DISABLE", "1")

    result = inner_session.runpytest_subprocess("-p", "no:cacheprovider")

    result.assert_outcomes(passed=1, failed=1, skipped=3, errors=2)
    assert not report_dir.exists()


def test_report_write_failure_does_not_change_outcomes(inner_session, monkeypatch, tmp_path):
    # A regular file where the report directory should be: every write fails.
    not_a_dir = tmp_path / "not_a_dir"
    not_a_dir.write_text("")
    monkeypatch.setenv("SBMD_REPORT_DIR", str(not_a_dir))

    result = inner_session.runpytest_subprocess("-p", "no:cacheprovider")

    result.assert_outcomes(passed=1, failed=1, skipped=3, errors=2)
    assert "INTERNALERROR" not in result.stdout.str() + result.stderr.str()
    assert "could not record sbmd_report entry" in result.stderr.str()
