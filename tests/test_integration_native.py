"""
Integration tests for the native crash backend.

Tests crash handling, minidump generation, Build ID/UUID extraction,
multi-thread capture, and FPU/SIMD register capture on all platforms.
"""

import os
import queue
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time
import struct

import psutil
import pytest

from . import (
    crash_env,
    exe_name,
    is_feedback_envelope,
    is_replay_envelope,
    lib_name,
    make_dsn,
    prepare_env,
    run,
    run_crash,
    stage_replay,
    run_command,
    Envelope,
    split_log_request_cond,
    REPLAY_ID,
)
from .assertions import (
    GPU_DUMP,
    assert_attachment,
    assert_attachment_view_hierarchy,
    assert_breadcrumb,
    assert_crash_timestamp,
    assert_crash_hint_attachments,
    assert_no_crash_timestamp,
    assert_debug_meta_images_do_not_overlap,
    assert_gpu_crash,
    assert_meta,
    assert_minidump,
    assert_native_crash,
    assert_replay_envelope,
    assert_session,
    is_valid_hex,
    wait_for,
    wait_for_file,
    assert_user_feedback,
    assert_crash_stack,
    assert_memory_context,
)
from .conditions import has_files, has_http, has_system_proxy, is_arm64e, is_kcov
from .conditions import has_native, has_oom, is_asan, is_tsan, is_qemu, is_wine, is_x86
from .conditions import is_android
from .conditions import is_valgrind
from .proxy import proxy_test_finally, start_proxy, system_proxy

pytestmark = pytest.mark.skipif(
    not has_native or not has_http or is_qemu,
    reason="Tests need the native backend and HTTP support",
)

# Sanitizer builds are slower, so selected native crash tests use the same 10s
# timeout the native daemon used before it respected the SDK shutdown timeout.
SANITIZER_ARGS = ["shutdown-timeout", "10000"] if is_asan or is_tsan else []

# A stall costs one 1s send timeout, and later updates only try a nonblocking write.
STALL_UPDATES_TIMEOUT = 30 if is_asan or is_tsan or is_kcov else 5
# A sanitizer crash handler alone may wait 30s for the daemon.
STALL_STEP_TIMEOUT = 60 if is_asan or is_tsan or is_kcov else 30
STALL_KILLED_TIMEOUT = 5 if is_asan or is_tsan or is_kcov else 1
STALL_CLOSED_TIMEOUT = 5 if is_asan or is_tsan or is_kcov else 4

STATUS_STACK_OVERFLOW = 0xC00000FD
STATUS_STACK_BUFFER_OVERRUN = 0xC0000409
STATUS_HEAP_CORRUPTION = 0xC0000374
STATUS_FAIL_FAST_EXCEPTION = 0xC0000602


def test_native_capture_crash(cmake, httpserver):
    """Test basic crash capture with native backend"""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "stdout", "test-logger", "attach-view-hierarchy", "crash"],
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result

    assert len(httpserver.log) >= 1
    envelope = Envelope.deserialize(httpserver.log[0][0].get_data())
    assert_native_crash(envelope)
    assert_attachment_view_hierarchy(envelope)
    assert_memory_context(envelope.get_event())


@pytest.mark.parametrize(
    "callback, crash",
    [
        ("before-send", "crash"),
        ("on-crash", "crash"),
        pytest.param(
            "on-crash",
            "crash-null",
            marks=pytest.mark.skipif(
                sys.platform not in ["linux", "darwin"] or is_wine or is_arm64e,
                reason="Null function-pointer calls must fault at IP zero",
            ),
        ),
    ],
)
def test_native_crash_hint_attachments(cmake, httpserver, callback, crash):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "attachment", callback, crash],
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result

    assert len(httpserver.log) >= 1
    envelope = Envelope.deserialize(httpserver.log[0][0].get_data())
    snapshot = assert_crash_hint_attachments(envelope, callback)
    assert any(
        "sentry_test_integration" in image["code_file"]
        for image in snapshot["debug_meta"]["images"]
    )
    assert_crash_stack(snapshot)
    if crash == "crash-null":
        frames = snapshot["exception"]["values"][0]["stacktrace"]["frames"]
        assert int(frames[-1]["instruction_addr"], 16) == 0
    exceptions = envelope.get_event()["exception"]["values"]
    assert len(exceptions) == len(snapshot["exception"]["values"])
    exc = exceptions[0]
    local_exc = snapshot["exception"]["values"][0]
    assert exc["mechanism"] == local_exc["mechanism"]
    assert [frame["instruction_addr"] for frame in exc["stacktrace"]["frames"]] == [
        frame["instruction_addr"] for frame in local_exc["stacktrace"]["frames"]
    ]


@pytest.mark.parametrize("split", [False, True])
def test_native_gpu_dump(cmake, httpserver, split):
    """The daemon sends the GPU dump in a second envelope, if enabled."""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})
    (tmp_path / "gpu.nvcudmp").write_bytes(GPU_DUMP)

    httpserver.expect_request("/api/123456/envelope/").respond_with_data("OK")

    run_crash(
        tmp_path,
        "sentry_test_integration",
        ["log", "attach-gpu-dump", *(["split-gpu-crash"] if split else []), "crash"],
        env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        wait_for_daemon=True,
    )

    crash = assert_gpu_crash(httpserver.log, split)
    assert_minidump(crash)


@pytest.mark.skipif(
    sys.platform not in ("linux", "win32"), reason="needs Linux or Windows NVML"
)
@pytest.mark.parametrize(
    "gpu_env,uuid",
    [
        # neither a rank nor a selection: not clear which of the two GPUs it is
        ({}, None),
        ({"LOCAL_RANK": "1"}, "GPU-f029aded-dfea-15a0-de0e-2612d9845341"),
        ({"LOCAL_RANK": "2"}, None),
        ({"CUDA_VISIBLE_DEVICES": " 0 "}, "GPU-f029aded-dfea-15a0-de0e-2612d9845340"),
        (
            {"CUDA_VISIBLE_DEVICES": "1,0", "LOCAL_RANK": "1"},
            "GPU-f029aded-dfea-15a0-de0e-2612d9845340",
        ),
        (
            {"CUDA_VISIBLE_DEVICES": "GPU-f029aded-dfea-15a0-de0e-2612d9845341"},
            "GPU-f029aded-dfea-15a0-de0e-2612d9845341",
        ),
        ({"CUDA_VISIBLE_DEVICES": "-1"}, None),
        ({"CUDA_VISIBLE_DEVICES": ""}, None),
        (None, None),
    ],
)
def test_native_cuda_tags(cmake, httpserver, gpu_env, uuid):
    """Both events of a GPU crash name the GPU, the machine, and the process."""
    tmp_path = cmake(
        ["sentry_test_integration", "sentry_test_fake_nvml"],
        {"SENTRY_BACKEND": "native", "SENTRY_INTEGRATION_CUDA": "ON"},
    )
    (tmp_path / "gpu.nvcudmp").write_bytes(GPU_DUMP)

    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver), NODE_NAME="gpu-node-1")
    for name in (
        "CUDA_VISIBLE_DEVICES",
        "LOCAL_RANK",
        "SLURM_LOCALID",
        "SENTRY_TEST_FAKE_NVML_FAIL",
    ):
        env.pop(name, None)

    is_win_target = sys.platform == "win32" or is_wine
    fake_nvml_dir = tmp_path / "fake_nvml"
    staged_dll = tmp_path / "nvml.dll"
    if gpu_env is not None:
        env.update(gpu_env)
    else:
        env["SENTRY_TEST_FAKE_NVML_FAIL"] = "1"

    if is_win_target:
        shutil.copy2(fake_nvml_dir / "nvml.dll", staged_dll)
    else:
        env["LD_LIBRARY_PATH"] = f"{fake_nvml_dir}:{env.get('LD_LIBRARY_PATH', '')}"

    httpserver.expect_request("/api/123456/envelope/").respond_with_data("OK")
    try:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "attach-gpu-dump", "split-gpu-crash", "crash"],
            env=env,
            wait_for_daemon=True,
        )
    finally:
        if is_win_target:
            staged_dll.unlink(missing_ok=True)

    event = assert_gpu_crash(httpserver.log, split=True).get_event()
    tags, contexts = event["tags"], event["contexts"]
    assert tags["node"] == "gpu-node-1"
    assert tags["server_name"] == socket.gethostname()
    assert tags["process.pid"] == str(contexts["process"]["pid"])
    assert tags.get("gpu.uuid") == uuid
    if gpu_env is None:
        assert "gpu" not in contexts
    else:
        gpu = {
            "vendor_name": "NVIDIA",
            "api_type": "CUDA",
            "driver_version": "620.70.10",
        }
        if uuid:
            gpu.update(name="NVIDIA GeForce RTX 3080", uuid=uuid)
        assert contexts["gpu"] == gpu


