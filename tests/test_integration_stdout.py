import os
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

from . import check_output, run, run_command, Envelope
from .assertions import (
    assert_attachment,
    assert_meta,
    assert_breadcrumb,
    assert_stacktrace,
    assert_event,
    assert_inproc_crash,
    assert_minidump,
    assert_before_send,
    assert_no_before_send,
    assert_no_crash_timestamp,
    assert_breakpad_crash,
    assert_exception,
    wait_for,
)
from .conditions import has_breakpad, has_files, is_qemu, is_wine


@pytest.mark.skipif(is_qemu, reason="unreliable under qemu-user")
@pytest.mark.xfail(
    bool(os.environ.get("TEST_MINGW")),
    reason="DbgHelp cannot read MinGW DWARF symbols",
    raises=pytest.RaisesExc(AssertionError, match="^missing symbolicated frames"),
    strict=True,
)
def test_capture_stdout(cmake):
    tmp_path = cmake(
        ["sentry_test_integration"],
        {
            "SENTRY_BACKEND": "none",
            "SENTRY_TRANSPORT": "none",
        },
    )

    output = check_output(
        tmp_path,
        "sentry_test_integration",
        ["stdout", "attachment", "capture-event", "add-stacktrace"],
    )
    envelope = Envelope.deserialize(output)

    assert_meta(envelope)
    assert_breadcrumb(envelope)
    assert_attachment(envelope)
    assert_stacktrace(envelope)

    assert_event(envelope)


@pytest.mark.skipif(is_qemu, reason="unreliable under qemu-user")
@pytest.mark.xfail(
    bool(os.environ.get("TEST_MINGW")),
    reason="DbgHelp cannot read MinGW DWARF symbols",
    raises=pytest.RaisesExc(AssertionError, match="^missing symbolicated frames"),
    strict=True,
)
def test_capture_stdout_attach_stacktrace(cmake):
    tmp_path = cmake(
        ["sentry_test_integration"],
        {
            "SENTRY_BACKEND": "none",
            "SENTRY_TRANSPORT": "none",
        },
    )

    output = check_output(
        tmp_path,
        "sentry_test_integration",
        ["stdout", "attach-stacktrace", "capture-event"],
    )
    envelope = Envelope.deserialize(output)

    assert_meta(envelope)
    assert_stacktrace(envelope)

    thread = envelope.get_event()["threads"]["values"][0]
    assert thread["current"] is True
    assert thread["crashed"] is False

    assert_event(envelope)


def test_capture_stdout_without_attach_stacktrace(cmake):
    tmp_path = cmake(
        ["sentry_test_integration"],
        {
            "SENTRY_BACKEND": "none",
            "SENTRY_TRANSPORT": "none",
        },
    )

    output = check_output(
        tmp_path,
        "sentry_test_integration",
        ["stdout", "capture-event"],
    )
    envelope = Envelope.deserialize(output)

    assert_meta(envelope)
    assert "threads" not in envelope.get_event()

    assert_event(envelope)


@pytest.mark.skipif(is_qemu, reason="unreliable under qemu-user")
@pytest.mark.xfail(
    bool(os.environ.get("TEST_MINGW")),
    reason="DbgHelp cannot read MinGW DWARF symbols",
    raises=pytest.RaisesExc(AssertionError, match="^missing symbolicated frames"),
    strict=True,
)
def test_capture_stdout_attach_stacktrace_keeps_exception(cmake):
    tmp_path = cmake(
        ["sentry_test_integration"],
        {
            "SENTRY_BACKEND": "none",
            "SENTRY_TRANSPORT": "none",
        },
    )

    output = check_output(
        tmp_path,
        "sentry_test_integration",
        ["stdout", "attach-stacktrace", "capture-exception", "add-stacktrace"],
    )
    envelope = Envelope.deserialize(output)

    assert_meta(envelope)
    assert_stacktrace(envelope, inside_exception=True)
    assert "threads" not in envelope.get_event()


def copy_except(src: Path, dst: Path, exceptions: list[str] = None) -> None:
    """
    Recursively copy everything from src to dst, except for entries whose
    names are in `exceptions`.
    """
    exceptions = set(exceptions or [])

    dst.mkdir(parents=True, exist_ok=True)

    for entry in src.iterdir():
        if entry.name in exceptions:
            continue

        dest = dst / entry.name
        if entry.is_dir():
            shutil.copytree(entry, dest, symlinks=True)
        else:
            shutil.copy2(entry, dest)


