import os
import shutil
import subprocess
import sys

import pytest
from pytest_httpserver import HTTPServer

from . import crash_env, make_dsn, Envelope
from .assertions import assert_minidump, assert_native_crash
from .conditions import has_native, is_android, is_asan, is_qemu, is_wine

pytestmark = pytest.mark.skipif(
    not (
        has_native
        and sys.platform == "linux"
        and not is_android
        and not is_qemu
        and not is_wine
        and shutil.which("docker")
    ),
    reason="Requires Docker and native backend on Linux",
)


def _docker_gateway():
    """
    Return the host address that containers reach on the default bridge
    network, or None if Docker is unavailable.
    """
    if not shutil.which("docker"):
        return None
    try:
        result = subprocess.run(
            [
                "docker",
                "network",
                "inspect",
                "bridge",
                "--format",
                "{{range .IPAM.Config}}{{.Gateway}}{{end}}",
            ],
            capture_output=True,
            timeout=30,
        )
    except subprocess.TimeoutExpired:
        return None
    gateway = result.stdout.decode().strip()
    return gateway if result.returncode == 0 and gateway else None


def _docker_cmd(cmd, build_dir, env):
    """
    Wrap `cmd` to run as PID 1 of a throwaway container with the host's
    libraries and a read-only build directory. The database lives in the
    container's own filesystem. The `hello-world` image is empty apart from one
    binary, so its layout cannot clash with the host's.
    """
    mounts = [
        path
        for path in ("/usr", "/lib", "/lib32", "/lib64", "/etc/ld.so.cache")
        if os.path.exists(path)
    ]
    return [
        "docker",
        "run",
        "--rm",
        *(
            arg
            for path in mounts
            for arg in ("-v", f"{os.path.realpath(path)}:{path}:ro")
        ),
        "-v",
        f"{build_dir}:{build_dir}:ro",
        "-w",
        "/tmp",
        *(arg for key, value in env.items() for arg in ("-e", f"{key}={value}")),
        "hello-world",
        *cmd,
    ]


@pytest.fixture
def docker_httpserver():
    gateway = _docker_gateway()
    if not gateway:
        pytest.skip("Docker is unavailable")
    server = HTTPServer(host=gateway, port=0)
    server.start()
    yield server
    server.clear()
    if server.is_running():
        server.stop()


@pytest.mark.skipif(is_asan, reason="sentry_crash() under ASan does not kill PID 1")
def test_docker_ephemeral_crash(cmake, docker_httpserver):
    """
    Crash in a throwaway container without persistent storage: the crash and
    the crashed session are sent before the container exits.
    """
    tmp_path = cmake(["sentry_test_integration"], {"SENTRY_BACKEND": "native"})
    exe = str(tmp_path / "sentry_test_integration")

    docker_httpserver.expect_request("/api/123456/envelope/").respond_with_data("OK")

    result = subprocess.run(
        _docker_cmd(
            [exe, "log", "start-session", "crash"],
            tmp_path,
            crash_env({"SENTRY_DSN": make_dsn(docker_httpserver)}),
        ),
        capture_output=True,
        timeout=60,
    )
    assert result.returncode != 0, result.stderr.decode(errors="replace")

    envelopes = [
        Envelope.deserialize(entry[0].get_data()) for entry in docker_httpserver.log
    ]
    crash = next(envelope for envelope in envelopes if envelope.get_event())
    assert_native_crash(crash)
    assert_minidump(crash)
    sessions = [
        item.payload.json
        for envelope in envelopes
        for item in envelope
        if item.headers.get("type") == "session"
    ]
    assert any(session["status"] == "crashed" for session in sessions)