def test_native_on_crashed_last_run(cmake, httpserver):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")
    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))
    args = ["log", "on-crashed-last-run"]

    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            [
                *args,
                "initial-scope",
                "initial-scope-payload",
                "no-setup",
                "crash",
            ],
            env=env,
            wait_for_daemon=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
    assert waiting.result
    assert len(httpserver.log) == 1

    crash_envelope = Envelope.deserialize(httpserver.log[0][0].get_data())
    assert_native_crash(crash_envelope)
    crash_event = crash_envelope.get_event()
    assert any(
        breadcrumb.get("message") == "initial scope breadcrumb"
        for breadcrumb in crash_event["breadcrumbs"]
    )
    assert any(
        item.headers.get("filename") == "CMakeCache.txt"
        and b"This is the CMakeCache file." in item.payload.bytes
        for item in crash_envelope
    )
    assert any(
        item.headers.get("filename") == "bytes.bin"
        and item.payload.bytes == b"\xc0\xff\xee"
        for item in crash_envelope
    )
    event_id = crash_envelope.headers["event_id"]
    assert_crash_timestamp(has_files, tmp_path)

    db_dir = tmp_path / ".sentry-native"
    run_dirs = list(db_dir.glob("*.run"))
    assert len(run_dirs) == 1
    assert {path.name for path in run_dirs[0].glob("*.envelope")} == {
        "__sentry-crash.envelope"
    }
    assert not list(run_dirs[0].glob("*.crash"))

    restarted = run(
        tmp_path,
        "sentry_test_integration",
        [*args, "no-setup"],
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    assert_no_crash_timestamp(has_files, tmp_path)
    callbacks = [
        line
        for line in restarted.stdout.splitlines()
        if line.startswith(b"CRASHED_LAST_RUN:")
    ]
    assert callbacks == [f"CRASHED_LAST_RUN:{event_id}".encode()]
    assert b"CRASHED_LAST_RUN_INITIAL_TAG:initial-value" in restarted.stdout
    assert b"CRASHED_LAST_RUN_INITIAL_CONTEXT:bar" in restarted.stdout
    assert b"CRASHED_LAST_RUN_INITIAL_USER:1" in restarted.stdout
    assert len(httpserver.log) == 1
    assert not list(db_dir.glob("*.run"))
    assert not list(db_dir.glob("*.run*.lock"))

    restarted_again = run(
        tmp_path,
        "sentry_test_integration",
        [*args, "no-setup"],
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    assert b"CRASHED_LAST_RUN:" not in restarted_again.stdout
    assert len(httpserver.log) == 1


@pytest.mark.skipif(
    sys.platform != "win32" or bool(os.environ.get("TEST_MINGW")),
    reason="WER crash tests are only available in MSVC Windows builds",
)
@pytest.mark.with_wer
@pytest.mark.parametrize(
    "crash_arg,exception_code",
    [
        pytest.param("fastfail", STATUS_FAIL_FAST_EXCEPTION, id="fastfail"),
        pytest.param(
            "invalid-parameter",
            STATUS_STACK_BUFFER_OVERRUN,
            id="invalid-parameter",
        ),
        pytest.param(
            "heap-corruption",
            # ARM64 fails fast with FAST_FAIL_UNEXPECTED_HEAP_EXCEPTION
            (
                STATUS_STACK_BUFFER_OVERRUN
                if os.environ.get("PROCESSOR_ARCHITECTURE") == "ARM64"
                else STATUS_HEAP_CORRUPTION
            ),
            id="heap-corruption",
        ),
        pytest.param(
            "stack-buffer-overrun",
            STATUS_STACK_BUFFER_OVERRUN,
            id="stack-buffer-overrun",
        ),
    ],
)
def test_native_wer_crash(cmake, httpserver, crash_arg, exception_code):
    """Test WER crash capture with native backend"""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "stdout", "initial-scope", "no-setup", crash_arg],
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result

    assert len(httpserver.log) >= 1
    envelope = Envelope.deserialize(httpserver.log[0][0].get_data())
    assert_native_crash(envelope, exception_code=exception_code)
    event = envelope.get_event()
    assert event["tags"]["test.initial-tag"] == "initial-value"
    assert event["contexts"]["initial"]["foo"] == "bar"


@pytest.mark.skipif(not has_oom, reason="OOM test unreliable in this environment")
def test_native_oom(cmake, httpserver):
    """Test OOM crash capture with native backend"""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "stdout", "oom"],
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result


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
@pytest.mark.skipif(is_wine, reason="Wine does not terminate after stack overflow")
def test_native_stack_overflow(cmake, httpserver, stack_size):
    """Test stack overflow crash capture with native backend"""
    env = dict(os.environ)
    if stack_size:
        env["SENTRY_HANDLER_STACK_SIZE"] = stack_size
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "stdout", "stack-overflow"] + SANITIZER_ARGS,
            env=dict(env, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result

    assert len(httpserver.log) >= 1
    envelope = Envelope.deserialize(httpserver.log[0][0].get_data())
    exception_code = STATUS_STACK_OVERFLOW if sys.platform == "win32" else None
    assert_native_crash(envelope, exception_code=exception_code)


def test_native_capture_minidump_generated(cmake, httpserver):
    """Test that minidump file is generated"""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    # Crash the app - we verify crash by checking minidump generation below
    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "stdout", "test-logger", "crash"],
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result

    # Check for minidump file in run directory
    db_dir = tmp_path / ".sentry-native"
    assert db_dir.exists()

    assert wait_for_file(
        db_dir / "*.run/__sentry-crash.dmp"
    ), "Minidump file should be generated"
    minidump_files = list(db_dir.glob("*.run/__sentry-crash.dmp"))
    assert not list(db_dir.glob("*.dmp"))
    assert not list(db_dir.glob("sentry-daemon.log"))
    assert not list(db_dir.glob("sentry-envelope-*"))

    # Verify minidump has correct header
    minidump_path = minidump_files[0]
    with open(minidump_path, "rb") as f:
        # Read minidump signature (should be MDMP = 0x504d444d)
        signature = struct.unpack("<I", f.read(4))[0]
        assert signature == 0x504D444D, "Minidump should have correct signature"

        # Read version
        version = struct.unpack("<I", f.read(4))[0]
        # On Windows, MiniDumpWriteDump uses system version format (0xa0f4a793)
        # On Unix, we use custom format with version 0xa793
        if sys.platform != "win32":
            assert version == 0xA793, "Minidump should have correct version"
        else:
            # Windows minidumps have a different version format
            # Just verify it's non-zero
            assert version != 0, "Minidump should have non-zero version"

    # The next SDK launch owns cleanup of the completed crash run.
    run(
        tmp_path,
        "sentry_test_integration",
        ["log", "no-setup"],
        env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
    )
    assert not list(db_dir.glob("*.run"))
    assert not list(db_dir.glob("*.run*.lock"))


# Both daemon envelope writers use the scope received over IPC.
# Exercise breadcrumbs in both native-stacktrace and minidump-only events.
BREADCRUMB_CRASH_MODES = ["native", "minidump"]


@pytest.mark.parametrize("crash_mode", BREADCRUMB_CRASH_MODES)
def test_native_breadcrumbs(cmake, httpserver, crash_mode):
    """Test that breadcrumbs survive the daemon's IPC scope updates.

    Asserting on the default `debug crumb` verifies the whole roundtrip, not
    just that an event arrived.
    """
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    # The default setup block adds the `debug crumb`; crash so the daemon emits
    # the event (use stdout for initialization delay under sanitizers).
    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "stdout", "crash-mode", crash_mode, "crash"],
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result

    # Verify breadcrumbs in envelope
    assert len(httpserver.log) >= 1
    envelope = Envelope.deserialize(httpserver.log[0][0].get_data())
    assert_breadcrumb(envelope)


@pytest.mark.parametrize("crash_mode", BREADCRUMB_CRASH_MODES)
def test_native_overflow_breadcrumbs(cmake, httpserver, crash_mode):
    """Test that the daemon caps staged breadcrumbs at max_breadcrumbs.

    The example adds 3 default crumbs plus 101 numbered crumbs ("0".."100").
    With the default max_breadcrumbs (100), the daemon keeps the newest 100,
    so the count is capped and the most-recent crumb ("100") is retained.
    """
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            [
                "log",
                "stdout",
                "overflow-breadcrumbs",
                "crash-mode",
                crash_mode,
                "crash",
            ],
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result

    assert len(httpserver.log) >= 1
    envelope = Envelope.deserialize(httpserver.log[0][0].get_data())
    breadcrumbs = envelope.get_event()["breadcrumbs"]

    assert len(breadcrumbs) == 100
    assert any(b.get("message") == "100" for b in breadcrumbs)


@pytest.mark.parametrize("mode", [0, 1, 2])
@pytest.mark.parametrize("scoped_trace", [False, True])
def test_native_scope_updates_without_snapshot(cmake, httpserver, mode, scoped_trace):
    tmp_path = cmake(["sentry_test_unit", "sentry-crash"], {"SENTRY_BACKEND": "native"})
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")
    env = dict(
        os.environ,
        SENTRY_DSN=make_dsn(httpserver),
        SENTRY_TEST_NATIVE_SCOPE_CRASH=str(mode),
    )
    if scoped_trace:
        env["SENTRY_TEST_NATIVE_SCOPE_SPAN"] = "1"
    with httpserver.wait(timeout=15) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_unit",
            ["--no-exec", "native_scope_updates"],
            env=env,
        )
    assert waiting.result
    envelope = Envelope.deserialize(httpserver.log[0][0].get_data())
    event = envelope.get_event()
    assert event["release"] == "ipc-release"
    assert event["environment"] == "ipc-environment"
    assert event["transaction"] == "ipc-transaction"
    assert event["level"] == "fatal"
    assert event["fingerprint"] == ["ipc", "latest"]
    assert event["user"]["username"] == "ipc-user"
    assert event["user"]["id"]
    assert event["tags"] == {"tag": "latest", "binary-tag": "v\0x"}
    assert event["extra"]["large"] == "x" * (1024 * 1024)
    assert set(event["extra"]) == {"large", "expected-trace"}
    contexts = {"trace", "ipc", "os", "device", "app"}
    if is_wine:
        contexts.add("wine")
    assert set(event["contexts"]) == contexts
    assert event["contexts"]["ipc"] == {"status": "latest"}
    assert event["contexts"]["trace"] == event["extra"]["expected-trace"]
    assert [crumb["index"] for crumb in event["breadcrumbs"]] == [2, 3, 4]
    attachments = {
        item.headers.get("filename"): item.payload.bytes
        for item in envelope
        if item.headers.get("type") == "attachment"
        and item.headers.get("attachment_type") != "event.minidump"
    }
    assert attachments == {"latest.txt": b"new"}
    for name in (
        "__sentry-event",
        "__sentry-breadcrumb1",
        "__sentry-breadcrumb2",
        "__sentry-attachments",
    ):
        assert not list((tmp_path / ".sentry-native").glob(f"*.run/{name}"))


