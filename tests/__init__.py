import gzip
import subprocess
import os
import io
import json
import sys
import time
import urllib
import pytest
import pprint
import textwrap
import socket
import psutil

sourcedir = os.path.dirname(os.path.dirname(os.path.realpath(__file__)))


def lib_name(name):
    if sys.platform == "win32":
        prefix = "lib" if os.environ.get("TEST_MINGW") else ""
        return prefix + name + ".dll"
    elif sys.platform == "darwin":
        return "lib" + name + ".dylib"
    return "lib" + name + ".so"


def adb(*args, **kwargs):
    # keep stdin open until adb exits, because Android 8 adbd drops the exit
    # status of a command that exits before the client closes its stdin
    read_fd, write_fd = os.pipe()
    try:
        return subprocess.run(
            ["{}/platform-tools/adb".format(os.environ["ANDROID_HOME"]), *args],
            stdin=read_fd,
            **kwargs,
        )
    finally:
        os.close(read_fd)
        os.close(write_fd)


# xdist workers share the device
android_tmp = "/data/local/tmp"
# `scripts/setup-android-sanitizer.sh` pushes the sanitizer runtime here
android_library_path = f".:{android_tmp}"
if os.environ.get("PYTEST_XDIST_WORKER"):
    android_tmp += "/" + os.environ["PYTEST_XDIST_WORKER"]


def exe_name(name):
    if sys.platform == "win32" or os.environ.get("TEST_WINE"):
        return f"{name}.exe"
    return name


def run_command(name):
    name = exe_name(name)
    if os.environ.get("TEST_WINE"):
        return ["wine", name]
    return [name]


# https://docs.pytest.org/en/latest/assert.html#assert-details
pytest.register_assert_rewrite("tests.assertions")

SENTRY_VERSION = "1.0.0-beta.2"
SENTRY_VERSION_BASE = SENTRY_VERSION.split("-", 1)[0]

# must match the fixed id set by the example's "replay-context" arg
REPLAY_ID = "deadbeefdeadbeefdeadbeefdeadbeef"

from .assertions import wait_for_daemon as _wait_for_daemon
from .conditions import is_asan


def make_dsn(httpserver, auth="uiaeosnrtdy", id=123456, proxy_host=False):
    url = urllib.parse.urlsplit(httpserver.url_for("/{}".format(id)))
    # We explicitly use `127.0.0.1` here, because on Windows, `localhost` will
    # first try `::1` (the ipv6 loopback), retry a couple times and give up
    # after a timeout of 2 seconds, falling back to the ipv4 loopback instead.
    host = url.netloc.replace("localhost", "127.0.0.1")
    if proxy_host:
        # To avoid bypassing the proxy for requests to localhost, we need to add this mapping
        # to the hosts file & make the DSN using this alternate hostname
        # see https://learn.microsoft.com/en-us/windows/win32/wininet/enabling-internet-functionality#listing-the-proxy-bypass
        host = host.replace("127.0.0.1", "sentry.native.test")
        _check_sentry_native_resolves_to_localhost()

    return urllib.parse.urlunsplit(
        (
            url.scheme,
            "{}@{}".format(auth, host),
            url.path,
            url.query,
            url.fragment,
        )
    )


def _check_sentry_native_resolves_to_localhost():
    try:
        resolved_ip = socket.gethostbyname("sentry.native.test")
        assert resolved_ip == "127.0.0.1"
    except socket.gaierror:
        pytest.skip("sentry.native.test does not resolve to localhost")


def is_session_envelope(data):
    # compressed transports gzip the whole envelope
    if data[:3] == b"\x1f\x8b\x08":
        data = gzip.decompress(data)
    return b'"type":"session"' in data


def is_session_start_envelope(data):
    """The session's initial update, sent on its own when the session starts."""
    try:
        envelope = Envelope.deserialize(data)
    except Exception:
        return False
    return any(
        item.headers.get("type") == "session"
        and item.payload.json is not None
        and item.payload.json.get("init") is True
        for item in envelope
    )


def is_logs_envelope(data):
    return b'"type":"log"' in data


def is_metrics_envelope(data):
    return b'"type":"trace_metric"' in data


def is_feedback_envelope(data):
    return b'"type":"feedback"' in data


def is_replay_envelope(data):
    return b'"type":"replay_video"' in data


