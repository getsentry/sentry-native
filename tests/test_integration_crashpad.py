import json
import os
import struct
import subprocess
import sys
import time

import pytest
from flaky import flaky

from . import (
    make_dsn,
    run,
    run_command,
    stage_replay,
    Envelope,
    split_log_request_cond,
    extract_request,
    is_session_start_envelope,
    is_session_envelope,
    is_logs_envelope,
    is_feedback_envelope,
    is_replay_envelope,
    lib_name,
    REPLAY_ID,
    SENTRY_VERSION_BASE,
)
from .conditions import (
    has_crashpad,
    has_files,
    has_oom,
    has_system_proxy,
    is_qemu_user,
)
from .proxy import (
    closed_port,
    setup_proxy_env_vars,
    cleanup_proxy_env_vars,
    start_proxy,
    proxy_test_finally,
    system_proxy,
)
from .assertions import (
    assert_breadcrumb,
    assert_crash_timestamp,
    assert_no_crash_timestamp,
    assert_crashpad_upload,
    assert_meta,
    assert_minidump,
    assert_replay_envelope,
    assert_session,
    assert_gzip_file_header,
    assert_logs,
    assert_user_feedback,
    wait_for,
    wait_for_file,
)

# ptrace is unavailable under user-mode emulation
pytestmark = pytest.mark.skipif(
    not has_crashpad or is_qemu_user,
    reason="Tests need a crashpad backend and a valid environment for it",
)

# Windows and Linux are currently able to flush all the state on crash
flushes_state = sys.platform != "darwin"


def _minidump_stream(minidump, stream_type):
    stream_count, directory_rva = struct.unpack_from("<II", minidump, 8)
    for stream in range(stream_count):
        stream_offset = directory_rva + stream * 12
        current_type, size, rva = struct.unpack_from("<III", minidump, stream_offset)
        if current_type == stream_type:
            return minidump[rva : rva + size]
    raise AssertionError(f"stream {stream_type} not found in minidump")


def _minidump_modules(minidump):
    modules = _minidump_stream(minidump, 4)
    module_count = struct.unpack_from("<I", modules)[0]
    for module in range(module_count):
        offset = 4 + module * 108
        name_rva = struct.unpack_from("<I", modules, offset + 20)[0]
        name_size = struct.unpack_from("<I", minidump, name_rva)[0]
        name = minidump[name_rva + 4 : name_rva + 4 + name_size].decode("utf-16-le")
        record_size, record_rva = struct.unpack_from("<II", modules, offset + 76)
        yield name, minidump[record_rva : record_rva + record_size]


def test_crashpad_capture(cmake, httpserver):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})

    httpserver.expect_request("/api/123456/envelope/").respond_with_data("OK")

    run(
        tmp_path,
        "sentry_test_integration",
        ["log", "start-session", "capture-event"],
        env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
    )

    # the start update, the event with its session, and the session's end
    assert len(httpserver.log) == 3


def test_crashpad_on_crashed_last_run(cmake):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})
    args = ["log", "on-crashed-last-run"]

    run(
        tmp_path,
        "sentry_test_integration",
        [*args, "initial-scope", "no-setup", "crash"],
        expect_failure=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    # no first-chance handler nor crash marker on macOS
    if sys.platform != "darwin":
        assert_crash_timestamp(has_files, tmp_path)

    assert not list((tmp_path / ".sentry-native").glob("*.run/*.crash"))

    restarted = run(
        tmp_path,
        "sentry_test_integration",
        [*args, "no-setup"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    # no first-chance handler nor crash marker on macOS
    if sys.platform != "darwin":
        assert_no_crash_timestamp(has_files, tmp_path)
    callbacks = [
        line
        for line in restarted.stdout.splitlines()
        if line.startswith(b"CRASHED_LAST_RUN:")
    ]
    assert len(callbacks) == 1
    assert len(callbacks[0].partition(b":")[2]) == 36
    assert b"CRASHED_LAST_RUN_INITIAL_TAG:initial-value" in restarted.stdout
    assert b"CRASHED_LAST_RUN_INITIAL_CONTEXT:bar" in restarted.stdout
    assert b"CRASHED_LAST_RUN_INITIAL_USER:1" in restarted.stdout

    restarted_again = run(
        tmp_path,
        "sentry_test_integration",
        [*args, "no-setup"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    assert b"CRASHED_LAST_RUN:" not in restarted_again.stdout


def test_crashpad_codeview(cmake, httpserver):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})

    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run(
            tmp_path,
            "sentry_test_integration",
            ["log", "crashpad-wait-for-upload", "crash"],
            expect_failure=True,
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )

    assert waiting.result
    assert len(httpserver.log) == 1
    attachments = assert_crashpad_upload(httpserver.log[0][0])
    codeviews = {
        name.replace("\\", "/").rsplit("/", 1)[-1]: codeview
        for name, codeview in _minidump_modules(attachments.minidump)
    }
    library = lib_name("sentry")
    major = SENTRY_VERSION_BASE.split(".", 1)[0]
    if sys.platform == "linux":
        library = f"{library}.{major}"
    elif sys.platform == "darwin":
        library = library.replace(".dylib", f".{SENTRY_VERSION_BASE}.dylib")
    codeview = codeviews[library]
    signature = codeview[:4]
    if sys.platform == "linux":
        assert signature == b"LEpB"
        identifier = codeview[4:]
    else:
        assert signature == b"RSDS"
        identifier = codeview[4:20]

    assert any(identifier)


@pytest.mark.skipif(
    sys.platform != "win32" or bool(os.environ.get("TEST_MINGW")),
    reason="fast-fail is only available in MSVC Windows builds",
)
@pytest.mark.with_wer
def test_crashpad_initial_scope_fastfail(cmake, httpserver):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})

    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run(
            tmp_path,
            "sentry_test_integration",
            [
                "initial-scope",
                "initial-scope-payload",
                "crashpad-wait-for-upload",
                "no-setup",
                "fastfail",
            ],
            expect_failure=True,
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )

    assert waiting.result
    assert len(httpserver.log) == 1
    attachments = assert_crashpad_upload(
        httpserver.log[0][0],
        expect_attachment=True,
        expect_breadcrumbs=False,
        expect_default_scope=False,
    )
    assert any(
        breadcrumb.get("message") == "initial scope breadcrumb"
        for breadcrumb in attachments.breadcrumb1
    )
    assert attachments.event["tags"]["test.initial-tag"] == "initial-value"
    assert attachments.event["contexts"]["initial"]["foo"] == "bar"
    assert attachments.event["user"]["id"] == "1"


def _setup_crashpad_proxy_test(cmake, httpserver, proxy):
    if proxy:
        proxy_process, port = start_proxy(proxy)
    else:
        proxy_process, port = None, None

    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})

    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver, proxy_host=True))
    if port is not None:
        env["SENTRY_TEST_PROXY_PORT"] = str(port)
    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")

    return env, proxy_process, tmp_path, port