def test_dynamic_sdk_name_override(cmake):
    tmp_path = cmake(
        ["sentry_test_integration"],
        {
            "SENTRY_BACKEND": "none",
            "SENTRY_TRANSPORT": "none",
        },
    )

    output = check_output(
        tmp_path,
        "sentry_test_integration",
        ["stdout", "override-sdk-name", "capture-event"],
    )
    envelope = Envelope.deserialize(output)

    assert_meta(envelope, sdk_override="sentry.native.android.flutter")
    assert_event(envelope)


def test_sdk_name_override(cmake):
    sdk_name = "cUsToM.SDK"
    tmp_path = cmake(
        ["sentry_test_integration"],
        {
            "SENTRY_BACKEND": "none",
            "SENTRY_TRANSPORT": "none",
            "SENTRY_SDK_NAME": sdk_name,
        },
    )

    output = check_output(
        tmp_path,
        "sentry_test_integration",
        ["stdout", "capture-event"],
    )
    envelope = Envelope.deserialize(output)

    assert_meta(envelope, sdk_override=sdk_name)
    assert_event(envelope)


@pytest.mark.skipif(not has_files, reason="test needs a local filesystem")
def test_multi_process(cmake):
    # NOTE: It would have been nice to do *everything* in a unicode-named
    # directory, but apparently cmake does not like that either.
    tmp_path = cmake(
        ["sentry_test_integration"],
        {"SENTRY_BACKEND": "none", "SENTRY_TRANSPORT": "none"},
    )

    cwd = tmp_path.joinpath("unicode ❤️ Юля")
    cwd.mkdir()
    cmd = run_command(str(tmp_path / "sentry_test_integration"))

    child1 = subprocess.Popen([*cmd, "sleep"], cwd=cwd)
    child2 = subprocess.Popen([*cmd, "sleep"], cwd=cwd)

    def list_db(suffix):
        try:
            return [
                db_run
                for db_run in os.listdir(os.path.join(cwd, ".sentry-native"))
                if db_run.endswith(suffix)
            ]
        except FileNotFoundError:
            return []

    # while the processes are running, we expect two runs
    assert wait_for(lambda: len(list_db(".run")) == 2)

    # kill the children
    child1.terminate()
    child2.terminate()
    child1.wait()
    child2.wait()

    # and start another process that cleans up the old runs
    subprocess.run(cmd, cwd=cwd)

    assert len(list_db(".run")) == 0
    assert len(list_db(".lock")) == 0


def run_stdout_for(backend, cmake, example_args, build_args=None, env=None):
    build_args = dict(build_args or {})
    build_args.update({"SENTRY_BACKEND": backend, "SENTRY_TRANSPORT": "none"})

    tmp_path = cmake(["sentry_test_integration"], build_args)

    run(tmp_path, "sentry_test_integration", example_args, expect_failure=True, env=env)

    return tmp_path, check_output(
        tmp_path, "sentry_test_integration", ["stdout", "no-setup"]
    )


def run_crash_stdout_for(backend, cmake, example_args):
    return run_stdout_for(backend, cmake, ["attachment", "crash"] + example_args)


def assert_crash_hint_attachments(envelope, callback):
    assert not any(
        item.headers.get("filename") in ("CMakeCache.txt", "bytes.bin")
        for item in envelope
    )
    assert any(
        item.headers.get("filename") == "callback.txt"
        and item.payload.bytes == callback.replace("-", "_").encode()
        for item in envelope
    )


def test_inproc_crash_stdout(cmake):
    tmp_path, output = run_crash_stdout_for("inproc", cmake, [])

    envelope = Envelope.deserialize(output)

    assert_no_crash_timestamp(has_files, tmp_path)
    assert_meta(envelope, integration="inproc")
    assert_breadcrumb(envelope)
    assert_attachment(envelope)
    assert_inproc_crash(envelope)