def stage_replay(tmp_path, replay_id=REPLAY_ID):
    """Stage a dummy replay clip + sidecar in `<database>/replays/` the way an
    embedder (e.g. sentry-unreal) would. The SDK treats the mp4 as opaque
    bytes, so no valid video container is needed."""
    replays = tmp_path / ".sentry-native" / "replays"
    replays.mkdir(parents=True)
    video = b"\x00\x00\x00\x1cftyp-dummy-mp4-payload-" * 64
    (replays / f"replay-{replay_id}.mp4").write_bytes(video)
    sidecar = {
        "replayId": replay_id,
        "videoFilename": f"replay-{replay_id}.mp4",
        "replayType": "buffer",
        "segmentId": 0,
        "startTimestampSec": 1782892813.261,
        "endTimestampSec": 1782892828.338,
        "width": 3864,
        "height": 2100,
        "durationMs": 15077,
        "sizeBytes": len(video),
        "frameCount": 58,
        "frameRate": 30,
        # ms since the first video frame; the last one lies outside the clip,
        # and an event without a timestamp is skipped as well
        "inputEvents": [
            {"type": 3, "timestamp": offset_ms, "data": {"source": 2, "type": 2}}
            for offset_ms in (0, 15077, 15078)
        ]
        + [{"type": 3, "data": {"source": 2, "type": 2}}],
    }
    (replays / f"replay-{replay_id}.json").write_text(json.dumps(sidecar))
    return replays, video


def split_log_request_cond(httpserver_log, cond):
    return (
        (httpserver_log[0][0], httpserver_log[1][0])
        if cond(httpserver_log[0][0].get_data())
        else (httpserver_log[1][0], httpserver_log[0][0])
    )


def extract_request(httpserver_log, cond):
    """
    Extract a request matching the condition from the httpserver log.
    Returns (matching_request, remaining_log_entries)

    The remaining_log_entries preserves the original format so it can be
    chained with subsequent extract_request calls.
    """
    for i, entry in enumerate(httpserver_log):
        if cond(entry[0].get_data()):
            others = [httpserver_log[j] for j in range(len(httpserver_log)) if j != i]
            return (entry[0], others)
    return (None, httpserver_log)


def kill_processes(cwd):
    """Kill the processes whose executable lives in `cwd`, and wait for them."""
    procs = []
    for p in psutil.process_iter(["exe"]):
        try:
            exe = p.info["exe"]
            if exe and os.path.samefile(os.path.dirname(exe), cwd):
                p.kill()
                procs.append(p)
        except (OSError, psutil.Error):
            pass
    psutil.wait_procs(procs, timeout=10)


def _run_process(args, cwd, check, timeout, **kwargs):
    with subprocess.Popen(args, cwd=cwd, **kwargs) as process:
        try:
            stdout, stderr = process.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            process.kill()
            if sys.platform == "win32":
                # kill the processes in `cwd` that keep the pipes open, which
                # `subprocess.run()` would wait for forever
                kill_processes(cwd)
                process.communicate()
            else:
                process.wait()
            raise
    if check and process.returncode:
        raise subprocess.CalledProcessError(process.returncode, args, stdout, stderr)
    return subprocess.CompletedProcess(args, process.returncode, stdout, stderr)