@pytest.mark.xdist_group("proxy")
def test_crashpad_crash_proxy_env(cmake, httpserver):
    proxy_process = None  # store the proxy process to terminate it later
    try:
        env, proxy_process, tmp_path, port = _setup_crashpad_proxy_test(
            cmake, httpserver, "http-proxy"
        )
        setup_proxy_env_vars(port=port)
        env["http_proxy"] = f"http://127.0.0.1:{port}"
        env["https_proxy"] = f"http://127.0.0.1:{port}"

        with httpserver.wait(timeout=10) as waiting:
            run(
                tmp_path,
                "sentry_test_integration",
                ["log", "crash"],
                expect_failure=True,
                env=env,
            )
        assert waiting.result
    finally:
        cleanup_proxy_env_vars()
        proxy_test_finally(1, httpserver, proxy_process)


@pytest.mark.xdist_group("proxy")
def test_crashpad_crash_proxy_env_port_incorrect(cmake, httpserver):
    proxy_process = None  # store the proxy process to terminate it later
    try:
        env, proxy_process, tmp_path, port = _setup_crashpad_proxy_test(
            cmake, httpserver, "http-proxy"
        )
        with closed_port() as refused_port:
            setup_proxy_env_vars(port=refused_port)
            env["http_proxy"] = f"http://127.0.0.1:{refused_port}"
            env["https_proxy"] = f"http://127.0.0.1:{refused_port}"

            with pytest.raises(AssertionError):
                with httpserver.wait(timeout=10):
                    run(
                        tmp_path,
                        "sentry_test_integration",
                        ["log", "crash"],
                        expect_failure=True,
                        env=env,
                    )
    finally:
        cleanup_proxy_env_vars()
        proxy_test_finally(0, httpserver, proxy_process)


@pytest.mark.xdist_group("proxy")
def test_crashpad_proxy_set_empty(cmake, httpserver):
    proxy_process = None  # store the proxy process to terminate it later
    try:
        env, proxy_process, tmp_path, port = _setup_crashpad_proxy_test(
            cmake, httpserver, "http-proxy"
        )
        setup_proxy_env_vars(
            port=port
        )  # we start the proxy but expect it to remain unused
        env["http_proxy"] = f"http://127.0.0.1:{port}"
        env["https_proxy"] = f"http://127.0.0.1:{port}"

        with httpserver.wait(timeout=10) as waiting:
            run(
                tmp_path,
                "sentry_test_integration",
                ["log", "crash", "proxy-empty"],
                expect_failure=True,
                env=env,
            )
        assert waiting.result

    finally:
        cleanup_proxy_env_vars()
        proxy_test_finally(1, httpserver, proxy_process, expected_proxy_logsize=0)


@pytest.mark.skipif(not has_system_proxy, reason="needs TEST_SYSTEM_PROXY")
@pytest.mark.skipif(
    sys.platform not in ["win32", "darwin"] or bool(os.environ.get("TEST_MINGW")),
    reason="system proxy discovery requires macOS or non-MinGW Windows builds",
)
@pytest.mark.parametrize("proxy_empty", [False, True])
@pytest.mark.xdist_group("proxy")
def test_crashpad_proxy_system(cmake, httpserver, proxy_empty):
    proxy_process = None  # store the proxy process to terminate it later
    try:
        env, proxy_process, tmp_path, port = _setup_crashpad_proxy_test(
            cmake, httpserver, "http-proxy"
        )

        with system_proxy(port):
            with httpserver.wait(timeout=10) as waiting:
                run(
                    tmp_path,
                    "sentry_test_integration",
                    ["log", "crash"] + (["proxy-empty"] if proxy_empty else []),
                    expect_failure=True,
                    env=env,
                )
            assert waiting.result

    finally:
        proxy_test_finally(
            1,
            httpserver,
            proxy_process,
            expected_proxy_logsize=0 if proxy_empty else None,
        )


@pytest.mark.xdist_group("proxy")
def test_crashpad_proxy_https_not_http(cmake, httpserver):
    proxy_process = None  # store the proxy process to terminate it later
    # we start the proxy but expect it to remain unused (dsn is http, so shouldn't use https proxy)
    try:
        env, proxy_process, tmp_path, port = _setup_crashpad_proxy_test(
            cmake, httpserver, "http-proxy"
        )
        os.environ["https_proxy"] = f"http://127.0.0.1:{port}"
        env["https_proxy"] = f"http://127.0.0.1:{port}"

        with httpserver.wait(timeout=10) as waiting:
            run(
                tmp_path,
                "sentry_test_integration",
                ["log", "crash"],
                expect_failure=True,
                env=env,
            )
        assert waiting.result

    finally:
        os.environ.pop("https_proxy", None)
        proxy_test_finally(1, httpserver, proxy_process, expected_proxy_logsize=0)