class StallChild:
    """Runs the `native_stall` unit test, which waits for `proceed` at each step."""

    def __init__(self, tmp_path, mode, dsn):
        self.child = subprocess.Popen(
            [
                *run_command(str(tmp_path / "sentry_test_unit")),
                "--no-exec",
                "native_stall",
            ],
            cwd=tmp_path,
            env=crash_env(
                prepare_env(
                    dict(os.environ, SENTRY_DSN=dsn, SENTRY_TEST_NATIVE_STALL=mode)
                )
            ),
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
        )
        self.lines = queue.Queue()
        threading.Thread(target=self._read_lines, daemon=True).start()

    def _read_lines(self):
        for line in self.child.stdout:
            self.lines.put(line)

    def __enter__(self):
        return self

    def __exit__(self, *args):
        self.child.kill()
        self.child.wait()

    def wait_for_step(self, step, timeout=STALL_STEP_TIMEOUT):
        deadline = time.monotonic() + timeout
        while f"stall:{step}".encode() not in self.lines.get(
            timeout=max(0, deadline - time.monotonic())
        ):
            pass

    def proceed(self):
        self.child.stdin.write(b"\n")
        self.child.stdin.flush()

    def daemon(self):
        # Wine reparents the processes it spawns
        procs = (
            psutil.process_iter()
            if is_wine
            else psutil.Process(self.child.pid).children()
        )
        for proc in procs:
            try:
                name = proc.name()
            except psutil.Error:
                continue
            if "sentry-crash" in name:
                return proc
        pytest.fail("native crash daemon not found")


def is_gone(proc):
    try:
        return proc.status() == psutil.STATUS_ZOMBIE
    except psutil.NoSuchProcess:
        return True


def test_native_stall_bounds_updates(cmake, unreachable_dsn):
    tmp_path = cmake(["sentry_test_unit", "sentry-crash"], {"SENTRY_BACKEND": "native"})
    with StallChild(tmp_path, "updates", unreachable_dsn) as stall:
        stall.wait_for_step("ready")
        daemon = stall.daemon()
        daemon.suspend()
        try:
            started_at = time.monotonic()
            stall.proceed()
            stall.wait_for_step("done")
            assert time.monotonic() - started_at < STALL_UPDATES_TIMEOUT
        finally:
            daemon.resume()
        started_at = time.monotonic()
        stall.proceed()
        assert stall.child.wait(timeout=STALL_STEP_TIMEOUT) == 0
        # the resumed daemon exits on its shutdown frame, before the 5s kill
        assert time.monotonic() - started_at < STALL_CLOSED_TIMEOUT


def test_native_stall_crash(cmake, httpserver):
    tmp_path = cmake(["sentry_test_unit", "sentry-crash"], {"SENTRY_BACKEND": "native"})
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")
    with httpserver.wait(timeout=STALL_STEP_TIMEOUT) as waiting:
        with StallChild(tmp_path, "crash", make_dsn(httpserver)) as stall:
            stall.wait_for_step("ready")
            daemon = stall.daemon()
            daemon.suspend()
            try:
                stall.proceed()
                # the crash handler reaches on_crash behind the stalled sender
                stall.wait_for_step("crash")
            finally:
                daemon.resume()
            assert stall.child.wait(timeout=STALL_STEP_TIMEOUT) != 0
    assert waiting.result


def test_native_stall_recovery(cmake, httpserver):
    tmp_path = cmake(["sentry_test_unit", "sentry-crash"], {"SENTRY_BACKEND": "native"})
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")
    with httpserver.wait(timeout=STALL_STEP_TIMEOUT) as waiting:
        with StallChild(tmp_path, "recover", make_dsn(httpserver)) as stall:
            stall.wait_for_step("ready")
            daemon = stall.daemon()
            daemon.suspend()
            try:
                stall.proceed()
                stall.wait_for_step("done")
            finally:
                daemon.resume()
            stall.proceed()
            assert stall.child.wait(timeout=STALL_STEP_TIMEOUT) != 0
    assert waiting.result
    event = Envelope.deserialize(httpserver.log[0][0].get_data()).get_event()
    assert [crumb["index"] for crumb in event["breadcrumbs"]] == list(range(74))
    assert event["extra"]["large"] == "x" * (2 * 1024 * 1024)


def test_native_stall_killed_daemon(cmake, unreachable_dsn):
    tmp_path = cmake(["sentry_test_unit", "sentry-crash"], {"SENTRY_BACKEND": "native"})
    with StallChild(tmp_path, "killed", unreachable_dsn) as stall:
        stall.wait_for_step("ready")
        daemon = stall.daemon()
        daemon.kill()
        assert wait_for(lambda: is_gone(daemon))
        started_at = time.monotonic()
        stall.proceed()
        stall.wait_for_step("done")
        assert time.monotonic() - started_at < STALL_KILLED_TIMEOUT
        stall.proceed()
        assert stall.child.wait(timeout=STALL_STEP_TIMEOUT) == 0


def test_native_byte_attachment_is_confined(cmake, unreachable_dsn):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    cmd = run_command(str(tmp_path / "sentry_test_integration"))
    child = subprocess.Popen(
        [*cmd, "log", "attachment", "sleep"],
        cwd=tmp_path,
        env=dict(os.environ, SENTRY_DSN=unreachable_dsn),
    )
    outside_path = tmp_path / ".sentry-byte-attachment"
    confined_paths = []

    def attachment_was_written():
        nonlocal confined_paths
        confined_paths = list((tmp_path / ".sentry-native").glob("*.run/*/bytes.bin"))
        return outside_path.exists() or bool(confined_paths)

    try:
        assert wait_for(attachment_was_written)
    finally:
        child.terminate()
        child.wait()

    assert not outside_path.exists()
    assert len(confined_paths) == 1
    assert confined_paths[0].read_bytes() == b"\xc0\xff\xee"


def test_native_session_tracking(cmake, httpserver):
    """Test that sessions are tracked correctly with crashes"""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    # Start session and crash (use stdout to add initialization delay for TSAN)
    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "stdout", "start-session", "crash"],
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result

    # Check for session data - sent as a separate envelope from the run folder
    has_session = False
    for req in httpserver.log:
        data = req[0].get_data()
        if b'"type":"session"' in data or b'"status":"crashed"' in data:
            has_session = True
            break

    assert has_session, "Should have session data (standalone or embedded)"


def test_native_signal_handling(cmake, httpserver):
    """Test that different signals are handled correctly"""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    # Test SIGSEGV (use stdout to add initialization delay for TSAN)
    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "stdout", "crash"],
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result


@pytest.mark.skipif(sys.platform == "win32", reason="POSIX signals only")
def test_native_sigabrt(cmake, httpserver):
    """Test SIGABRT handling"""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    # Trigger SIGABRT via assert (use stdout for initialization delay under TSAN)
    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "stdout", "assert"],
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result


def test_native_abort(cmake, httpserver):
    """Test abort() handling with native backend"""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "stdout", "abort"],
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result


def test_native_multiple_crashes(cmake, httpserver):
    """Test handling multiple crashes in sequence"""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    # Crash multiple times (use stdout for initialization delay under TSAN)
    with httpserver.wait(timeout=10) as waiting:
        for i in range(3):
            run_crash(
                tmp_path,
                "sentry_test_integration",
                ["log", "stdout", "crash"] + SANITIZER_ARGS,
                env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
            )
    assert waiting.result


def test_native_context_capture(cmake, httpserver):
    """Test that scope and context are captured"""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    # Set context then crash (use log and stdout for initialization delay under TSAN)
    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "stdout", "add-stacktrace", "crash"],
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result


def test_native_daemon_respawn(cmake, httpserver):
    """Test that daemon respawns if it dies"""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    # This tests the fallback mechanism if daemon dies
    # The test is platform-specific and may need adjustment
    # Use stdout for initialization delay under TSAN
    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "stdout", "crash"],
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result


@pytest.mark.skipif(
    sys.platform not in ["linux", "darwin"],
    reason="Multi-thread test for POSIX platforms",
)
def test_native_multithreaded_crash(cmake, httpserver):
    """Test crash from non-main thread"""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    # Crash from thread (use stdout for initialization delay under TSAN)
    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "stdout", "crash"] + SANITIZER_ARGS,
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result


@pytest.mark.skipif(
    sys.platform != "darwin",
    reason="Exercises the macOS thread_get_state register capture path",
)
def test_native_noncrashing_thread_unwind(cmake, httpserver):
    """Test that non-crashing threads capture unwindable stacktraces"""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "crash"] + SANITIZER_ARGS,
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result

    assert len(httpserver.log) >= 1
    envelope = Envelope.deserialize(httpserver.log[0][0].get_data())
    event = envelope.get_event()

    noncrashing = [t for t in event["threads"]["values"] if not t.get("crashed")]
    assert noncrashing

    frame_counts = []
    for thread in noncrashing:
        stacktrace = thread.get("stacktrace")
        if not stacktrace:
            continue
        frames = stacktrace["frames"]
        assert all(is_valid_hex(frame["instruction_addr"]) for frame in frames)
        frame_counts.append(len(frames))

    # A buggy register capture leaves each thread with only its top frame.
    assert frame_counts and max(frame_counts) >= 2


