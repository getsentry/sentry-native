import os
import pytest
from . import run
from .conditions import has_http, has_native, is_wine

EXCLUDED = {"basic_transport_thread_name", "cache_keep"}
TRANSPORT_EXCLUDED = {
    "custom_logger",
    "logger_enable_disable_functionality",
    "logger_level",
}
# app_hang_end_to_end drives the real cross-thread RT-signal sampler and
# unwinds a signal frame inside the handler. qemu-user does not emulate
# thread-targeted signal delivery/unwinding faithfully, so the sample never
# produces frames. It runs natively (incl. native arm64); skip only on qemu.
QEMU_UNSUPPORTED = {"app_hang_end_to_end", "app_hang_with_all_threads"}


def _run_unit_suite(cmake, capsys, targets, options, excluded=(), cflags=None):
    skipped = set(excluded)
    if os.environ.get("TEST_QEMU"):
        skipped.update(QEMU_UNSUPPORTED)
    args = ["--no-summary", "--no-exec"]
    if skipped:
        args.extend(["--skip", *sorted(skipped)])
    cwd = cmake(targets, options, cflags=cflags)
    with capsys.disabled():
        run(cwd, "sentry_test_unit", args, env=dict(os.environ))


def test_unit(cmake, capsys):
    _run_unit_suite(
        cmake,
        capsys,
        ["sentry_test_unit"],
        {"SENTRY_BACKEND": "none", "SENTRY_TRANSPORT": "none"},
        EXCLUDED,
    )


@pytest.mark.skipif(not has_http, reason="tests need http transport")
def test_unit_transport(cmake, capsys):
    _run_unit_suite(
        cmake,
        capsys,
        ["sentry_test_unit"],
        {"SENTRY_BACKEND": "none"},
        TRANSPORT_EXCLUDED,
    )


def test_unit_with_test_path(cmake, capsys):
    _run_unit_suite(
        cmake,
        capsys,
        ["sentry_test_unit"],
        {"SENTRY_BACKEND": "none", "SENTRY_TRANSPORT": "none"},
        EXCLUDED,
        cflags=['-DSENTRY_TEST_PATH_PREFIX=\\"./\\"'],
    )


@pytest.mark.skipif(not has_native, reason="tests need the native backend enabled")
def test_unit_native(cmake, capsys):
    _run_unit_suite(
        cmake,
        capsys,
        ["sentry_test_unit", "sentry-crash"],
        {"SENTRY_BACKEND": "native", "SENTRY_TRANSPORT": "none"},
        EXCLUDED,
    )