@pytest.mark.parametrize(
    "run_args",
    [
        pytest.param(["http-proxy"]),  # HTTP proxy test runs on all platforms
        pytest.param(
            ["socks5-proxy"],
            marks=pytest.mark.skipif(
                sys.platform not in ["darwin", "linux"],
                reason="SOCKS5 proxy tests are only supported on macOS and Linux",
            ),
        ),
    ],
)
@pytest.mark.parametrize("proxy_running", [True, False])
@pytest.mark.xdist_group("proxy")
def test_crashpad_crash_proxy(cmake, httpserver, run_args, proxy_running):
    proxy_process = None  # store the proxy process to terminate it later
    expected_logsize = 0

    try:
        proxy_to_start = run_args[0] if proxy_running else None
        env, proxy_process, tmp_path, port = _setup_crashpad_proxy_test(
            cmake, httpserver, proxy_to_start
        )

        try:
            with httpserver.wait(timeout=10) as waiting:
                run(
                    tmp_path,
                    "sentry_test_integration",
                    ["log", "crash"] + run_args,
                    expect_failure=True,
                    env=env,
                )
        except AssertionError:
            expected_logsize = 0
            return

        assert waiting.result

        expected_logsize = 1
    finally:
        proxy_test_finally(expected_logsize, httpserver, proxy_process)


def test_crashpad_reinstall(cmake, httpserver):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})
    args = ["log"]
    if sys.platform == "win32":
        args.append("overflow-breadcrumbs")

    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))
    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run(
            tmp_path,
            "sentry_test_integration",
            [*args, "reinstall", "crash"],
            expect_failure=True,
            env=env,
        )

    assert waiting.result

    run(tmp_path, "sentry_test_integration", ["log", "no-setup"], env=env)

    assert len(httpserver.log) == 1

    if sys.platform == "win32":
        assert_crashpad_upload(httpserver.log[0][0], breadcrumb_count=101)


@pytest.mark.skipif(
    sys.platform == "darwin",
    reason="crashpad doesn't provide SetFirstChanceExceptionHandler on macOS",
)
def test_crashpad_replay_envelope(cmake, httpserver):
    """A staged replay referenced by the crash event's `contexts.replay` is
    consumed by the first-chance handler at crash time, persisted to the run
    folder as its own `replay_video` envelope, and sent on the next launch,
    while the minidump uploads same-session."""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})

    replays, video = stage_replay(tmp_path)

    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))
    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")
    httpserver.expect_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run(
            tmp_path,
            "sentry_test_integration",
            ["log", "replay-context", "crash"],
            expect_failure=True,
            env=env,
        )
    assert waiting.result

    # the staged replay is consumed at crash time by the first-chance handler
    assert not (replays / f"replay-{REPLAY_ID}.mp4").exists()
    assert not (replays / f"replay-{REPLAY_ID}.json").exists()

    run(tmp_path, "sentry_test_integration", ["log", "no-setup"], env=env)

    # minidump upload + replay envelope
    assert len(httpserver.log) == 2
    replay_request, _ = extract_request(httpserver.log, is_replay_envelope)
    assert replay_request is not None, "expected a replay_video envelope"
    assert_replay_envelope(Envelope.deserialize(replay_request.get_data()), video)


import psutil
import time


def wait_for_no_werfault(timeout=30.0, poll_interval=0.5):
    """
    Wait until no WerFault.exe process is running. Returns True if all WerFault processes have exited within timeout,
    False otherwise. Of course, this could find any WerFault.exe process running on the system, not just the one
    handling our crash. However, I prefer that to getting failed test runs because a WerFault.exe from a previous run
    still actively accesses the crashing process or the CWD from a previous run.
    """
    deadline = time.time() + timeout
    while time.time() < deadline:
        werfaults = [
            p
            for p in psutil.process_iter(["name"])
            if p.info["name"] and p.info["name"].lower() == "werfault.exe"
        ]
        if not werfaults:
            return True
        time.sleep(poll_interval)
    return False


@pytest.mark.skipif(
    sys.platform != "win32" or bool(os.environ.get("TEST_MINGW")),
    reason="Test covers Windows-specific crashes which can only be covered via the Crashpad WER module",
)
@pytest.mark.with_wer
@pytest.mark.parametrize(
    "run_args",
    [
        # discarding via before-send or on-crash has no consequence for fast-fail crashes because they by-pass SEH and
        # thus the crash-handler gets no chance to invoke the FirstChanceHandler which in turn would trigger our hooks.
        (["stack-buffer-overrun"]),
        (["stack-buffer-overrun", "discarding-before-send"]),
        (["stack-buffer-overrun", "discarding-on-crash"]),
        (["fastfail"]),
        (["fastfail", "discarding-before-send"]),
        (["fastfail", "discarding-on-crash"]),
        (["invalid-parameter"]),
    ],
)
def test_crashpad_wer_crash(cmake, httpserver, run_args):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})

    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))
    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")
    httpserver.expect_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        # flush so the session's start update is not in flight when we crash
        run(
            tmp_path,
            "sentry_test_integration",
            [
                "log",
                "start-session",
                "flush",
                "attachment",
                "attach-view-hierarchy",
                "overflow-breadcrumbs",
            ]
            + run_args,
            expect_failure=True,
            env=env,
        )

    assert waiting.result

    run(tmp_path, "sentry_test_integration", ["log", "no-setup"], env=env)

    # the start update, the crashed session and the minidump
    assert len(httpserver.log) == 3
    _start_request, remaining = extract_request(
        httpserver.log, is_session_start_envelope
    )
    session_request, remaining = extract_request(remaining, is_session_envelope)
    multipart = remaining[0][0]
    session = session_request.get_data()
    envelope = Envelope.deserialize(session)

    assert_session(envelope, {"status": "crashed", "errors": 1})
    assert_crashpad_upload(
        multipart,
        expect_attachment=True,
        expect_view_hierarchy=True,
        breadcrumb_count=101,
    )

    assert wait_for_no_werfault()