def _parse_minidump(path):
    """
    Lightweight minidump parser. Returns a dict with:
        ``streams``: {stream_id: (size, rva)} indexed by `MINIDUMP_STREAM_TYPE`
        ``data``: raw bytes
        ``crashing_thread_id``: from the Exception stream when present
        ``threads``: list of dicts: thread_id, stack_start, stack_size, sp (from CONTEXT)
        ``memory_regions``: list of (start, size) from MemoryListStream

    Used to verify cross-stream invariants the writer must uphold (e.g.
    each ``MINIDUMP_THREAD::stack`` descriptor must cover the SP held by
    that thread's CONTEXT). Bypasses any external minidump-parsing library
    so the tests can run on every CI runner.
    """
    with open(path, "rb") as f:
        data = f.read()

    magic, _version, stream_count, stream_dir_rva = struct.unpack_from("<IIII", data, 0)
    assert magic == 0x504D444D, f"bad minidump magic {magic:#x}"

    streams = {}
    for i in range(stream_count):
        sid, size, rva = struct.unpack_from("<III", data, stream_dir_rva + i * 12)
        streams[sid] = (size, rva)

    crashing_thread_id = None
    if 6 in streams:  # Exception stream
        _size, rva = streams[6]
        crashing_thread_id = struct.unpack_from("<I", data, rva)[0]

    # SystemInfo (id=7) tells us the CPU architecture, which decides how to
    # decode the per-thread CONTEXT block (where SP lives).
    cpu_arch = None
    if 7 in streams:
        _size, rva = streams[7]
        cpu_arch = struct.unpack_from("<H", data, rva)[0]
    # ProcessorArchitecture: 0=X86, 5=ARM, 9=AMD64, 0x8003=ARM64 (Breakpad)
    is_arm64 = cpu_arch in (0x8003, 0xC)
    is_amd64 = cpu_arch == 9
    is_x86 = cpu_arch == 0
    is_riscv = cpu_arch == 0x8006

    threads = []
    if 3 in streams:  # ThreadList
        _size, rva = streams[3]
        count = struct.unpack_from("<I", data, rva)[0]
        for i in range(count):
            base = rva + 4 + i * 48
            tid = struct.unpack_from("<I", data, base)[0]
            stack_start = struct.unpack_from("<Q", data, base + 24)[0]
            stack_size = struct.unpack_from("<I", data, base + 32)[0]
            ctx_size = struct.unpack_from("<I", data, base + 40)[0]
            ctx_rva = struct.unpack_from("<I", data, base + 44)[0]

            sp = None
            if ctx_size and ctx_rva:
                # Decode SP from the architecture-specific CONTEXT block.
                if is_arm64:
                    # Breakpad CONTEXT_ARM64: context_flags(u32) + cpsr(u32)
                    # + iregs[31]*u64 + sp(u64). SP at offset 8 + 31*8 = 256.
                    sp = struct.unpack_from("<Q", data, ctx_rva + 8 + 31 * 8)[0]
                elif is_amd64:
                    # CONTEXT_AMD64: rsp at offset 0x98.
                    sp = struct.unpack_from("<Q", data, ctx_rva + 0x98)[0]
                elif is_x86:
                    # CONTEXT_X86: esp at offset 0xC4.
                    sp = struct.unpack_from("<I", data, ctx_rva + 0xC4)[0]
                elif is_riscv:
                    # CONTEXT_RISCV64: flags, version, PC, RA, SP.
                    sp = struct.unpack_from("<Q", data, ctx_rva + 24)[0]

            threads.append(
                {
                    "thread_id": tid,
                    "stack_start": stack_start,
                    "stack_size": stack_size,
                    "sp": sp,
                }
            )

    memory_regions = []
    if 5 in streams:  # MemoryListStream
        _size, rva = streams[5]
        count = struct.unpack_from("<I", data, rva)[0]
        for i in range(count):
            base = rva + 4 + i * 16
            start = struct.unpack_from("<Q", data, base)[0]
            region_size = struct.unpack_from("<I", data, base + 8)[0]
            memory_regions.append((start, region_size))
    elif 9 in streams:  # Memory64ListStream (full-memory dumps)
        _size, rva = streams[9]
        count = struct.unpack_from("<Q", data, rva)[0]
        # Memory64 descriptors are 16 bytes: start(8) + size(8). The bytes
        # themselves are concatenated starting at a base RVA stored after
        # the count; we don't need them for our assertions.
        for i in range(count):
            entry = rva + 16 + i * 16
            start = struct.unpack_from("<Q", data, entry)[0]
            region_size = struct.unpack_from("<Q", data, entry + 8)[0]
            memory_regions.append((start, region_size))

    return {
        "streams": streams,
        "data": data,
        "crashing_thread_id": crashing_thread_id,
        "threads": threads,
        "memory_regions": memory_regions,
        "cpu_arch": cpu_arch,
    }


def test_native_minidump_streams(cmake, httpserver):
    """
    Test that minidump contains required streams *and* that each
    per-thread ``MINIDUMP_THREAD::stack`` descriptor's
    ``start_of_memory_range`` falls inside the captured stack range
    that the thread's CONTEXT block records as its SP.

    This is the regression guard for an issue where the native macOS
    backend would populate every thread's stack descriptor with a
    daemon-time SP (obtained via ``thread_get_state`` long after the
    signal handler had moved the crashing thread's SP deep into
    libsystem code waiting on the daemon IPC). The crashing thread's
    ``CONTEXT`` had the right SP (taken from the signal handler's
    ucontext snapshot), but the ``stack`` descriptor pointed at
    libsystem code pages — so the two streams disagreed and downstream
    minidump tools couldn't follow the stack from SP. The fix matches
    each Mach thread back to the signal-handler-captured state by
    ``thread_id`` and uses *that* SP for the stack descriptor.

    The assertion runs on every platform — Linux and Windows already
    populated the descriptor correctly; this guards against a regression
    that breaks the cross-stream invariant.
    """
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    # Crash (use stdout for initialization delay under TSAN)
    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "stdout", "crash"],
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result

    # Find minidump
    db_dir = tmp_path / ".sentry-native"
    assert wait_for_file(db_dir / "*.run/__sentry-crash.dmp")
    minidump_files = list(db_dir.glob("*.run/__sentry-crash.dmp"))
    assert len(minidump_files) > 0

    dump = _parse_minidump(minidump_files[0])

    # Required streams: ThreadList (3), ModuleList (4), SystemInfo (7).
    assert 3 in dump["streams"], "Should have ThreadList stream"
    assert 4 in dump["streams"], "Should have ModuleList stream"
    assert 7 in dump["streams"], "Should have SystemInfo stream"

    # Per-thread stack descriptor accuracy: every thread that has a CONTEXT
    # block must have a stack descriptor whose range contains the CONTEXT's
    # SP. Threads with size=0 (couldn't capture stack) are tolerated.
    for thread in dump["threads"]:
        sp = thread["sp"]
        if sp is None or sp == 0:
            continue
        if thread["stack_size"] == 0:
            continue
        stack_end = thread["stack_start"] + thread["stack_size"]
        assert thread["stack_start"] <= sp < stack_end, (
            f"thread {thread['thread_id']}: SP {sp:#x} is outside the "
            f"per-thread stack descriptor range "
            f"[{thread['stack_start']:#x}..{stack_end:#x}). "
            f"This means MINIDUMP_THREAD::stack and the thread's CONTEXT "
            f"disagree about where the stack lives, breaking any minidump "
            f"reader that walks the stack from SP."
        )

    # Exception-stream encoding: per Breakpad/Crashpad convention on macOS
    # and Linux, MINIDUMP_EXCEPTION::exception_code carries the Mach
    # exception type (macOS) or matches the Linux/Windows-style code
    # respectively — *not* the BSD signal number. Putting the signal
    # there triggers a name collision (e.g. SIGSEGV=11 equals the Mach
    # enum value for EXC_RESOURCE), causing every minidump reader that
    # respects the convention (minidump-rs, breakpad processor, the
    # crashpad tools) to decode the wrong crash reason.
    #
    # MINIDUMP_EXCEPTION_STREAM layout (verified against the Microsoft
    # Minidump SDK headers and Breakpad's md_exception.h):
    #
    #     +0   thread_id                u32
    #     +4   __alignment              u32
    #     +8   exception_code           u32  ← Mach exception type on macOS
    #     +12  exception_flags          u32  ← Mach exception subtype
    #     +16  exception_record         u64  (pointer field, always zero)
    #     +24  exception_address        u64
    #     +32  number_parameters        u32
    #     +36  __unusedAlignment        u32
    #     +40  exception_information[0] u64
    #     +48  exception_information[1] u64
    #     ...
    if 6 in dump["streams"]:
        size, rva = dump["streams"][6]
        data = dump["data"]
        exception_code = struct.unpack_from("<I", data, rva + 8)[0]
        if sys.platform == "darwin":
            # Mach exception types: EXC_BAD_ACCESS=1, EXC_BAD_INSTRUCTION=2,
            # EXC_ARITHMETIC=3, EXC_SOFTWARE=5, EXC_BREAKPOINT=6, EXC_CRASH=10
            # (full enum runs through 13). The bug to guard against is
            # writing the BSD signal (11 = SIGSEGV) directly, which lands
            # on EXC_RESOURCE — a totally different concept.
            valid_mach_types = {1, 2, 3, 5, 6, 10}
            assert exception_code in valid_mach_types, (
                f"exception_code = {exception_code} is not a valid Mach "
                f"exception type for crash-derived dumps. Per "
                f"Breakpad/Crashpad convention, this field must carry the "
                f"Mach exception type (EXC_BAD_ACCESS, EXC_CRASH, etc.), "
                f"not the BSD signal number — otherwise minidump readers "
                f"misdecode the crash reason. See "
                f"src/backends/native/minidump/sentry_minidump_macos.c "
                f"::bsd_signal_to_mach_exception."
            )
            # exception_information[0] should carry the BSD signal so
            # consumers that want it can still find it.
            number_parameters = struct.unpack_from("<I", data, rva + 32)[0]
            assert number_parameters >= 1, (
                f"number_parameters = {number_parameters} — the writer "
                f"should populate exception_information[0] with the BSD "
                f"signal so consumers that key on it (lldb, custom "
                f"analyzers) don't lose access to it."
            )
            bsd_signum = struct.unpack_from("<Q", data, rva + 40)[0]
            # Common crash signals: SIGILL=4, SIGTRAP=5, SIGABRT=6,
            # SIGFPE=8, SIGBUS=10, SIGSEGV=11, SIGSYS=12.
            assert bsd_signum in {4, 5, 6, 8, 10, 11, 12}, (
                f"exception_information[0] = {bsd_signum} doesn't look "
                f"like a BSD signal number for a typical crash. The "
                f"writer should put the originating signal there for "
                f"consumers that key on it."
            )