@pytest.mark.parametrize(
    "backend",
    [
        "inproc",
        pytest.param(
            "breakpad",
            marks=pytest.mark.skipif(
                not has_breakpad or is_qemu, reason="test needs breakpad backend"
            ),
        ),
    ],
)
@pytest.mark.skipif(is_qemu, reason="unreliable under qemu-user")
def test_abort_stdout(cmake, backend):
    """Test that a normal abort() call is captured by inproc and breakpad backends.

    This verifies that our SIGABRT handling changes (which bail out early
    for abort() on the handler thread or during recursion) don't break
    normal abort() capture from user code.
    """
    tmp_path, output = run_stdout_for(backend, cmake, ["attachment", "abort"])

    envelope = Envelope.deserialize(output)

    assert_no_crash_timestamp(has_files, tmp_path)
    assert_meta(envelope, integration=backend)
    assert_breadcrumb(envelope)
    assert_attachment(envelope)
    if backend == "inproc":
        assert_inproc_crash(envelope)
    elif backend == "breakpad":
        assert_minidump(envelope)
        assert_breakpad_crash(envelope)
    else:
        pytest.fail(f"unsupported backend: {backend}")


@pytest.mark.skipif(not has_breakpad, reason="test needs breakpad backend")
@pytest.mark.skipif(
    sys.platform != "win32", reason="test needs a Job Object memory limit"
)
def test_breakpad_oom_crash_memory_reserve_stdout(cmake):
    """Test that a crash is captured after the process ran out of memory."""
    tmp_path, output = run_stdout_for(
        "breakpad",
        cmake,
        ["crash-memory-reserve", "oom-exhaust"],
        env=dict(os.environ, SENTRY_TEST_OOM_LIMIT="256"),
    )

    envelope = Envelope.deserialize(output)

    assert_minidump(envelope)
    assert_breakpad_crash(envelope)


@pytest.mark.skipif(is_qemu, reason="unreliable under qemu-user")
def test_inproc_crash_stdout_before_send(cmake):
    tmp_path, output = run_crash_stdout_for("inproc", cmake, ["before-send"])

    envelope = Envelope.deserialize(output)

    assert_no_crash_timestamp(has_files, tmp_path)
    assert_meta(envelope, integration="inproc")
    assert_breadcrumb(envelope)
    assert_crash_hint_attachments(envelope, "before-send")
    assert_inproc_crash(envelope)
    assert_before_send(envelope)


@pytest.mark.skipif(is_qemu, reason="unreliable under qemu-user")
def test_inproc_crash_stdout_discarding_on_crash(cmake):
    tmp_path, output = run_crash_stdout_for("inproc", cmake, ["discarding-on-crash"])

    # since the on_crash() handler discards further processing we expect an empty response
    assert len(output) == 0

    assert_no_crash_timestamp(has_files, tmp_path)


@pytest.mark.skipif(is_qemu, reason="unreliable under qemu-user")
def test_inproc_crash_stdout_before_send_and_on_crash(cmake):
    tmp_path, output = run_crash_stdout_for(
        "inproc", cmake, ["before-send", "on-crash"]
    )

    # the on_crash() hook retains the event
    envelope = Envelope.deserialize(output)
    # but we expect no event modification from before_send() since setting on_crash() disables before_send()
    assert_no_before_send(envelope)

    assert_no_crash_timestamp(has_files, tmp_path)
    assert_meta(envelope, integration="inproc")
    assert_breadcrumb(envelope)
    assert_crash_hint_attachments(envelope, "on-crash")
    assert_inproc_crash(envelope)


@pytest.mark.skipif(is_qemu, reason="unreliable under qemu-user")
def test_inproc_crash_stdout_hanging_handler_thread(cmake):
    """Test that a crash still ends the process if the handler thread is stuck.

    The `on_crash` hook never returns here. In the wild, the handler thread can
    block on a lock that the crashed thread holds (e.g. the dynamic linker lock
    after a crash inside `dlclose`).
    """
    tmp_path = cmake(
        ["sentry_test_integration"],
        {"SENTRY_BACKEND": "inproc", "SENTRY_TRANSPORT": "none"},
    )

    child = run(
        tmp_path,
        "sentry_test_integration",
        ["crash", "hanging-on-crash"],
        expect_failure=True,
        stdout=subprocess.PIPE,
        # `adb shell` does not keep stderr apart before API 24
        stderr=subprocess.STDOUT,
        timeout=60,
    )

    assert child.returncode != 0
    assert b"handler thread did not ACK within timeout" in child.stdout