@pytest.mark.parametrize(
    "run_args,build_args",
    [
        # if we crash, we want a dump
        (["attachment"], {}),  # SENTRY_TRANSPORT_COMPRESSION=Off (default, cached)
        (["attachment"], {"SENTRY_TRANSPORT_COMPRESSION": "On"}),
        # if we crash and before-send doesn't discard, we want a dump
        pytest.param(
            ["attachment", "before-send"],
            {},
            marks=pytest.mark.skipif(
                sys.platform == "darwin",
                reason="crashpad doesn't provide SetFirstChanceExceptionHandler on macOS",
            ),
        ),
        # if on_crash() is non-discarding, a discarding before_send() is overruled, so we get a dump
        pytest.param(
            ["attachment", "discarding-before-send", "on-crash"],
            {},
            marks=pytest.mark.skipif(
                sys.platform == "darwin",
                reason="crashpad doesn't provide SetFirstChanceExceptionHandler on macOS",
            ),
        ),
        pytest.param(
            ["attach-after-init"],
            {},
        ),
        pytest.param(
            ["attachment", "attach-after-init", "clear-attachments"],
            {},
        ),
    ],
)
@flaky(max_runs=3)
def test_crashpad_dumping_crash(cmake, httpserver, run_args, build_args):
    build_args.update({"SENTRY_BACKEND": "crashpad"})
    tmp_path = cmake(["sentry_test_integration"], build_args)

    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))
    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")
    httpserver.expect_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run(
            tmp_path,
            "sentry_test_integration",
            [
                "log",
                "start-session",
                "flush",
                "attach-view-hierarchy",
                "overflow-breadcrumbs",
                "crashpad-wait-for-upload",
                "crash",
            ]
            + run_args,
            expect_failure=True,
            env=env,
        )

    assert waiting.result

    # the session crash heuristic on Mac uses timestamps, so make sure we have
    # a small delay here
    time.sleep(1)

    run(tmp_path, "sentry_test_integration", ["log", "no-setup"], env=env)

    # the start update, the crashed session and the minidump
    assert len(httpserver.log) == 3
    _start_request, remaining = extract_request(
        httpserver.log, is_session_start_envelope
    )
    session_request, remaining = extract_request(remaining, is_session_envelope)
    multipart = remaining[0][0]
    session = session_request.get_data()
    if build_args.get("SENTRY_TRANSPORT_COMPRESSION") == "On":
        assert_gzip_file_header(session)

    envelope = Envelope.deserialize(session)
    assert_session(envelope, {"status": "crashed", "errors": 1})
    expect_attachments = not any(arg in run_args for arg in ("before-send", "on-crash"))
    cleared = "clear-attachments" in run_args
    attachments = assert_crashpad_upload(
        multipart,
        expect_attachment=expect_attachments,
        expect_view_hierarchy=expect_attachments and not cleared,
        breadcrumb_count=101,
        expect_byte_attachment=expect_attachments and not cleared,
    )
    callback = next(
        (arg for arg in run_args if arg in ("before-send", "on-crash")), None
    )
    if callback:
        assert json.loads(attachments.callback)["level"] == "fatal"
    else:
        assert attachments.callback is None
    event_id = attachments.event["event_id"]
    if sys.platform == "win32":
        minidump = tmp_path / ".sentry-native" / "reports" / f"{event_id}.dmp"
    else:
        minidump = tmp_path / ".sentry-native" / "completed" / f"{event_id}.dmp"
    assert wait_for_file(minidump)


@pytest.mark.parametrize(
    "stack_size",
    [
        None,  # uses default of 64KiB
        pytest.param(
            "24",
            marks=pytest.mark.skipif(
                sys.platform != "win32",
                reason="handler stack size parameterization tests stack guarantee on windows only",
            ),
        ),
        pytest.param(
            "32",
            marks=pytest.mark.skipif(
                sys.platform != "win32",
                reason="handler stack size parameterization tests stack guarantee on windows only",
            ),
        ),
    ],
)
@flaky(max_runs=3)
def test_crashpad_dumping_stack_overflow(cmake, httpserver, stack_size):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})

    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))
    if stack_size:
        env["SENTRY_HANDLER_STACK_SIZE"] = stack_size
    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")
    httpserver.expect_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run(
            tmp_path,
            "sentry_test_integration",
            [
                "log",
                "start-session",
                "flush",
                "attachment",
                "attach-view-hierarchy",
                "crashpad-wait-for-upload",
                "stack-overflow",
            ],
            expect_failure=True,
            env=env,
        )

    assert waiting.result

    # the session crash heuristic on Mac uses timestamps, so make sure we have
    # a small delay here
    time.sleep(1)

    run(tmp_path, "sentry_test_integration", ["log", "no-setup"], env=env)

    # the start update, the crashed session and the minidump
    assert len(httpserver.log) == 3
    _start_request, remaining = extract_request(
        httpserver.log, is_session_start_envelope
    )
    session_request, remaining = extract_request(remaining, is_session_envelope)
    multipart = remaining[0][0]
    session = session_request.get_data()

    envelope = Envelope.deserialize(session)
    assert_session(envelope, {"status": "crashed", "errors": 1})
    assert_crashpad_upload(
        multipart, expect_attachment=True, expect_view_hierarchy=True
    )


@pytest.mark.skipif(not has_oom, reason="OOM test unreliable in this environment")
def test_crashpad_oom(cmake, httpserver):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})

    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))
    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")
    httpserver.expect_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run(
            tmp_path,
            "sentry_test_integration",
            ["log", "start-session", "flush", "oom"],
            expect_failure=True,
            env=env,
        )

    assert waiting.result

    time.sleep(1)

    run(tmp_path, "sentry_test_integration", ["log", "no-setup"], env=env)

    # the start update, the crashed session and the minidump
    assert len(httpserver.log) == 3
    _start_request, remaining = extract_request(
        httpserver.log, is_session_start_envelope
    )
    session_request, remaining = extract_request(remaining, is_session_envelope)
    multipart = remaining[0][0]
    envelope = Envelope.deserialize(session_request.get_data())
    assert_session(envelope, {"status": "crashed", "errors": 1})
    assert_crashpad_upload(multipart)


@pytest.mark.skipif(
    sys.platform == "darwin",
    reason="crashpad doesn't provide SetFirstChanceExceptionHandler on macOS",
)
@pytest.mark.parametrize(
    "run_args",
    [(["discarding-before-send"]), (["discarding-on-crash"])],
)
def test_crashpad_non_dumping_crash(cmake, httpserver, run_args):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})

    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))
    httpserver.expect_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=5, raise_assertions=False) as waiting:
        run(
            tmp_path,
            "sentry_test_integration",
            [
                "log",
                "start-session",
                "flush",
                "attachment",
                "overflow-breadcrumbs",
                "crash",
            ]
            + run_args,
            expect_failure=True,
            env=env,
        )

    assert waiting.result is False

    # the session crash heuristic on Mac uses timestamps, so make sure we have
    # a small delay here
    time.sleep(1)

    run(tmp_path, "sentry_test_integration", ["log", "no-setup"], env=env)

    # the start update and the abnormal session
    assert len(httpserver.log) == 2
    _start_request, output = split_log_request_cond(
        httpserver.log, is_session_start_envelope
    )
    envelope = Envelope.deserialize(output.get_data())

    assert_session(envelope, {"status": "abnormal", "errors": 0})