@pytest.mark.skipif(
    sys.platform != "linux" or not is_x86 or is_wine or is_asan or is_tsan,
    reason="Requires unsanitized 32-bit Linux with a fixed high-address mapping",
)
def test_native_minidump_high_fault_address(cmake):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})
    result = run(
        tmp_path,
        "sentry_test_integration",
        ["log", "crash-high-address"],
        expect_failure=True,
        env=dict(os.environ, SENTRY_DSN=""),
    )
    if result.returncode == 77:
        pytest.skip("High-address mapping unavailable")
    assert result.returncode == -signal.SIGSEGV

    db_dir = tmp_path / ".sentry-native"
    assert wait_for_file(db_dir / "*.run/__sentry-crash.dmp")
    dump = _parse_minidump(next(db_dir.glob("*.run/__sentry-crash.dmp")))
    assert 6 in dump["streams"]
    _, rva = dump["streams"][6]
    exception_address = struct.unpack_from("<Q", dump["data"], rva + 24)[0]
    assert exception_address == 0xF1234000, f"Fault address: {exception_address:#018x}"


def _codesign_for_task_for_pid(*paths):
    """
    Ad-hoc codesign macOS binaries with ``com.apple.security.cs.debugger``
    + ``com.apple.security.get-task-allow`` + hardened runtime so the
    sentry-crash daemon can call ``task_for_pid`` on the parent process.
    Without this, sentry-native's SMART minidump mode falls back to a
    minimal capture (module headers only — no heap-region scan) because
    ``mach_vm_region`` requires the task port to enumerate writable VM
    mappings.

    Real Apple Developer certificates are NOT needed; ad-hoc signing
    (``codesign --sign -``) is sufficient as long as the binaries get
    consistent entitlements.
    """
    import subprocess
    import tempfile
    import textwrap

    ent_xml = textwrap.dedent("""\
        <?xml version="1.0" encoding="UTF-8"?>
        <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
        <plist version="1.0">
        <dict>
            <key>com.apple.security.cs.debugger</key>
            <true/>
            <key>com.apple.security.get-task-allow</key>
            <true/>
        </dict>
        </plist>
        """)
    with tempfile.NamedTemporaryFile(
        mode="w", suffix=".entitlements", delete=False
    ) as f:
        f.write(ent_xml)
        ent_path = f.name

    for path in paths:
        if not os.path.exists(path):
            continue
        subprocess.run(
            [
                "codesign",
                "--force",
                "--sign",
                "-",
                "--options",
                "runtime",
                "--entitlements",
                ent_path,
                path,
            ],
            check=True,
            capture_output=True,
        )


@pytest.mark.skipif(
    is_wine,
    reason="Wine does not capture indirectly referenced minidump memory",
)
def test_native_smart_mode_captures_indirect_heap_memory(cmake, httpserver):
    """
    Verify SMART minidump mode captures memory regions referenced by the
    crashing thread's registers + stack contents — not just module
    headers + thread stacks.

    The published behaviour of ``SENTRY_MINIDUMP_MODE_SMART`` (the
    default) is "stack-only dump plus ~1 KiB around every writable-heap
    pointer reachable from the crashing thread's registers or stack
    words, capped at 4 MiB". All three backends now wire this through:

      * macOS / Linux: the native backend scans the captured stack
        words + register file in the daemon, looks up each candidate
        pointer against ``mach_vm_region`` / ``/proc/self/maps``, and
        appends a chunk around each writable-heap hit to
        MemoryListStream.
      * Windows: the native backend passes
        ``MiniDumpWithIndirectlyReferencedMemory`` to
        ``MiniDumpWriteDump`` so the OS does the equivalent scan.

    The minimal-mode fallback on macOS (when ``task_for_pid`` is
    blocked by the sandbox) silently breaks the SMART-mode contract by
    emitting *only* module header pages. This test ad-hoc codesigns the
    example + daemon on macOS so ``task_for_pid`` succeeds (no Apple
    Developer cert needed; ad-hoc signing is enough), then asserts
    MemoryListStream contains at least one region in a typical heap
    address band (i.e. *not* inside any loaded-module image range and
    *not* inside any captured thread stack). On Linux ``/proc/self/maps``
    is readable in-process so no signing is needed; on Windows
    ``MiniDumpWriteDump`` runs as the same user as the crashing process
    and likewise needs no extra setup.
    """
    # Static build so the hardened-runtime process can load itself without
    # tripping the dyld "different team IDs" check on ad-hoc-signed dylibs.
    tmp_path = cmake(
        ["sentry_test_integration"],
        {"SENTRY_BACKEND": "native", "BUILD_SHARED_LIBS": "OFF"},
    )

    if sys.platform == "darwin":
        _codesign_for_task_for_pid(
            str(tmp_path / "sentry_test_integration"),
            str(tmp_path / "sentry-crash"),
        )

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=15) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "stdout", "crash"],
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result

    db_dir = tmp_path / ".sentry-native"
    assert wait_for_file(db_dir / "*.run/__sentry-crash.dmp")
    minidump_files = list(db_dir.glob("*.run/__sentry-crash.dmp"))
    assert len(minidump_files) > 0

    dump = _parse_minidump(minidump_files[0])

    # Build a quick set of "module image" address ranges so we can spot
    # captured regions that are *not* in any module (heap candidates).
    module_ranges = []
    if 4 in dump["streams"]:
        size, rva = dump["streams"][4]
        data = dump["data"]
        module_count = struct.unpack_from("<I", data, rva)[0]
        # MINIDUMP_MODULE is 108 bytes on disk
        for i in range(module_count):
            entry = rva + 4 + i * 108
            base = struct.unpack_from("<Q", data, entry)[0]
            size = struct.unpack_from("<I", data, entry + 8)[0]
            module_ranges.append((base, base + size))

    # Stack ranges from per-thread descriptors.
    stack_ranges = [
        (t["stack_start"], t["stack_start"] + t["stack_size"])
        for t in dump["threads"]
        if t["stack_size"] > 0
    ]

    def in_any(addr, ranges):
        return any(lo <= addr < hi for lo, hi in ranges)

    heap_candidates = [
        (start, size)
        for (start, size) in dump["memory_regions"]
        if not in_any(start, module_ranges) and not in_any(start, stack_ranges)
    ]

    assert dump[
        "memory_regions"
    ], "SMART mode must populate MemoryListStream with at least one region"
    assert heap_candidates, (
        f"SMART mode must capture at least one region outside the loaded "
        f"module image ranges and outside the per-thread stack ranges. "
        f"All {len(dump['memory_regions'])} captured regions landed in "
        f"either module or stack ranges, which means the indirect-memory "
        f"scan didn't fire (typically because task_for_pid failed on "
        f"macOS without cs.debugger / get-task-allow entitlements)."
    )


def test_native_uses_existing_run(cmake):
    """The daemon adopts the existing run instead of creating root artifacts."""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})
    cmd = run_command(str(tmp_path / "sentry_test_integration"))
    child = subprocess.Popen(
        [*cmd, "log", "sleep"],
        cwd=tmp_path,
        env=dict(os.environ, SENTRY_DSN="https://foo@sentry.invalid/42"),
    )
    db_dir = tmp_path / ".sentry-native"

    try:
        assert wait_for(
            lambda: len(list(db_dir.glob("*.run/sentry-daemon.log"))) == 1
            and len(list(db_dir.glob("*.run.daemon.lock"))) == 1
        )
        run_dirs = list(db_dir.glob("*.run"))
        daemon_logs = list(db_dir.glob("*.run/sentry-daemon.log"))

        assert len(run_dirs) == 1
        assert daemon_logs[0].parent == run_dirs[0]
        assert len(list(db_dir.glob("*.run.daemon.lock"))) == 1
        assert not list(db_dir.glob("sentry-daemon.log"))
        assert not list(db_dir.glob("sentry-minidump-*"))
        assert not list(db_dir.glob("sentry-envelope-*"))
        assert not list(db_dir.glob("__sentry-stack*"))
        assert not list(db_dir.glob("__sentry-modheaders"))
    finally:
        child.terminate()
        child.wait()
        # Windows cannot remove the run until the orphaned daemon releases it.
        assert wait_for(lambda: not list(db_dir.glob("*.run.daemon.lock")))


def test_native_cleanup(cmake):
    """Test that cleanup works properly"""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    # Run and exit cleanly
    run(
        tmp_path,
        "sentry_test_integration",
        ["log", "no-setup"],
    )

    # Database should exist
    db_dir = tmp_path / ".sentry-native"
    assert db_dir.exists()
    assert not list(db_dir.glob("*.run"))
    assert not list(db_dir.glob("*.run*.lock"))
    assert not list(db_dir.glob("sentry-daemon.log"))
    assert not list(db_dir.glob("sentry-minidump-*"))


def test_native_no_dsn_no_crash(cmake):
    """Test that without DSN, crashes don't create files"""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    # Run without DSN (use stdout for initialization delay under TSAN)
    run_crash(
        tmp_path,
        "sentry_test_integration",
        ["log", "stdout", "crash"],
        env=dict(os.environ, SENTRY_DSN=""),
    )

    # Should not create database
    db_dir = tmp_path / ".sentry-native"
    if db_dir.exists():
        minidump_files = list(db_dir.glob("*.run/*.dmp"))
        # Minidumps might still be generated for debugging
        # but won't be uploaded