@pytest.mark.parametrize(
    "stack_size",
    [
        None,  # uses default of 64KiB
        # no test with 16KiB since `inproc` fails with that handler stack size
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
def test_inproc_stack_overflow_stdout(cmake, stack_size):
    env = dict(os.environ)
    if stack_size:
        env["SENTRY_HANDLER_STACK_SIZE"] = stack_size
    tmp_path, output = run_stdout_for(
        "inproc", cmake, ["log", "attachment", "stack-overflow"], env=env
    )

    envelope = Envelope.deserialize(output)

    assert_no_crash_timestamp(has_files, tmp_path)
    assert_meta(envelope, integration="inproc")
    assert_breadcrumb(envelope)
    assert_attachment(envelope)
    assert_inproc_crash(envelope)


@pytest.mark.skipif(not has_breakpad or is_qemu, reason="test needs breakpad backend")
def test_breakpad_crash_stdout(cmake):
    tmp_path, output = run_crash_stdout_for("breakpad", cmake, [])

    envelope = Envelope.deserialize(output)

    assert_no_crash_timestamp(has_files, tmp_path)
    assert_meta(envelope, integration="breakpad")
    assert_breadcrumb(envelope)
    assert_attachment(envelope)
    assert_minidump(envelope)
    assert_breakpad_crash(envelope)


@pytest.mark.skipif(not has_breakpad or is_qemu, reason="test needs breakpad backend")
def test_breakpad_crash_stdout_before_send(cmake):
    tmp_path, output = run_crash_stdout_for("breakpad", cmake, ["before-send"])

    envelope = Envelope.deserialize(output)

    assert_no_crash_timestamp(has_files, tmp_path)
    assert_meta(envelope, integration="breakpad")
    assert_breadcrumb(envelope)
    assert_crash_hint_attachments(envelope, "before-send")
    assert_minidump(envelope)
    assert_before_send(envelope)
    assert_breakpad_crash(envelope)


@pytest.mark.skipif(not has_breakpad or is_qemu, reason="test needs breakpad backend")
def test_breakpad_crash_stdout_discarding_on_crash(cmake):
    tmp_path, output = run_crash_stdout_for("breakpad", cmake, ["discarding-on-crash"])

    # since the on_crash() handler discards further processing we expect an empty response
    assert len(output) == 0

    assert_no_crash_timestamp(has_files, tmp_path)


@pytest.mark.skipif(not has_breakpad or is_qemu, reason="test needs breakpad backend")
def test_breakpad_crash_stdout_before_send_and_on_crash(cmake):
    tmp_path, output = run_crash_stdout_for(
        "breakpad", cmake, ["before-send", "on-crash"]
    )

    # the on_crash() hook retains the event
    envelope = Envelope.deserialize(output)
    # but we expect no event modification from before_send() since setting on_crash() disables before_send()
    assert_no_before_send(envelope)

    assert_no_crash_timestamp(has_files, tmp_path)
    assert_meta(envelope, integration="breakpad")
    assert_breadcrumb(envelope)
    assert_crash_hint_attachments(envelope, "on-crash")
    assert_breakpad_crash(envelope)


@pytest.mark.parametrize(
    "stack_size",
    [
        None,  # uses default of 64KiB
        pytest.param(
            "16",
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
@pytest.mark.skipif(not has_breakpad or is_qemu, reason="test needs breakpad backend")
@pytest.mark.skipif(is_wine, reason="Wine does not terminate after stack overflow")
def test_breakpad_stack_overflow_stdout(cmake, stack_size):
    env = dict(os.environ)
    if stack_size:
        env["SENTRY_HANDLER_STACK_SIZE"] = stack_size
    tmp_path, output = run_stdout_for(
        "breakpad", cmake, ["attachment", "stack-overflow"], env=env
    )

    envelope = Envelope.deserialize(output)

    assert_no_crash_timestamp(has_files, tmp_path)
    assert_meta(envelope, integration="breakpad")
    assert_breadcrumb(envelope)
    assert_attachment(envelope)
    assert_minidump(envelope)
    assert_breakpad_crash(envelope)


@pytest.mark.skipif(not is_wine, reason="test needs Wine")
def test_wine_context(cmake):
    tmp_path = cmake(
        ["sentry_test_integration"],
        {
            "SENTRY_BACKEND": "none",
            "SENTRY_TRANSPORT": "none",
        },
    )
    env = dict(os.environ)
    env.pop("STEAM_COMPAT_DATA_PATH", None)

    output = check_output(
        tmp_path,
        "sentry_test_integration",
        ["stdout", "capture-event"],
        env=env,
    )
    context = Envelope.deserialize(output).get_event()["contexts"]["wine"]

    version = subprocess.check_output(["wine", "--version"], text=True).split()[0]
    assert version.startswith("wine-")
    assert context == {
        "type": "runtime",
        "name": "Wine",
        "version": version.removeprefix("wine-"),
    }