@pytest.mark.skipif(
    sys.platform == "linux", reason="linux clears the signal handlers on shutdown"
)
def test_crashpad_crash_after_shutdown(cmake, httpserver):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})

    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))
    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run(
            tmp_path,
            "sentry_test_integration",
            ["log", "crash-after-shutdown"],
            expect_failure=True,
            env=env,
        )

    assert waiting.result

    # the session crash heuristic on Mac uses timestamps, so make sure we have
    # a small delay here
    time.sleep(1)

    run(tmp_path, "sentry_test_integration", ["log", "no-setup"], env=env)

    assert len(httpserver.log) == 1

    assert_crashpad_upload(httpserver.log[0][0])


@pytest.mark.skipif(not flushes_state, reason="test needs state flushing")
def test_crashpad_dump_inflight(cmake, httpserver):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})

    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))
    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")
    httpserver.expect_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run(
            tmp_path,
            "sentry_test_integration",
            ["log", "capture-multiple", "crash"],
            expect_failure=True,
            env=env,
        )

    assert waiting.result

    run(tmp_path, "sentry_test_integration", ["log", "no-setup"], env=env)

    # we trigger 10 normal events, and 1 crash
    assert len(httpserver.log) >= 11


@pytest.mark.skipif(not flushes_state, reason="test needs state flushing")
def test_crashpad_logs_on_crash(cmake, httpserver):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})

    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))
    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")
    httpserver.expect_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run(
            tmp_path,
            "sentry_test_integration",
            ["log", "capture-log", "crash"],
            expect_failure=True,
            env=env,
        )

    assert waiting.result

    run(tmp_path, "sentry_test_integration", ["log", "no-setup"], env=env)

    # we expect 1 envelope with the log, and 1 for the crash
    assert len(httpserver.log) == 2
    logs_request, multipart = split_log_request_cond(httpserver.log, is_logs_envelope)
    logs = logs_request.get_data()

    logs_envelope = Envelope.deserialize(logs)

    assert logs_envelope is not None
    assert_logs(logs_envelope, 1)


@pytest.mark.skipif(not flushes_state, reason="test needs state flushing")
def test_crashpad_logs_and_session_on_crash(cmake, httpserver):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})

    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))
    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")
    httpserver.expect_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run(
            tmp_path,
            "sentry_test_integration",
            ["log", "capture-log", "crash", "start-session", "flush"],
            expect_failure=True,
            env=env,
        )

    assert waiting.result

    run(tmp_path, "sentry_test_integration", ["log", "no-setup"], env=env)

    # we expect 1 envelope with the log, 1 for the session start, 1 for the
    # crash, and 1 for the crashed session
    assert len(httpserver.log) == 4

    logs_request, remaining = extract_request(httpserver.log, is_logs_envelope)
    _start_request, remaining = extract_request(remaining, is_session_start_envelope)
    session_request, remaining = extract_request(remaining, is_session_envelope)
    multipart = remaining[0][0]  # The crash/minidump

    logs_envelope = Envelope.deserialize(logs_request.get_data())
    assert logs_envelope is not None
    assert_logs(logs_envelope, 1)

    session_envelope = Envelope.deserialize(session_request.get_data())
    assert session_envelope is not None


def test_disable_backend(cmake, httpserver):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})

    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))

    with httpserver.wait(timeout=5, raise_assertions=False) as waiting:
        run(
            tmp_path,
            "sentry_test_integration",
            ["disable-backend", "log", "crash"],
            expect_failure=True,
            env=env,
        )

    # crashpad is disabled, and we are only crashing, so we expect the wait to timeout
    assert waiting.result is False

    run(tmp_path, "sentry_test_integration", ["log", "no-setup"], env=env)

    # crashpad is disabled, and we are only crashing, so we expect no requests
    assert len(httpserver.log) == 0


@pytest.mark.skipif(
    sys.platform != "darwin" or not os.getenv("CI"),
    reason="retry mechanism test only runs on macOS in CI",
)
def test_crashpad_retry(cmake, httpserver, unreachable_dsn):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})

    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))
    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")

    # crash but fail to send data
    run(
        tmp_path,
        "sentry_test_integration",
        ["log", "crash"],
        expect_failure=True,
        env=dict(os.environ, SENTRY_DSN=unreachable_dsn),
    )

    assert len(httpserver.log) == 0

    # the handler keeps the report locked until its upload attempt fails
    database = os.path.realpath(tmp_path / ".sentry-native")
    handlers = [
        p
        for p in psutil.process_iter(["cmdline"])
        if any(database in arg for arg in p.info["cmdline"] or [])
    ]
    _, alive = psutil.wait_procs(handlers, timeout=10)
    # killing a lingering handler releases its lock on the report
    for handler in alive:
        try:
            handler.kill()
        except psutil.NoSuchProcess:
            pass
    psutil.wait_procs(alive)

    # don't rmtree here, we don't want to be isolated (example should pick up previous crash from .sentry-native DB)
    # we also sleep to give Crashpad enough time to handle the previous crash
    run(tmp_path, "sentry_test_integration", ["log", "sleep"], env=env)

    assert len(httpserver.log) == 1


