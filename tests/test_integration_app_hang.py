import json
import os
import platform
import re
import subprocess
import sys
import time

import pytest

from . import Envelope, make_dsn, run, run_crash
from .conditions import (
    has_breakpad,
    has_crashpad,
    has_http,
    has_native,
    is_qemu,
    is_valgrind,
    is_wine,
    is_x86,
)

# The watchdog samples the hung thread from another thread, with a signal on
# Linux. qemu-user does not deliver thread-directed signals faithfully, as in
# the `app_hang_end_to_end` unit test.
pytestmark = [
    pytest.mark.skipif(not has_http, reason="tests need http"),
    pytest.mark.skipif(is_qemu, reason="needs real cross-thread signal delivery"),
]

# Where hangs are sampled into a flamegraph (`SENTRY_APP_HANG_CAN_SAMPLE`):
# Linux without Android, macOS, and Windows x64 and ARM64 with MSVC or ClangCL
# (not x86 or MinGW); the tests do not run on Android with http. Under Wine,
# Python runs on Linux but the executable is a Windows MinGW build.
is_mingw = bool(os.environ.get("TEST_MINGW"))
can_sample = (
    (sys.platform == "linux" and not is_wine)
    or sys.platform == "darwin"
    or (sys.platform == "win32" and not is_x86 and not is_mingw)
)

# On Linux, each sample interrupts the hung thread's `nanosleep` (`EINTR`); on
# macOS and Windows, the thread is suspended instead and its sleep goes on.
interrupts_hang = sys.platform == "linux"

# libunwind can't unwind past musl's system call wrappers, so a thread hung in
# `nanosleep` is sampled with libc frames only.
is_musl = sys.platform == "linux" and platform.libc_ver()[0] != "glibc"

# Under valgrind, one sample can take most of the sampling window (as in the
# `app_hang_flamegraph_end_to_end` unit test), so the tests accept one.
min_samples = 1 if is_valgrind else 2

EXE = "sentry_test_integration"
FLAMEGRAPH_TYPE = "event.flamegraph"


def received_envelopes(httpserver):
    return [
        Envelope.deserialize(req.get_data())
        for req, _ in httpserver.log
        if req.path.endswith("/envelope/")
    ]


def find_events(envelopes):
    return [
        (envelope, item.payload.json)
        for envelope in envelopes
        for item in envelope
        if item.headers.get("type") == "event"
    ]


def app_hang_exception(event):
    """The AppHang exception of `event`, or None for any other event."""
    for exc in event.get("exception", {}).get("values", []):
        if exc.get("mechanism", {}).get("type") == "AppHang":
            return exc
    return None


def app_hang_events(envelopes):
    return [
        (envelope, event)
        for envelope, event in find_events(envelopes)
        if app_hang_exception(event)
    ]


def flamegraph_items(envelope):
    return [
        item
        for item in envelope
        if item.headers.get("type") == "attachment"
        and item.headers.get("attachment_type") == FLAMEGRAPH_TYPE
    ]


def interrupted_count(stdout):
    """How often the fixture's hang was interrupted by a sample."""
    match = re.search(rb"app-hang: interrupted (\d+) times", stdout)
    assert match, "the fixture did not finish its hang"
    # Temporary: measures CI's counts before raising `min_samples`.
    print(f"app-hang measurement: interrupted {int(match.group(1))} times")
    return int(match.group(1))


def assert_sampled(output):
    """The watchdog sampled the fixture's hang. The fixture's heartbeats come
    faster than the sampling threshold, so only the hang itself is sampled."""
    assert b"app-hang: sampling the hung thread" in output.stderr
    if interrupts_hang:
        assert interrupted_count(output.stdout) >= min_samples
    else:
        assert interrupted_count(output.stdout) == 0


def total_samples(flamegraph):
    nodes = flamegraph["nodes"]
    count = sum(
        nodes[root]["sample_count"]
        for tree in flamegraph["trees"]
        for root in tree["roots"]
    )
    # Temporary: measures CI's counts before raising `min_samples`.
    print(f"app-hang measurement: {count} samples")
    return count


def test_app_hang_http(cmake, httpserver):
    """Without flamegraphs, a hang is reported once it passes the timeout,
    with a snapshot of the hung thread's stack."""
    tmp_path = cmake([EXE], {"SENTRY_BACKEND": "none"})
    httpserver.expect_request("/api/123456/envelope/").respond_with_data("OK")
    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))

    run(tmp_path, EXE, ["log", "app-hang"], env=env)

    hangs = app_hang_events(received_envelopes(httpserver))
    assert len(hangs) == 1
    envelope, event = hangs[0]
    exc = app_hang_exception(event)
    assert exc["type"] == "AppHang"
    assert exc["mechanism"]["handled"] is True
    assert exc["stacktrace"]["frames"]
    assert event["level"] == "error"
    assert not flamegraph_items(envelope)