def run(
    cwd, exe, args, expect_failure=False, env=None, wait_for_daemon=False, **kwargs
):
    if wait_for_daemon:
        assert (
            "log" in args or exe != "sentry_test_integration"
        ), "sentry_test_integration needs 'log' when waiting for the daemon"
    if env is None:
        env = dict(os.environ)
    if kwargs.get("check"):
        raise pytest.fail.Exception(
            "`check` is inferred from `expect_failure`, and should not be passed in the kwargs"
        )
    check = expect_failure == False
    __tracebackhide__ = True
    kwargs.setdefault("timeout", 300)
    started_at = time.time()
    if os.environ.get("ANDROID_API"):
        # older android emulators do not correctly pass down the returncode
        # so we basically echo the return code, and parse it manually
        is_pipe = kwargs.get("stdout") == subprocess.PIPE
        kwargs["stdout"] = subprocess.PIPE
        child = adb(
            "shell",
            # Android by default only searches for libraries in system
            # directories and the app directory, and only supports RUNPATH
            # since API-24.
            # Since we are no "app" in that sense, we can use
            # `LD_LIBRARY_PATH` to force the android dynamic loader to
            # load `libsentry.so` from the correct library.
            # See https://android.googlesource.com/platform/bionic/+/master/android-changes-for-ndk-developers.md#dt_runpath-support-available-in-api-level-24
            "cd {} && LD_LIBRARY_PATH={} ./{} {}; echo -n ret:$?".format(
                android_tmp, android_library_path, exe, " ".join(args)
            ),
            check=check,
            **kwargs,
        )
        stdout = child.stdout
        child.returncode = int(stdout[stdout.rfind(b"ret:") :][4:])
        child.stdout = stdout[: stdout.rfind(b"ret:")]
        if not is_pipe:
            sys.stdout.buffer.write(child.stdout)
        if expect_failure:
            assert (
                child.returncode != 0
            ), f"command unexpectedly successful: {exe} {" ".join(args)}"
        else:
            assert (
                child.returncode == 0
            ), f"command failed unexpectedly: {exe} {" ".join(args)}"
        if check and child.returncode:
            raise subprocess.CalledProcessError(
                child.returncode, child.args, output=child.stdout, stderr=child.stderr
            )
        return child

    executable = (
        "./{}".format(exe) if sys.platform != "win32" else "{}\\{}".format(cwd, exe)
    )
    cmd = run_command(executable)
    if "asan" in os.environ.get("RUN_ANALYZER", ""):
        asan_options = env.get("ASAN_OPTIONS", "")
        if "detect_leaks" not in asan_options:
            env["ASAN_OPTIONS"] = ":".join(
                filter(
                    None,
                    [asan_options, "detect_leaks=1:detect_invalid_join=0"],
                )
            )
        env["LSAN_OPTIONS"] = "suppressions={}".format(
            os.path.join(sourcedir, "tests", "leaks.txt")
        )
    if "llvm-cov" in os.environ.get("RUN_ANALYZER", ""):
        # continuous mode is only supported on mac right now
        continuous = "%c" if sys.platform == "darwin" else ""
        env["LLVM_PROFILE_FILE"] = f"coverage-%p{continuous}.profraw"
    if "kcov" in os.environ.get("RUN_ANALYZER", ""):
        coverage_dir = os.path.join(cwd, "coverage")
        cmd = [
            "kcov",
            "--include-path={}".format(os.path.join(sourcedir, "src")),
            coverage_dir,
            *cmd,
        ]
    if "valgrind" in os.environ.get("RUN_ANALYZER", ""):
        cmd = [
            "valgrind",
            "--suppressions={}".format(
                os.path.join(sourcedir, "tests", "valgrind.txt")
            ),
            "--error-exitcode=33",
            "--leak-check=yes",
            # keep busy-looping threads from starving the others
            "--fair-sched=yes",
            *cmd,
        ]
    try:
        result = _run_process([*cmd, *args], cwd=cwd, env=env, check=check, **kwargs)
        if wait_for_daemon:
            assert _wait_for_daemon(
                cwd, started_at
            ), "native crash daemon did not finish within timeout"
        if expect_failure:
            assert (
                result.returncode != 0
            ), f"command unexpectedly successful: {cmd} {" ".join(args)}"
        else:
            assert (
                result.returncode == 0
            ), f"command failed unexpectedly: {cmd} {" ".join(args)}"
        return result
    except subprocess.CalledProcessError as e:
        raise pytest.fail.Exception(
            "running command failed with exit status {rc}: {cmd} {args}".format(
                rc=e.returncode, cmd=" ".join(cmd), args=" ".join(args)
            )
        ) from None


def crash_env(env):
    """
    Configure ASAN to not intercept crash signals, so that our native crash
    handler can run and capture the crash.
    """
    # When running under ASAN, disable ASAN's signal handling so our crash
    # handler can run. ASAN would otherwise intercept SIGSEGV/SIGABRT/etc
    # and terminate the process before our handler completes.
    if is_asan:
        # Preserve existing ASAN_OPTIONS and add signal handling overrides
        asan_opts = env.get("ASAN_OPTIONS", "")
        # Disable handling of crash signals so our handler can run
        asan_signal_opts = (
            "handle_segv=0:handle_sigbus=0:handle_abort=0:"
            "handle_sigfpe=0:handle_sigill=0:allow_user_segv_handler=1"
        )
        if asan_opts:
            env = dict(env, ASAN_OPTIONS=f"{asan_opts}:{asan_signal_opts}")
        else:
            env = dict(env, ASAN_OPTIONS=asan_signal_opts)
    return env


def run_crash(tmp_path, exe, args, env, **kwargs):
    """
    Run a crash test.

    When running under ASAN, we configure it to not intercept crash signals
    so that our native crash handler can run and capture the crash.
    """
    return run(tmp_path, exe, args, expect_failure=True, env=crash_env(env), **kwargs)


def check_output(*args, **kwargs):
    stdout = run(*args, stdout=subprocess.PIPE, **kwargs).stdout
    # capturing stdout on windows actually encodes "\n" as "\r\n", which we
    # revert, because it messes with envelope decoding
    stdout = stdout.replace(b"\r\n", b"\n")
    return stdout


# Adapted from: https://raw.githubusercontent.com/getsentry/sentry-python/276acae955ee13f7ac3a7728003626eff6d943a8/sentry_sdk/envelope.py


