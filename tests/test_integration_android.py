import time

import pytest

from . import Envelope, adb, run
from .assertions import assert_memory_context
from .conditions import has_native, is_android, is_asan, is_tsan

pytestmark = pytest.mark.skipif(
    not is_android,
    reason="Tests need Android",
)


@pytest.mark.skipif(
    not has_native,
    reason="Tests need the native backend enabled",
)
def test_native_android(cmake):
    database_path = "/data/local/tmp/.sentry-native"

    def find_run_files(pattern, timeout=30 if is_asan or is_tsan else 10):
        deadline = time.time() + timeout
        last_result = None
        while last_result is None or time.time() < deadline:
            last_result = adb(
                "shell",
                f'for f in {database_path}/*.run/{pattern}; do [ -f "$f" ] && echo "$f"; done',
                capture_output=True,
                text=True,
                check=False,
            )
            if last_result.returncode == 0 and last_result.stdout.strip():
                return [
                    line.strip()
                    for line in last_result.stdout.splitlines()
                    if line.strip()
                ]
            time.sleep(0.5)
        if last_result is not None:
            print(last_result.stdout)
            print(last_result.stderr)
        return []

    tmp_path = cmake(
        ["sentry_test_integration"],
        {"SENTRY_BACKEND": "native", "SENTRY_TRANSPORT": "none"},
    )

    adb("shell", f"rm -rf {database_path}", check=True)
    assert find_run_files("__sentry-crash.dmp", timeout=0) == []

    try:
        run(tmp_path, "sentry_test_integration", ["log", "crash"], expect_failure=True)

        minidumps = find_run_files("__sentry-crash.dmp")
        assert minidumps, "native backend should create a minidump on Android"

        local_minidump = tmp_path / "android.dmp"
        adb("pull", minidumps[0], str(local_minidump), check=True, capture_output=True)
        assert local_minidump.stat().st_size > 0

        envelopes = find_run_files("*.envelope")
        assert envelopes, "native backend should create a crash envelope on Android"

        local_envelope = tmp_path / "android.envelope"
        adb("pull", envelopes[0], str(local_envelope), check=True, capture_output=True)
        event = Envelope.deserialize(local_envelope.read_bytes()).get_event()

        def getprop(name):
            return adb(
                "shell", "getprop", name, capture_output=True, text=True, check=True
            ).stdout.strip()

        device = event["contexts"]["device"]
        assert device["manufacturer"] == getprop("ro.product.manufacturer")
        assert device["brand"] == getprop("ro.product.brand")
        assert device["model"] == getprop("ro.product.model")
        assert device["model_id"] == getprop("ro.build.id")
        assert device["family"] == device["model"].split(" ")[0]
        assert device["arch"]
        assert_memory_context(event)

        # the daemon unwinds the unedited frame-pointer capture with CFI
        frames = event["exception"]["values"][0]["stacktrace"]["frames"]
        assert {frame["trust"] for frame in frames[:-1]} == {"cfi"}, frames
        assert any(frame.get("function") == "main" for frame in frames), frames
    finally:
        adb("shell", f"rm -rf {database_path}", check=False)