@pytest.mark.parametrize(
    "run_args",
    [
        (["crash"]),
    ],
)
def test_crashpad_external_crash_reporter(cmake, httpserver, run_args):
    tmp_path = cmake(
        ["sentry_test_integration", "sentry_crash_reporter"],
        {"SENTRY_BACKEND": "crashpad"},
    )
    db_path = tmp_path / ".sentry-native"
    cache_dir = tmp_path.joinpath(".sentry-native/cache")

    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run(
            tmp_path,
            "sentry_test_integration",
            ["log", "crash-reporter", "cache-keep"] + run_args,
            expect_failure=True,
            env=env,
        )
    assert waiting.result

    # the external reporter sends the crash, so crashpad must not keep the report
    pending_dir = db_path / ("reports" if sys.platform == "win32" else "pending")
    assert not any(pending_dir.glob("*.dmp"))

    assert len(httpserver.log) == 2
    feedback_request, crash_request = split_log_request_cond(
        httpserver.log, is_feedback_envelope
    )
    feedback = feedback_request.get_data()
    crash = crash_request.get_data()

    envelope = Envelope.deserialize(crash)
    assert envelope.headers["cache_dir"] == str(cache_dir)
    assert_meta(envelope, integration="crashpad")
    assert_breadcrumb(envelope)

    envelope = Envelope.deserialize(feedback)
    assert_user_feedback(envelope)


def test_crashpad_external_crash_reporter_consent_revoked(cmake, httpserver):
    """With consent revoked, Crashpad must not launch the external reporter."""
    tmp_path = cmake(
        ["sentry_test_integration", "sentry_crash_reporter"],
        {"SENTRY_BACKEND": "crashpad"},
    )
    db_path = tmp_path / ".sentry-native"
    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))

    run(
        tmp_path,
        "sentry_test_integration",
        [
            "log",
            "crash-reporter",
            "crashpad-wait-for-upload",
            "cache-keep",
            "require-user-consent",
            "user-consent-revoke",
            "crash",
        ],
        expect_failure=True,
        env=env,
    )

    assert len(httpserver.log) == 0
    pending_dir = db_path / ("reports" if sys.platform == "win32" else "pending")
    assert wait_for_file(pending_dir / "*.dmp")


def test_crashpad_external_crash_reporter_consent_revoked_no_cache(cmake, httpserver):
    """With consent revoked and no cache_keep, Crashpad must not upload."""
    tmp_path = cmake(
        ["sentry_test_integration", "sentry_crash_reporter"],
        {"SENTRY_BACKEND": "crashpad"},
    )
    cache_dir = tmp_path / ".sentry-native" / "cache"
    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))

    run(
        tmp_path,
        "sentry_test_integration",
        [
            "log",
            "crash-reporter",
            "crashpad-wait-for-upload",
            "require-user-consent",
            "user-consent-revoke",
            "crash",
        ],
        expect_failure=True,
        env=env,
    )

    assert len(httpserver.log) == 0
    assert not cache_dir.exists() or not any(cache_dir.glob("*.envelope"))


def test_crashpad_external_crash_reporter_consent_flush(cmake, httpserver):
    """Pending crash report uploads once consent is given."""
    tmp_path = cmake(
        ["sentry_test_integration", "sentry_crash_reporter"],
        {"SENTRY_BACKEND": "crashpad"},
    )
    db_path = tmp_path / ".sentry-native"
    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))

    run(
        tmp_path,
        "sentry_test_integration",
        [
            "log",
            "crash-reporter",
            "crashpad-wait-for-upload",
            "cache-keep",
            "http-retry",
            "require-user-consent",
            "user-consent-revoke",
            "crash",
        ],
        expect_failure=True,
        env=env,
    )

    assert len(httpserver.log) == 0
    pending_dir = db_path / ("reports" if sys.platform == "win32" else "pending")
    assert wait_for_file(pending_dir / "*.dmp")

    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")
    with httpserver.wait(timeout=10) as waiting:
        run(
            tmp_path,
            "sentry_test_integration",
            [
                "log",
                "cache-keep",
                "http-retry",
                "require-user-consent",
                "user-consent-give",
            ],
            env=env,
        )
    assert waiting.result
    completed_dir = db_path / ("reports" if sys.platform == "win32" else "completed")
    assert wait_for_file(completed_dir / "*.dmp")


@pytest.mark.skipif(
    sys.platform != "win32" or bool(os.environ.get("TEST_MINGW")),
    reason="Test covers Windows-specific crashes which can only be covered via the Crashpad WER module",
)
@pytest.mark.with_wer
@pytest.mark.parametrize(
    "run_args",
    [
        (["fastfail"]),
    ],
)
def test_crashpad_external_crash_reporter_wer(cmake, httpserver, run_args):
    test_crashpad_external_crash_reporter(cmake, httpserver, run_args)


@pytest.mark.parametrize(
    "cache_args,expect_cache",
    [
        ([], False),
        (["cache-keep"], True),
        (["cache-keep-always"], True),
    ],
)
def test_crashpad_cache_keep(cmake, httpserver, cache_args, expect_cache):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})
    cache_dir = tmp_path.joinpath(".sentry-native/cache")

    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))
    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run(
            tmp_path,
            "sentry_test_integration",
            ["log", "crash"] + cache_args,
            expect_failure=True,
            env=env,
        )
    assert waiting.result

    assert not cache_dir.exists() or len(list(cache_dir.glob("*.envelope"))) == 0

    # upload
    run(
        tmp_path,
        "sentry_test_integration",
        ["log", "no-setup"] + cache_args,
        env=env,
    )

    # cache
    run(
        tmp_path,
        "sentry_test_integration",
        ["log", "no-setup"] + cache_args,
        env=env,
    )

    assert cache_dir.exists() or expect_cache is False
    if expect_cache:
        cache_files = list(cache_dir.glob("*.envelope"))
        assert len(cache_files) == 1
        with open(cache_files[0], "rb") as f:
            envelope = Envelope.deserialize_from(f)
        assert "dsn" in envelope.headers
        assert_meta(envelope, integration="crashpad")
        with pytest.raises(StopIteration):
            assert_minidump(envelope)
        dmp_files = list(cache_dir.glob("*.dmp"))
        assert len(dmp_files) == 1
        assert cache_files[0].stem == dmp_files[0].stem
    else:
        assert not cache_dir.exists() or len(list(cache_dir.glob("*.envelope"))) == 0