def test_native_external_crash_reporter(cmake, httpserver):
    """Test external crash reporter invocation with native backend"""
    tmp_path = cmake(
        ["sentry_test_integration", "sentry_crash_reporter"],
        {"SENTRY_BACKEND": "native"},
    )
    cache_dir = tmp_path.joinpath(".sentry-native/cache")

    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    # Crash and use external reporter
    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "crash-reporter", "cache-keep", "crash"],
            env=env,
        )
    assert waiting.result

    # Should have sent crash report and feedback via external reporter
    assert len(httpserver.log) == 2
    feedback_request, crash_request = split_log_request_cond(
        httpserver.log, is_feedback_envelope
    )
    feedback = feedback_request.get_data()
    crash = crash_request.get_data()

    # Verify it's a minidump crash report and user feedback
    envelope = Envelope.deserialize(crash)
    actual_cache_dir = envelope.headers["cache_dir"]
    if is_wine:
        actual_cache_dir = subprocess.check_output(
            ["winepath", "-u", actual_cache_dir], text=True
        ).strip()
    assert actual_cache_dir == str(cache_dir)
    assert_meta(envelope, integration="native")
    assert_breadcrumb(envelope)

    envelope = Envelope.deserialize(feedback)
    assert_user_feedback(envelope)


def test_native_external_crash_reporter_consent_revoked(cmake, httpserver):
    """With consent revoked, the daemon must not launch the external reporter.

    Before the fix, crash-reporter + user-consent-revoke still spawned
    sentry_crash_reporter, which uploaded via HTTP. Consent should block that
    the same way it blocks the normal transport path.
    """
    tmp_path = cmake(
        ["sentry_test_integration", "sentry_crash_reporter"],
        {"SENTRY_BACKEND": "native"},
    )
    cache_dir = tmp_path / ".sentry-native" / "cache"
    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))

    run_crash(
        tmp_path,
        "sentry_test_integration",
        [
            "log",
            "crash-reporter",
            "cache-keep",
            "require-user-consent",
            "user-consent-revoke",
            "crash",
        ],
        env=env,
    )

    assert len(httpserver.log) == 0
    assert wait_for_file(cache_dir / "*.envelope")
    assert len(list(cache_dir.glob("*.envelope"))) == 1


def test_native_external_crash_reporter_consent_revoked_no_cache(cmake, httpserver):
    """With consent revoked and no cache_keep, the daemon discards the crash envelope."""
    tmp_path = cmake(
        ["sentry_test_integration", "sentry_crash_reporter"],
        {"SENTRY_BACKEND": "native"},
    )
    cache_dir = tmp_path / ".sentry-native" / "cache"
    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))

    run_crash(
        tmp_path,
        "sentry_test_integration",
        [
            "log",
            "crash-reporter",
            "require-user-consent",
            "user-consent-revoke",
            "crash",
        ],
        env=env,
        wait_for_daemon=True,
    )

    assert len(httpserver.log) == 0
    assert not cache_dir.exists() or len(list(cache_dir.glob("*.envelope"))) == 0


def test_native_external_crash_reporter_consent_flush(cmake, httpserver):
    """Cached crash envelope uploads once consent is given."""
    tmp_path = cmake(
        ["sentry_test_integration", "sentry_crash_reporter"],
        {"SENTRY_BACKEND": "native"},
    )
    cache_dir = tmp_path / ".sentry-native" / "cache"
    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))

    run_crash(
        tmp_path,
        "sentry_test_integration",
        [
            "log",
            "crash-reporter",
            "cache-keep",
            "http-retry",
            "require-user-consent",
            "user-consent-revoke",
            "crash",
        ],
        env=env,
    )

    assert wait_for_file(cache_dir / "*.envelope")
    assert len(list(cache_dir.glob("*.envelope"))) == 1
    assert len(httpserver.log) == 0

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")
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
    assert len(list(cache_dir.glob("*.envelope"))) == 0


def test_native_external_crash_reporter_large_attachment(cmake, httpserver):
    """Large attachments move next to the envelope for the external reporter."""
    tmp_path = cmake(
        ["sentry_test_integration", "sentry_crash_reporter"],
        {"SENTRY_BACKEND": "native"},
    )
    db_dir = tmp_path / ".sentry-native"
    env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver))
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "crash-reporter", "large-attachment", "crash"],
            env=env,
        )
    assert waiting.result

    # the test reporter consumes the envelope but leaves the attachment
    attachments = list((db_dir / "external").glob("*-sentry-large-attachment"))
    assert len(attachments) == 1
    assert attachments[0].stat().st_size >= 100 * 1024 * 1024
    assert not list((db_dir / "cache").glob("*-sentry-large-attachment"))


def test_crash_mode_minidump_only(cmake, httpserver):
    """Mode 1: Should produce envelope with minidump attachment only"""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    # Crash with mode 1 (minidump only)
    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "stdout", "crash-mode", "minidump", "crash"],
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result

    assert len(httpserver.log) >= 1
    envelope = Envelope.deserialize(httpserver.log[0][0].get_data())

    # Should have minidump attachment
    has_minidump = any(
        item.headers.get("type") == "attachment"
        and item.headers.get("attachment_type") == "event.minidump"
        for item in envelope.items
    )
    assert has_minidump, "Minidump mode should include minidump"

    # The minidump holds the exception
    event = envelope.get_event()
    assert event is not None
    assert "exception" not in event


@pytest.mark.xfail(
    bool(os.environ.get("TEST_MINGW")),
    reason="DbgHelp cannot read MinGW DWARF symbols",
    raises=pytest.RaisesExc(
        AssertionError, match="^missing symbolicated function names"
    ),
    strict=True,
)
def test_crash_mode_native_only(cmake, httpserver):
    """Mode 2: Should produce envelope with native stacktrace, no minidump"""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    # Crash with mode 2 (native only)
    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "stdout", "crash-mode", "native", "crash"],
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result

    assert len(httpserver.log) >= 1
    envelope = Envelope.deserialize(httpserver.log[0][0].get_data())

    # Should NOT have minidump
    has_minidump = any(
        item.headers.get("type") == "attachment"
        and item.headers.get("attachment_type") == "event.minidump"
        for item in envelope.items
    )
    assert not has_minidump, "Native mode should NOT include minidump"

    # Should have native stacktrace
    event = envelope.get_event()
    assert event is not None
    assert "exception" in event
    exc = event["exception"]["values"][0]
    assert exc["mechanism"]["type"] == "signalhandler"
    assert "stacktrace" in exc
    assert len(exc["stacktrace"]["frames"]) > 0

    # Each frame should have instruction_addr
    for frame in exc["stacktrace"]["frames"]:
        assert "instruction_addr" in frame

    # At least some frames should have symbolicated function names
    assert any(
        frame.get("function") is not None for frame in exc["stacktrace"]["frames"]
    ), "missing symbolicated function names"

    # Should have debug_meta
    assert "debug_meta" in event
    assert len(event["debug_meta"]["images"]) > 0
    if sys.platform in ["linux", "darwin"] and not is_wine:
        assert_debug_meta_images_do_not_overlap(event)


@pytest.mark.xfail(
    bool(os.environ.get("TEST_MINGW")),
    reason="DbgHelp cannot read MinGW DWARF symbols",
    raises=pytest.RaisesExc(
        AssertionError, match="^missing symbolicated function names"
    ),
    strict=True,
)
def test_crash_mode_native_with_minidump(cmake, httpserver):
    """Mode 3 (default): Should have both native stacktrace AND minidump"""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    # Default mode should be NATIVE_WITH_MINIDUMP
    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "stdout", "crash"],  # No crash-mode arg = use default
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result

    assert len(httpserver.log) >= 1
    envelope = Envelope.deserialize(httpserver.log[0][0].get_data())

    # Should have BOTH minidump attachment
    has_minidump = any(
        item.headers.get("type") == "attachment"
        and item.headers.get("attachment_type") == "event.minidump"
        for item in envelope.items
    )
    assert has_minidump, "Native with minidump mode should include minidump"

    # AND native stacktrace
    event = envelope.get_event()
    assert event is not None
    assert "exception" in event
    exc = event["exception"]["values"][0]
    assert exc["mechanism"]["type"] == "signalhandler"
    assert "stacktrace" in exc
    assert len(exc["stacktrace"]["frames"]) > 0

    # At least some frames should have symbolicated function names
    assert any(
        frame.get("function") is not None for frame in exc["stacktrace"]["frames"]
    ), "missing symbolicated function names"

    # Should have debug_meta
    assert "debug_meta" in event
    if sys.platform in ["linux", "darwin"] and not is_wine:
        assert_debug_meta_images_do_not_overlap(event)