class Envelope(object):
    def __init__(
        self,
        headers=None,  # type: Optional[Dict[str, str]]
        items=None,  # type: Optional[List[Item]]
    ):
        # type: (...) -> None
        if headers is not None:
            headers = dict(headers)
        self.headers = headers or {}
        if items is None:
            items = []
        else:
            items = list(items)
        self.items = items

    def get_event(self):
        # type: (...) -> Optional[Event]
        for item in self.items:
            event = item.get_event()
            if event is not None:
                return event
        return None

    def __iter__(self):
        # type: (...) -> Iterator[Item]
        return iter(self.items)

    @classmethod
    def deserialize_from(
        cls, f  # type: Any
    ):
        # type: (...) -> Envelope
        headers = json.loads(f.readline())
        items = []
        while 1:
            item = Item.deserialize_from(f)
            if item is None:
                break
            items.append(item)
        return cls(headers=headers, items=items)

    @classmethod
    def deserialize(
        cls, data  # type: bytes
    ):
        # type: (...) -> Envelope

        # check if the data is gzip encoded and extract it before deserialization.
        # 0x1f8b: gzip-magic, 0x08: `DEFLATE` compression method.
        if data[:3] == b"\x1f\x8b\x08":
            with gzip.open(io.BytesIO(data), "rb") as output:
                return cls.deserialize_from(output)

        return cls.deserialize_from(io.BytesIO(data))

    def print_verbose(self, indent=0):
        """Pretty prints the envelope."""
        print(" " * indent + "Envelope:")
        indent += 2
        print(" " * indent + "Headers:")
        indent += 2
        print(textwrap.indent(pprint.pformat(self.headers), " " * indent))
        indent -= 2
        print(" " * indent + "Items:")
        indent += 2
        for item in self.items:
            item.print_verbose(indent)

    def __repr__(self):
        # type: (...) -> str
        return "<Envelope headers=%r items=%r>" % (self.headers, self.items)


class PayloadRef(object):
    def __init__(
        self,
        bytes=None,  # type: Optional[bytes]
        json=None,  # type: Optional[Any]
    ):
        # type: (...) -> None
        self.json = json
        self.bytes = bytes

    def print_verbose(self, indent=0):
        """Pretty prints the item."""
        print(" " * indent + "Payload:")
        indent += 2
        if self.bytes:
            payload = self.bytes.encode("utf-8", errors="replace")
        if self.json:
            payload = pprint.pformat(self.json)
        try:
            print(textwrap.indent(payload, " " * indent))
        except UnicodeEncodeError:
            # Windows CI appears fickle, and we put emojis in the json
            payload = payload.encode("ascii", errors="replace").decode()
            print(textwrap.indent(payload, " " * indent))

    def __repr__(self):
        # type: (...) -> str
        return "<Payload bytes=%r json=%r>" % (self.bytes, self.json)


class Item(object):
    def __init__(
        self,
        payload,  # type: Union[bytes, text_type, PayloadRef]
        headers=None,  # type: Optional[Dict[str, str]]
    ):
        if headers is not None:
            headers = dict(headers)
        elif headers is None:
            headers = {}
        self.headers = headers
        if isinstance(payload, bytes):
            payload = PayloadRef(bytes=payload)
        else:
            payload = payload

        self.payload = payload

    def get_event(self):
        # type: (...) -> Optional[Event]
        # Transactions are events with a few extra fields, so return them as well.
        if (
            self.headers.get("type") in ["event", "transaction"]
            and self.payload.json is not None
        ):
            return self.payload.json
        return None

    @classmethod
    def deserialize_from(
        cls, f  # type: Any
    ):
        # type: (...) -> Optional[Item]
        line = f.readline().rstrip()
        if not line:
            return None
        headers = json.loads(line)
        length = headers["length"]
        payload = f.read(length)
        if (
            headers.get("type")
            in [
                "event",
                "feedback",
                "session",
                "transaction",
                "user_report",
                "log",
                "trace_metric",
                "client_report",
            ]
            or headers.get("content_type")
            == "application/vnd.sentry.attachment-ref+json"
        ):
            rv = cls(headers=headers, payload=PayloadRef(json=json.loads(payload)))
        else:
            rv = cls(headers=headers, payload=payload)
        f.readline()
        return rv

    @classmethod
    def deserialize(
        cls, bytes  # type: bytes
    ):
        # type: (...) -> Optional[Item]
        return cls.deserialize_from(io.BytesIO(bytes))

    def print_verbose(self, indent=0):
        """Pretty prints the item."""
        item_type = self.headers.get("type", "?").capitalize()
        print(" " * indent + f"{item_type}:")
        indent += 2
        print(" " * indent + "Headers:")
        indent += 2
        headers = pprint.pformat(self.headers)
        print(textwrap.indent(headers, " " * indent))
        indent -= 2
        self.payload.print_verbose(indent)

    def __repr__(self):
        # type: (...) -> str
        return "<Item headers=%r payload=%r>" % (
            self.headers,
            self.payload,
        )