def test_crashpad_cache_consent(cmake, httpserver):
    """Crash while consent is revoked + cache_keep: the minidump stays in
    crashpad's pending queue (no upload, not moved to completed). Once
    consent is given, RequestRetry() wakes the handler and the minidump
    is uploaded."""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})
    db_path = tmp_path.joinpath(".sentry-native")
    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))

    # 1) Crash with consent revoked. No upload should happen.
    run(
        tmp_path,
        "sentry_test_integration",
        [
            "log",
            "require-user-consent",
            "user-consent-revoke",
            "cache-keep",
            "crash",
        ],
        expect_failure=True,
        env=env,
    )

    # Give the (out-of-process) handler a moment to write the report.
    time.sleep(1)
    assert len(httpserver.log) == 0

    # On Linux/macOS the database lays out pending/ and completed/ as
    # separate directories; on Windows a single reports/ dir tracks state
    # in metadata, so only assert the dir-based invariants off-Windows.
    if sys.platform != "win32":
        pending_dir = db_path.joinpath("pending")
        completed_dir = db_path.joinpath("completed")
        assert pending_dir.exists()
        assert len(list(pending_dir.glob("*.dmp"))) >= 1
        assert not completed_dir.exists() or not any(completed_dir.glob("*.dmp"))

    # 2) Give consent. The handler should wake via RequestRetry() and upload.
    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")
    with httpserver.wait(timeout=10) as waiting:
        run(
            tmp_path,
            "sentry_test_integration",
            [
                "log",
                "require-user-consent",
                "user-consent-give",
                "cache-keep",
                "no-setup",
            ],
            env=env,
        )
    assert waiting.result


def test_crashpad_cache_offline_mode(cmake, httpserver):
    """Crash while offline mode is enabled + http_retry: the minidump stays in
    crashpad's pending queue. Once offline mode is disabled, RequestRetry()
    wakes the handler and the minidump is uploaded."""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})
    db_path = tmp_path.joinpath(".sentry-native")
    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))

    # 1) Crash while offline. No upload should happen.
    run(
        tmp_path,
        "sentry_test_integration",
        ["log", "http-retry", "offline-mode-enable", "crash"],
        expect_failure=True,
        env=env,
    )

    # Give the (out-of-process) handler a moment to write the report.
    time.sleep(1)
    assert len(httpserver.log) == 0

    if sys.platform != "win32":
        pending_dir = db_path.joinpath("pending")
        completed_dir = db_path.joinpath("completed")
        assert pending_dir.exists()
        assert len(list(pending_dir.glob("*.dmp"))) >= 1
        assert not completed_dir.exists() or not any(completed_dir.glob("*.dmp"))

    # 2) Restart (offline mode is restored from disk) and disable it. The
    #    handler should wake via RequestRetry() and upload.
    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")
    with httpserver.wait(timeout=10) as waiting:
        run(
            tmp_path,
            "sentry_test_integration",
            ["log", "http-retry", "offline-mode-disable", "no-setup"],
            env=env,
        )
    assert waiting.result


def test_crashpad_cache_max_size(cmake, httpserver):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})
    cache_dir = tmp_path.joinpath(".sentry-native/cache")
    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))

    # 5 x 4mb
    for i in range(5):
        httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data(
            "OK"
        )

        with httpserver.wait(timeout=10) as waiting:
            run(
                tmp_path,
                "sentry_test_integration",
                ["log", "cache-keep", "crash"],
                expect_failure=True,
                env=env,
            )
        assert waiting.result

        # upload
        run(
            tmp_path,
            "sentry_test_integration",
            ["log", "cache-keep", "no-setup"],
            env=env,
        )

        # cache
        run(
            tmp_path,
            "sentry_test_integration",
            ["log", "cache-keep", "no-setup"],
            env=env,
        )

        if cache_dir.exists():
            for f in cache_dir.glob("*.envelope"):
                with open(f, "r+b") as file:
                    file.truncate(4 * 1024 * 1024)

    run(
        tmp_path,
        "sentry_test_integration",
        ["log", "cache-keep", "no-setup"],
        env=env,
    )

    # max 16mb
    assert cache_dir.exists()
    cache_files = list(cache_dir.glob("*.envelope"))
    assert len(cache_files) <= 4
    assert sum(f.stat().st_size for f in cache_files) <= 16 * 1024 * 1024


def test_crashpad_cache_max_age(cmake, httpserver):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})
    cache_dir = tmp_path.joinpath(".sentry-native/cache")
    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))

    # 4 crashes that get fully cached
    for i in range(4):
        httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data(
            "OK"
        )

        with httpserver.wait(timeout=10) as waiting:
            run(
                tmp_path,
                "sentry_test_integration",
                ["log", "cache-keep", "crash"],
                expect_failure=True,
                env=env,
            )
        assert waiting.result

        # upload
        run(
            tmp_path,
            "sentry_test_integration",
            ["log", "cache-keep", "no-setup"],
            env=env,
        )

        # cache
        run(
            tmp_path,
            "sentry_test_integration",
            ["log", "cache-keep", "no-setup"],
            env=env,
        )

    # 2,4,6,8 days old
    assert cache_dir.exists()
    cache_files = list(cache_dir.glob("*.envelope"))
    assert len(cache_files) == 4
    for i, f in enumerate(cache_files):
        mtime = time.time() - ((i + 1) * 2 * 24 * 60 * 60)
        os.utime(str(f), (mtime, mtime))

    # 5th crash - only upload, not cached yet
    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run(
            tmp_path,
            "sentry_test_integration",
            ["log", "cache-keep", "crash"],
            expect_failure=True,
            env=env,
        )
    assert waiting.result

    # upload
    run(
        tmp_path,
        "sentry_test_integration",
        ["log", "cache-keep", "no-setup"],
        env=env,
    )

    # 0 days old (caches 5th crash + prunes old files)
    run(
        tmp_path,
        "sentry_test_integration",
        ["log", "cache-keep", "no-setup"],
        env=env,
    )

    # max 5 days
    cache_files = list(cache_dir.glob("*.envelope"))
    assert len(cache_files) == 3
    for f in cache_files:
        assert time.time() - f.stat().st_mtime <= 5 * 24 * 60 * 60