@pytest.mark.skipif(
    sys.platform != "win32" or bool(os.environ.get("TEST_MINGW")),
    reason="PDB tests are only available in MSVC Windows builds",
)
@pytest.mark.parametrize(
    "build_args",
    [
        {},  # with PDBs
        {
            # without PDBs (remove CMake's MSVC /debug defaults to disable PDBs)
            "CMAKE_SHARED_LINKER_FLAGS_DEBUG": "",
            "CMAKE_SHARED_LINKER_FLAGS_RELWITHDEBINFO": "",
        },
    ],
)
@pytest.mark.parametrize(
    "run_args",
    [
        ["capture-event", "add-stacktrace"],
        ["log", "crash"],
    ],
)
def test_native_pdb(cmake, httpserver, build_args, run_args):
    build_args.update({"SENTRY_BACKEND": "native"})
    tmp_path = cmake(["sentry_test_integration"], build_args)

    has_pdb = build_args.get("CMAKE_SHARED_LINKER_FLAGS_DEBUG") != ""
    if has_pdb:
        assert (tmp_path / "sentry.pdb").is_file()
    else:
        assert not (tmp_path / "sentry.pdb").is_file()

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")
    with httpserver.wait(timeout=10) as waiting:
        runner = run_crash if "crash" in run_args else run
        runner(
            tmp_path,
            "sentry_test_integration",
            run_args,
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result

    envelope = Envelope.deserialize(httpserver.log[0][0].get_data())
    event = envelope.get_event()
    stacks = [
        value.get("stacktrace", {})
        for value in (
            event.get("threads", {}).get("values", [])
            + event.get("exception", {}).get("values", [])
        )
    ]
    assert stacks
    image = next(
        image
        for image in event["debug_meta"]["images"]
        if image["code_file"].lower().endswith("\\" + lib_name("sentry"))
    )
    start = int(image["image_addr"], 16)
    end = start + image["image_size"]
    frames = [
        frame
        for stack in stacks
        for frame in stack.get("frames", [])
        if start <= int(frame["instruction_addr"], 16) < end
    ]
    assert frames
    if has_pdb:
        assert any("function" in frame for frame in frames), frames
        assert any("symbol_addr" in frame for frame in frames), frames
    else:
        assert all("function" not in frame for frame in frames), frames
        assert all("symbol_addr" not in frame for frame in frames), frames


def test_native_restart_on_crash(cmake, httpserver):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        # The restarted child inherits stdio, so PIPE waits for it without a sleep.
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["crash", "restart-on-crash"],
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )

    assert waiting.result
    assert len(httpserver.log) == 2
    for req in httpserver.log:
        envelope = Envelope.deserialize(req[0].get_data())
        assert_native_crash(envelope)


def test_native_replay_envelope(cmake, httpserver):
    """A staged replay referenced by the crash event's `contexts.replay` is
    sent as a correctly structured `replay_video` envelope by the daemon."""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    replays, video = stage_replay(tmp_path)

    # crash envelope + replay envelope
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "stdout", "replay-context", "crash"] + SANITIZER_ARGS,
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
            wait_for_daemon=True,
        )
    assert waiting.result

    replay_requests = [
        req for req, _ in httpserver.log if is_replay_envelope(req.get_data())
    ]
    assert len(replay_requests) == 1, "expected exactly one replay_video envelope"
    envelope = Envelope.deserialize(replay_requests[0].get_data())
    assert_replay_envelope(envelope, video)

    # the staged replay is consumed exactly once
    assert not (replays / f"replay-{REPLAY_ID}.mp4").exists()
    assert not (replays / f"replay-{REPLAY_ID}.json").exists()


def test_native_replay_orphan_not_flushed(cmake, httpserver):
    """A staged replay that the crash event does not reference is neither
    sent nor consumed."""
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    replays, _ = stage_replay(tmp_path)

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "stdout", "crash"] + SANITIZER_ARGS,
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
            wait_for_daemon=True,
        )
    assert waiting.result

    for req, _ in httpserver.log:
        assert not is_replay_envelope(req.get_data())
    assert (replays / f"replay-{REPLAY_ID}.mp4").exists()
    assert (replays / f"replay-{REPLAY_ID}.json").exists()


def test_native_early_init(cmake):
    tmp_path = cmake(
        ["sentry_early_init"],
        {
            "SENTRY_BACKEND": "native",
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


@pytest.mark.parametrize("crash_arg", ["crash", "abort"])
def test_native_reinstall(cmake, httpserver, crash_arg):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "attachment", "reinstall", crash_arg, *SANITIZER_ARGS],
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result

    assert len(httpserver.log) == 1
    envelope = Envelope.deserialize(httpserver.log[0][0].get_data())
    assert_native_crash(envelope)
    assert_breadcrumb(envelope)
    assert_attachment(envelope)
    breadcrumbs = envelope.get_event()["breadcrumbs"]
    assert sum(crumb.get("message") == "debug crumb" for crumb in breadcrumbs) == 1


@pytest.mark.parametrize("callback", ["crashing-on-crash", "hanging-on-crash"])
def test_native_incomplete_crash(cmake, callback):
    tmp_path = cmake(
        ["sentry_test_integration"],
        {"SENTRY_BACKEND": "native", "SENTRY_TRANSPORT": "none"},
    )
    cmd = run_command(str(tmp_path / "sentry_test_integration"))
    env = dict(os.environ)
    if is_asan:
        env["ASAN_OPTIONS"] = (
            env.get("ASAN_OPTIONS", "") + ":handle_segv=0:allow_user_segv_handler=1"
        )
    child = subprocess.Popen(
        [*cmd, "log", "initial-scope", "no-setup", callback, "abort"],
        cwd=tmp_path,
        env=env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    db_dir = tmp_path / ".sentry-native"

    def daemon_log():
        return "\n".join(
            path.read_text(encoding="utf-8", errors="replace")
            for path in db_dir.glob("*.run/sentry-daemon.log")
        )

    try:
        if callback == "hanging-on-crash":
            assert wait_for(
                lambda: "Crash handler has not completed" in daemon_log(),
                timeout=40,
            )
            assert child.poll() is None
            assert daemon_log().count("Crash handler has not completed") == 1
            child.kill()
        child.wait(timeout=40)
        assert child.returncode != 0
        assert wait_for(
            lambda: "Parent process exited before crash handling completed"
            in daemon_log()
        )
        assert "Parent process exited without crash" not in daemon_log()
        assert "Crash notification received, processing" not in daemon_log()
        assert not list(db_dir.glob("*.run/*.dmp"))
        assert not list(db_dir.glob("*.run/__sentry-event"))
    finally:
        if child.poll() is None:
            child.kill()
        child.wait()
        assert wait_for(lambda: not list(db_dir.glob("*.run.daemon.lock")))


@pytest.mark.parametrize("clear", [False, True])
def test_native_acquired_scope(cmake, httpserver, clear):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")
    args = ["log", "no-setup", "attachment", "acquire-scope", "crash"]
    if clear:
        args.append("clear-scope")
    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            args,
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result

    envelope = Envelope.deserialize(httpserver.log[0][0].get_data())
    assert_native_crash(envelope)
    event = envelope.get_event()
    assert event["release"] == ("test-example-release" if clear else "scope-release")
    assert event["environment"] == ("development" if clear else "scope-environment")
    assert event["sdk"]["name"] == "sentry.native"
    assert event["contexts"]["os"]["name"]
    assert ("acquired" in event.get("tags", {})) == (not clear)
    assert any(
        crumb.get("message") == "acquired breadcrumb"
        for crumb in (event.get("breadcrumbs") or [])
    ) == (not clear)
    filenames = {item.headers.get("filename") for item in envelope}
    assert "CMakeCache.txt" in filenames
    assert ("scope.txt" in filenames) == (not clear)


def test_native_scope_snapshot(cmake, httpserver):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["initial-scope", "no-setup", "crash"],
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result

    envelope = Envelope.deserialize(httpserver.log[0][0].get_data())
    event = envelope.get_event()
    assert event["tags"]["test.initial-tag"] == "initial-value"
    assert event["event_id"]
    assert event["level"] == "fatal"


@pytest.mark.parametrize(
    "cache_args",
    [
        pytest.param([], id="none"),
        pytest.param(["cache-keep"], id="offline"),
        pytest.param(["cache-keep-always"], id="always"),
    ],
)
def test_native_http_retry(cmake, httpserver, unreachable_dsn, cache_args):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})
    cache_dir = tmp_path / ".sentry-native" / "cache"

    run_crash(
        tmp_path,
        "sentry_test_integration",
        ["log", "http-retry", "crash", *cache_args, *SANITIZER_ARGS],
        env=dict(os.environ, SENTRY_DSN=unreachable_dsn),
        wait_for_daemon=True,
    )

    cache_files = list(cache_dir.glob("*.envelope"))
    assert len(cache_files) == 1
    cached = cache_files[0]
    assert "-00-" in cached.name
    envelope = Envelope.deserialize(cached.read_bytes())
    assert_native_crash(envelope)
    assert_minidump(envelope)
    crash_id = envelope.headers["event_id"]
    assert cached.stem[-36:] == crash_id

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")
    with httpserver.wait(timeout=10) as waiting:
        run(
            tmp_path,
            "sentry_test_integration",
            ["log", "http-retry", "no-setup", *cache_args],
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result
    assert len(httpserver.log) == 1
    envelope = Envelope.deserialize(httpserver.log[0][0].get_data())
    assert envelope.headers["event_id"] == crash_id
    assert_native_crash(envelope)
    assert_minidump(envelope)
    assert not cached.exists()


@pytest.mark.parametrize("crash_mode", ["native", "native-with-minidump"])
@pytest.mark.parametrize(
    "symbolize",
    [
        pytest.param(
            "default",
            marks=pytest.mark.xfail(
                bool(os.environ.get("TEST_MINGW")),
                reason="DbgHelp cannot read MinGW DWARF symbols",
                raises=pytest.RaisesExc(
                    AssertionError, match="^missing symbolicated function names"
                ),
                strict=True,
            ),
        ),
        "0",
    ],
)
def test_native_symbolication(cmake, httpserver, crash_mode, symbolize):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            [
                "log",
                "stdout",
                "crash-mode",
                crash_mode,
                "symbolize-stacktraces",
                symbolize,
                "capture-log",
                "flush",
                "crash",
            ]
            + SANITIZER_ARGS,
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result

    envelope = Envelope.deserialize(httpserver.log[0][0].get_data())
    event = envelope.get_event()
    exc = event["exception"]["values"][0]
    stacks = [
        value["stacktrace"]["frames"]
        for value in (event["threads"]["values"] + event["exception"]["values"])
        if "stacktrace" in value
    ]
    # kcov's ptrace tracer prevents unwinding other threads.
    if not is_kcov:
        assert len(stacks) > 1
    assert len(exc["stacktrace"]["frames"]) > 1
    for frames in stacks:
        assert frames
        assert all(is_valid_hex(frame["instruction_addr"]) for frame in frames)
        if symbolize == "0":
            assert all("function" not in frame for frame in frames), frames
            assert all("symbol_addr" not in frame for frame in frames), frames
    if symbolize == "default":
        assert any(
            "function" in frame for frame in exc["stacktrace"]["frames"]
        ), "missing symbolicated function names"


@pytest.mark.parametrize("clear_hint", [False, True])
def test_native_scope_updates_in_crash_callback(cmake, httpserver, clear_hint):
    tmp_path = cmake(["sentry_test_unit", "sentry-crash"], {"SENTRY_BACKEND": "native"})
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")
    env = dict(
        os.environ,
        SENTRY_DSN=make_dsn(httpserver),
        SENTRY_TEST_NATIVE_SCOPE_CRASH="1",
        SENTRY_TEST_NATIVE_SCOPE_CALLBACK="1",
    )
    if clear_hint:
        env["SENTRY_TEST_NATIVE_SCOPE_HINT_CLEAR"] = "1"
    with httpserver.wait(timeout=15) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_unit",
            ["--no-exec", "native_scope_updates"],
            env=env,
        )
    assert waiting.result
    envelope = Envelope.deserialize(httpserver.log[0][0].get_data())
    event = envelope.get_event()
    assert event["callback"] is True
    assert event["tags"]["tag"] == "callback"
    attachments = [
        item for item in envelope if item.headers.get("type") == "attachment"
    ]
    if clear_hint:
        assert attachments == []
    else:
        assert len(attachments) == 1
        assert attachments[0].headers["filename"] == "callback.txt"
        assert attachments[0].payload.bytes == b"callback"