@pytest.mark.skipif(not can_sample, reason="hang sampling is Linux and macOS only")
def test_app_hang_flamegraph_http(cmake, httpserver):
    """With flamegraphs, the hung thread is sampled until the timeout, when
    the hang is sent, still hung, with a flamegraph instead of a stack."""
    tmp_path = cmake([EXE], {"SENTRY_BACKEND": "none"})
    httpserver.expect_request("/api/123456/envelope/").respond_with_data("OK")
    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))

    output = run(
        tmp_path,
        EXE,
        ["log", "app-hang", "app-hang-flamegraph"],
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    assert_sampled(output)

    hangs = app_hang_events(received_envelopes(httpserver))
    assert len(hangs) == 1
    envelope, event = hangs[0]
    exc = app_hang_exception(event)
    # Sentry picks the stack from the flamegraph.
    assert "stacktrace" not in exc
    # Sent at the timeout (1 s), while still hung: the hang lasts 5 s.
    hang_ms = int(re.search(r"(\d+) ms", exc["value"]).group(1))
    assert 1000 <= hang_ms < 5000

    items = flamegraph_items(envelope)
    assert len(items) == 1
    assert items[0].headers["filename"] == "flamegraph.json"
    assert items[0].headers["content_type"] == "application/json"

    flamegraph = json.loads(items[0].payload.bytes)
    assert flamegraph["version"] == "1"
    assert flamegraph["platform"] == "native"
    assert len(flamegraph["trees"]) == 1
    # Relay rejects a numeric thread ID.
    assert isinstance(flamegraph["trees"][0]["thread_id"], str)
    assert total_samples(flamegraph) >= min_samples
    # The main executable is in-app.
    if not is_musl:
        assert any(
            frame.get("in_app")
            and re.search(EXE + r"(\.exe)?$", frame.get("package", ""))
            for frame in flamegraph["frames"]
        )
    assert flamegraph["debug_meta"]["images"]


@pytest.mark.skipif(can_sample, reason="hang sampling is supported here")
def test_app_hang_flamegraph_unsupported(cmake, httpserver):
    """Where hangs can't be sampled, the option is ignored with a warning and
    hangs are reported with a snapshot, as without it."""
    tmp_path = cmake([EXE], {"SENTRY_BACKEND": "none"})
    httpserver.expect_request("/api/123456/envelope/").respond_with_data("OK")
    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))

    stderr = run(
        tmp_path,
        EXE,
        ["log", "app-hang", "app-hang-flamegraph"],
        env=env,
        stderr=subprocess.PIPE,
    ).stderr
    assert b"flamegraphs are not supported on this platform" in stderr

    hangs = app_hang_events(received_envelopes(httpserver))
    assert len(hangs) == 1
    envelope, event = hangs[0]
    assert app_hang_exception(event)["stacktrace"]["frames"]
    assert not flamegraph_items(envelope)


@pytest.mark.skipif(not can_sample, reason="hang sampling is Linux and macOS only")
@pytest.mark.parametrize(
    "backend",
    [
        "inproc",
        pytest.param(
            "breakpad",
            marks=pytest.mark.skipif(not has_breakpad, reason="needs breakpad"),
        ),
        pytest.param(
            "crashpad",
            marks=pytest.mark.skipif(not has_crashpad, reason="needs crashpad"),
        ),
        pytest.param(
            "native",
            marks=pytest.mark.skipif(not has_native, reason="needs native"),
        ),
    ],
)
def test_app_hang_crash_during_sampling(cmake, httpserver, backend):
    """A crash on the hung thread while it is being sampled is reported as
    usual, and the samples are lost: no hang is sent.

    The crash comes long before the timeout, so this does not show that the
    crash stops sampling (inproc and crashpad do not stop the monitor)."""
    tmp_path = cmake([EXE], {"SENTRY_BACKEND": backend})
    crash_path = (
        "/api/123456/minidump/" if backend == "crashpad" else "/api/123456/envelope/"
    )
    httpserver.expect_oneshot_request(crash_path).respond_with_data("OK")
    httpserver.expect_request("/api/123456/envelope/").respond_with_data("OK")
    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))

    with httpserver.wait(timeout=20) as waiting:
        output = run_crash(
            tmp_path,
            EXE,
            ["log", "app-hang", "app-hang-long-sampling", "app-hang-crash"],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            wait_for_daemon=backend == "native",
        )
        # inproc and breakpad send the crash on the next run.
        run(tmp_path, EXE, ["log", "no-setup"], env=env)
    assert waiting.result

    # Sampling ran until the crash.
    assert_sampled(output)

    envelopes = received_envelopes(httpserver)
    assert not app_hang_events(envelopes)
    assert not any(flamegraph_items(envelope) for envelope in envelopes)
    if backend == "crashpad":
        assert any(
            req.path.endswith("/minidump/") for req, _ in httpserver.log
        ), "no crash was uploaded"
    else:
        assert any(
            event.get("level") == "fatal" for _, event in find_events(envelopes)
        ), "no crash was sent"


@pytest.mark.skipif(not can_sample, reason="hang sampling is Linux and macOS only")
def test_app_hang_flamegraph_exit_during_sampling(cmake, httpserver):
    """Closing the SDK while a hang is being sampled doesn't wait for sampling
    to finish (here until the 60 s timeout). No hang can be sent before the
    timeout, so the "nothing sent" check only catches samples flushed early;
    the time check is the one that matters."""
    tmp_path = cmake([EXE], {"SENTRY_BACKEND": "none"})
    httpserver.expect_request("/api/123456/envelope/").respond_with_data("OK")
    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))

    started = time.monotonic()
    output = run(
        tmp_path,
        EXE,
        ["log", "app-hang", "app-hang-long-sampling"],
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    elapsed = time.monotonic() - started

    assert_sampled(output)
    # The hang lasts 5 s; waiting for the timeout would take a minute.
    assert elapsed < 30
    assert not app_hang_events(received_envelopes(httpserver))