@pytest.mark.skipif(
    sys.platform == "darwin",
    reason="crashpad doesn't provide SetFirstChanceExceptionHandler on macOS",
)
def test_crashpad_restart_on_crash(cmake, httpserver):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})

    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")
    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        # The restarted child inherits stdio, so PIPE waits for it without a sleep.
        run(
            tmp_path,
            "sentry_test_integration",
            ["crash", "restart-on-crash"],
            expect_failure=True,
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )

    assert waiting.result
    assert len(httpserver.log) == 2
    for req in httpserver.log:
        assert_crashpad_upload(req[0])


def test_crashpad_early_init(cmake):
    tmp_path = cmake(
        ["sentry_early_init"],
        {
            "SENTRY_BACKEND": "crashpad",
            "SENTRY_TRANSPORT": "none",
            "BUILD_SHARED_LIBS": "OFF",
        },
    )

    result = run(
        tmp_path,
        "sentry_early_init",
        [],
    )
    assert result.returncode == 0


@pytest.mark.parametrize("count", [97, 98, 101, 997, 1000, 1097])
@pytest.mark.parametrize(
    "reinstall",
    [
        False,
        pytest.param(
            True,
            marks=pytest.mark.skipif(
                sys.platform != "win32",
                reason="reinstall keeps the handler only on Windows",
            ),
        ),
    ],
)
@pytest.mark.parametrize(
    "crash_arg",
    [
        "crash",
        pytest.param(
            "fastfail",
            marks=[
                pytest.mark.with_wer,
                pytest.mark.skipif(
                    sys.platform != "win32" or bool(os.environ.get("TEST_MINGW")),
                    reason="fast-fail is only available in MSVC Windows builds",
                ),
            ],
        ),
    ],
)
def test_crashpad_breadcrumbs(cmake, httpserver, count, reinstall, crash_arg):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})
    args = [
        "log",
        "overflow-breadcrumbs",
        "breadcrumb-count",
        str(count),
        "crashpad-wait-for-upload",
    ]
    if reinstall:
        args.append("reinstall")

    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run(
            tmp_path,
            "sentry_test_integration",
            [*args, crash_arg],
            expect_failure=True,
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )

    assert waiting.result
    assert len(httpserver.log) == 1
    assert_crashpad_upload(httpserver.log[0][0], breadcrumb_count=count)

    if crash_arg == "fastfail":
        assert wait_for_no_werfault()


@pytest.mark.parametrize("clear", [False, True])
def test_crashpad_acquired_scope(cmake, httpserver, clear):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})
    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")
    args = [
        "log",
        "no-setup",
        "attachment",
        "acquire-scope",
        "crashpad-wait-for-upload",
        "crash",
    ]
    if clear:
        args.append("clear-scope")
    with httpserver.wait(timeout=10) as waiting:
        run(
            tmp_path,
            "sentry_test_integration",
            args,
            expect_failure=True,
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result

    attachments = assert_crashpad_upload(
        httpserver.log[0][0],
        expect_attachment=True,
        expect_breadcrumbs=False,
        expect_default_scope=False,
        expect_byte_attachment=not clear,
    )
    event = attachments.event
    assert event["release"] == ("test-example-release" if clear else "scope-release")
    assert event["environment"] == ("development" if clear else "scope-environment")
    assert ("acquired" in event.get("tags", {})) == (not clear)
    assert any(
        crumb.get("message") == "acquired breadcrumb"
        for crumb in attachments.breadcrumb1 + attachments.breadcrumb2
    ) == (not clear)
    if not clear:
        assert event["user"]["id"] == "scope-user"


def start_until_handler(tmp_path, args, env=None):
    # sentry_init flushes the scope to the handler before it processes old
    # runs. With no-setup, nothing else reaches the handler until the fixture's
    # sleep ends, which leaves the test time to stall it before the scope
    # updates that follow. The handler inherits stdout, so the output goes to a
    # file instead of a pipe.
    log_path = tmp_path / "stalled-handler.log"
    with open(log_path, "w") as log:
        child = subprocess.Popen(
            [
                *run_command(str(tmp_path / "sentry_test_integration")),
                "log",
                "no-setup",
                "sleep",
            ]
            + args,
            cwd=tmp_path,
            env=env,
            stdout=log,
            stderr=subprocess.STDOUT,
        )
    try:
        assert wait_for(
            lambda: "processing and pruning old runs"
            in log_path.read_text(encoding="utf-8", errors="replace")
        )
        handler = next(
            p
            for p in psutil.Process(child.pid).children()
            if p.name() == "crashpad_handler.exe"
        )
    except BaseException:
        child.kill()
        raise
    return child, handler


@pytest.mark.skipif(
    sys.platform != "win32",
    reason="only Windows sends scope updates to the handler over its pipe",
)
def test_crashpad_suspended_handler(cmake):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})

    child, handler = start_until_handler(tmp_path, ["open-transaction"])
    handler.suspend()
    try:
        # two scope updates, each given up after 5 seconds
        child.wait(timeout=40)
    finally:
        child.kill()
        handler.resume()

    assert child.returncode == 0


@pytest.mark.skipif(
    sys.platform != "win32",
    reason="only Windows sends scope updates to the handler over its pipe",
)
def test_crashpad_busy_handler_crash(cmake, httpserver):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "crashpad"})

    httpserver.expect_oneshot_request("/api/123456/minidump/").respond_with_data("OK")

    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))
    child, handler = start_until_handler(tmp_path, ["crash"], env)
    instances = []
    try:
        pipe = next(
            name
            for name in os.listdir("\\\\.\\pipe\\")
            if name.startswith(f"crashpad_{child.pid}_")
        )
        # occupy both of the handler's pipe instances
        for _ in range(2):
            instances.append(open(f"\\\\.\\pipe\\{pipe}", "r+b", buffering=0))
        with httpserver.wait(timeout=30) as waiting:
            child.wait(timeout=30)
    finally:
        child.kill()
        # a late upload would reach the next test's server
        try:
            handler.kill()
        except psutil.NoSuchProcess:
            pass
        for instance in instances:
            instance.close()
        print(
            (tmp_path / "stalled-handler.log").read_text(
                encoding="utf-8", errors="replace"
            )
        )

    assert waiting.result
    assert len(httpserver.log) == 1
    assert_crashpad_upload(
        httpserver.log[0][0], expect_breadcrumbs=False, expect_default_scope=False
    )