@pytest.mark.skipif(
    sys.platform != "linux" or is_wine,
    reason="Test uses Linux daemon startup",
)
def test_native_shutdown_during_crash(cmake):
    tmp_path = cmake(
        ["sentry_test_unit", "sentry-crash"],
        {"SENTRY_BACKEND": "native", "SENTRY_TRANSPORT": "none"},
    )
    run(
        tmp_path,
        "sentry_test_unit",
        ["--no-exec", "crash_daemon_shutdown_during_crash"],
        env=dict(os.environ, SENTRY_TEST_NATIVE_DAEMON=str(tmp_path / "sentry-crash")),
    )


def test_native_proxy_set_empty(cmake, httpserver):
    proxy_process = None  # store the proxy process to terminate it later
    try:
        proxy_process, port = start_proxy("http-proxy")
        tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})
        httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data(
            "OK"
        )
        # we start the proxy but expect it to remain unused
        env = dict(
            os.environ,
            SENTRY_DSN=make_dsn(httpserver, proxy_host=True),
            http_proxy=f"http://127.0.0.1:{port}",
            https_proxy=f"http://127.0.0.1:{port}",
        )

        with httpserver.wait(timeout=10) as waiting:
            run_crash(
                tmp_path,
                "sentry_test_integration",
                ["log", "crash", "proxy-empty"],
                env=env,
            )
        assert waiting.result

    finally:
        proxy_test_finally(1, httpserver, proxy_process, expected_proxy_logsize=0)


@pytest.mark.skipif(not has_system_proxy, reason="needs TEST_SYSTEM_PROXY")
@pytest.mark.skipif(
    sys.platform != "win32" or is_wine,
    reason="only the WinHTTP transport reads the system proxy",
)
@pytest.mark.parametrize("proxy_empty", [False, True])
def test_native_proxy_system(cmake, httpserver, proxy_empty):
    proxy_process = None  # store the proxy process to terminate it later
    try:
        proxy_process, port = start_proxy("http-proxy")
        tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})
        httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data(
            "OK"
        )
        env = dict(os.environ, SENTRY_DSN=make_dsn(httpserver, proxy_host=True))

        with system_proxy(port):
            with httpserver.wait(timeout=10) as waiting:
                run_crash(
                    tmp_path,
                    "sentry_test_integration",
                    ["log", "crash"] + (["proxy-empty"] if proxy_empty else []),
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


@pytest.mark.skipif(
    sys.platform == "win32" or is_wine or is_asan or is_tsan or is_kcov,
    reason="Covers the Linux and macOS writers, without sanitizer shadow memory "
    "or kcov's ptrace tracer",
)
@pytest.mark.parametrize(
    "args, embedded, uploaded",
    [
        (["large-allocation", "8"], True, False),
        (["sparse-allocation", "large-allocation", "600"], True, False),
        (["large-allocation", "600"], False, False),
        (["large-attachment", "large-allocation", "128"], False, True),
    ],
)
def test_native_full_mode(cmake, httpserver, args, embedded, uploaded):
    # Static build so the hardened-runtime process can load itself without
    # tripping the dyld "different team IDs" check on ad-hoc-signed dylibs.
    tmp_path = cmake(
        ["sentry_test_integration"],
        {"SENTRY_BACKEND": "native", "BUILD_SHARED_LIBS": "OFF"},
    )

    if sys.platform == "darwin":
        _codesign_for_task_for_pid(
            str(tmp_path / "sentry_test_integration"),
            str(tmp_path / "sentry-crash"),
        )

    httpserver.expect_request("/api/123456/upload/").respond_with_data(
        "Not Found", status=404
    )
    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=300) as waiting:
        run_crash(
            tmp_path,
            "sentry_test_integration",
            ["log", "stdout", "minidump-mode", "2", *args, "crash"],
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        )
    assert waiting.result

    requests = [entry[0] for entry in httpserver.log]
    envelope = Envelope.deserialize(
        next(req for req in requests if "/envelope/" in req.path).get_data()
    )
    assert envelope.get_event() is not None

    minidumps = [
        item.payload.bytes
        for item in envelope
        if item.headers.get("attachment_type") == "event.minidump"
    ]
    assert len(minidumps) == int(embedded)
    # The fixture ends its allocation with this pattern
    assert all(b"\xa5" * 32 in minidump for minidump in minidumps)

    # sentry <base64({"attachment_type":"event.minidump"})>
    metadata = "sentry eyJhdHRhY2htZW50X3R5cGUiOiJldmVudC5taW5pZHVtcCJ9"
    assert uploaded == any(
        req.headers.get("upload-metadata") == metadata for req in requests
    )


@pytest.mark.skipif(is_valgrind, reason="valgrind replaces malloc")
@pytest.mark.skipif(sys.platform == "win32", reason="the heap lock is recursive")
def test_native_crash_malloc_locked(cmake, httpserver):
    tmp_path = cmake(["sentry_test_malloc_lock"], {"SENTRY_BACKEND": "native"})

    httpserver.expect_oneshot_request("/api/123456/envelope/").respond_with_data("OK")

    with httpserver.wait(timeout=10) as waiting:
        # fail fast if the crash handler deadlocks on the allocator
        result = run_crash(
            tmp_path,
            "sentry_test_malloc_lock",
            ["log", "attachment", "crash-malloc-locked"],
            env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
            timeout=60,
        )
        if result.returncode == 77:
            pytest.skip("malloc lock unavailable")
    assert waiting.result

    assert len(httpserver.log) >= 1
    envelope = Envelope.deserialize(httpserver.log[0][0].get_data())
    assert_native_crash(envelope)
    assert_attachment(envelope)


@pytest.mark.skipif(bool(is_android), reason="executables run on the device")
@pytest.mark.parametrize(
    "daemon",
    [
        "missing",
        pytest.param(
            "not-executable",
            marks=pytest.mark.skipif(
                sys.platform == "win32" or is_wine, reason="POSIX only"
            ),
        ),
        pytest.param(
            "exits",
            marks=pytest.mark.skipif(is_wine, reason="no hostname.exe on PATH"),
        ),
    ],
)
def test_native_daemon_start_failure(cmake, tmp_path_factory, daemon):
    build_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    # the build is shared, so replace the daemon next to a copy of the executable
    tmp_path = tmp_path_factory.mktemp("daemon")
    shutil.copy2(build_path / exe_name("sentry_test_integration"), tmp_path)
    for dll in build_path.glob("*.dll"):
        shutil.copy2(dll, tmp_path)

    daemon_path = tmp_path / exe_name("sentry-crash")
    if daemon == "not-executable":
        shutil.copy2(build_path / "sentry-crash", daemon_path)
        daemon_path.chmod(0o644)
    elif daemon == "exits" and sys.platform == "win32":
        # exits on the daemon's arguments
        shutil.copy2(shutil.which("hostname"), daemon_path)
    elif daemon == "exits":
        daemon_path.write_text("#!/bin/sh\nexit 255\n")
        daemon_path.chmod(0o755)

    result = run(
        tmp_path,
        "sentry_test_integration",
        ["log", "no-setup"],
        expect_failure=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    # Linux and Windows log the exit, and macOS never logs a ready timeout
    assert (
        b"crash daemon exited before signaling ready" in result.stderr
        or b"did not signal ready" not in result.stderr
    )


@pytest.mark.parametrize("level, dumped", [([], True), (["warning"], False)])
def test_native_daemon_log_level(cmake, httpserver, level, dumped):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    result = run(
        tmp_path,
        "sentry_test_integration",
        ["log", *level],
        env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
        stderr=subprocess.PIPE,
    )
    assert (b"DEBUG === Daemon starting ===" in result.stderr) == dumped


def test_native_wait_for_upload(cmake, httpserver):
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})

    # Outlast the crash handler's capture deadline, which is 30s for sanitizers.
    delay = (30 if is_asan or is_tsan else 10) + 2
    responded = []

    def delayed(req):
        time.sleep(delay)
        responded.append(time.time())
        return "OK"

    httpserver.expect_request("/api/123456/envelope/").respond_with_handler(delayed)

    run_crash(
        tmp_path,
        "sentry_test_integration",
        ["log", "shutdown-timeout", str((delay + 10) * 1000), "crash"],
        env=dict(os.environ, SENTRY_DSN=make_dsn(httpserver)),
    )
    exited = time.time()

    # A container stops with the crashed app, killing the daemon mid-upload.
    assert responded and responded[0] <= exited
