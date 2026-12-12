import ctypes
import json
import os
import subprocess
import pytest
import re
import shutil
import statistics
import sys
import socket
import struct
import threading
from datetime import datetime, timedelta, UTC
from . import adb, run
from .cmake import CMake, build_stats, format_build_stats
from .conditions import has_sccache, is_android, is_wine
import tests

LABEL = "label"
TIME_UNIT = "time_unit"
REAL_TIME = "real_time"
CPU_TIME = "cpu_time"
VALUE = "value"
EXTRA = "extra"
RANGE = "range"

gbenchmarks = {}


def enumerate_unittests():
    regexp = re.compile(r"XX\((.*?)\)")
    # TODO: actually generate the `tests.inc` file with python
    curdir = os.path.dirname(os.path.realpath(__file__))
    with open(os.path.join(curdir, "unit/tests.inc"), "r") as testsfile:
        for line in testsfile:
            match = regexp.match(line)
            if match:
                yield match.group(1)


def pytest_generate_tests(metafunc):
    if "unittest" in metafunc.fixturenames:
        metafunc.parametrize("unittest", enumerate_unittests())


# runs before xdist reads `xdist_group`
@pytest.hookimpl(tryfirst=True)
def pytest_collection_modifyitems(items):
    for item in items:
        params = getattr(getattr(item, "callspec", None), "params", {})
        # retry known intermittent deadlocks in Breakpad tests (#1502)
        if "breakpad" in item.name or any(
            isinstance(value, dict) and value.get("SENTRY_BACKEND") == "breakpad"
            for value in params.values()
        ):
            item.add_marker(pytest.mark.flaky(max_runs=3))
        # WER and its `WerFault.exe` processes are machine-wide
        if "with_wer" in item.keywords:
            item.add_marker(pytest.mark.xdist_group("wer"))


@pytest.fixture(scope="session")
def cmake(tmp_path_factory):
    cmake = CMake(tmp_path_factory)

    yield cmake.compile

    cmake.destroy()


@pytest.fixture(scope="session")
def unreachable_dsn():
    """A DSN that instantly rejects connections.

    On Windows, connecting to a closed port (e.g. 127.0.0.1:19999) causes
    WinHTTP to wait ~2s before failing. This fixture instead runs a TCP
    server that accepts and immediately RSTs the connection, giving the
    SDK an instant connection failure.
    """
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.bind(("127.0.0.1", 0))
    sock.listen(5)
    port = sock.getsockname()[1]

    def reject_loop():
        while True:
            try:
                conn, _ = sock.accept()
                conn.setsockopt(
                    socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0)
                )
                conn.close()
            except OSError:
                break

    thread = threading.Thread(target=reject_loop, daemon=True)
    thread.start()

    yield f"http://uiaeosnrtdy@127.0.0.1:{port}/123456"

    sock.close()


def _get_clock_offset():
    """Measure clock offset between host and Android device."""
    if not is_android:
        return timedelta(0)
    try:
        before = datetime.now(UTC)
        result = adb("shell", "date", "+%s", capture_output=True, text=True)
        after = datetime.now(UTC)
        device_time = datetime.fromtimestamp(int(result.stdout.strip()), tz=UTC)
        host_time = before + (after - before) / 2
        return device_time - host_time
    except (KeyError, ValueError, OSError):
        return timedelta(0)


@pytest.fixture(autouse=True)
def _record_test_start():
    offset = _get_clock_offset()
    tests.now = lambda: datetime.now(UTC) + offset
    tests.test_start = tests.now()


def pytest_addoption(parser):
    parser.addoption(
        "--with_wer",
        action="store_true",
        help="Enables tests for the native and crashpad WER modules on Windows",
    )
    parser.addoption(
        "--benchmark_out",
        action="store",
        help="Output file for benchmark results",
    )


def pytest_runtest_setup(item):
    if "with_wer" in item.keywords and not item.config.getoption("--with_wer"):
        pytest.skip("need --with_wer to run this test")
    if sys.platform == "win32" and item.config.getoption("--with_wer"):
        # WER ignores crashes in processes that inherit SEM_NOGPFAULTERRORBOX,
        # which keeps the crashes of other tests out of the machine-wide WER
        SEM_NOGPFAULTERRORBOX = 0x2
        kernel32 = ctypes.windll.kernel32
        mode = kernel32.GetErrorMode() | SEM_NOGPFAULTERRORBOX
        if "with_wer" in item.keywords:
            mode &= ~SEM_NOGPFAULTERRORBOX
        kernel32.SetErrorMode(mode)


def pytest_runtest_teardown(item):
    # unlike `pytest.exit()`, xdist forwards this from its workers
    if tests.cmake.stop_reason:
        item.session.shouldfail = tests.cmake.stop_reason


# runs before xdist turns `-n` into workers
@pytest.hookimpl(wrapper=True)
def pytest_cmdline_main(config):
    if hasattr(config, "workerinput"):
        # workers parse the original args, which lack the implied `--dist`
        config.option.loadgroup = config.workerinput["loadgroup"]
    elif config.pluginmanager.hasplugin("xdist") and config.option.numprocesses:
        files = [os.path.basename(arg.split("::")[0]) for arg in config.args]
        if "benchmark.py" in files:
            # benchmarks report from the process that runs them
            config.option.numprocesses = 0
        elif config.option.dist in ("no", "load"):
            config.option.dist = "loadgroup"
    return (yield)


@pytest.hookimpl(optionalhook=True)
def pytest_configure_node(node):
    node.workerinput["loadgroup"] = node.config.option.dist == "loadgroup"


# `-n auto` runs a worker per CPU like `nproc`, not per physical core
@pytest.hookimpl(optionalhook=True)
def pytest_xdist_auto_num_workers(config):
    if hasattr(os, "sched_getaffinity"):
        return len(os.sched_getaffinity(0))
    return os.cpu_count()


@pytest.hookimpl(tryfirst=True)
def pytest_configure(config):
    config.option.flaky_success_report = False
    config.addinivalue_line(
        "markers",
        "with_wer: mark test to only run when WER testing is enabled",
    )
    # clear coverage once before xdist workers write their own
    if not hasattr(config, "workerinput") and config.getoption("dist", "no") != "no":
        shutil.rmtree(os.path.join(tests.sourcedir, "coverage"), ignore_errors=True)


@pytest.fixture
def gbenchmark():
    def _load(json_path, label, test_name=None):
        if test_name is None:
            test_name = (
                os.environ.get("PYTEST_CURRENT_TEST")
                .split(" ")[0]
                .replace("[", "_")
                .replace("]", "")
            )

        with open(json_path, "r") as f:
            data = json.load(f)

        if test_name not in gbenchmarks:
            gbenchmarks[test_name] = {
                LABEL: label,
                TIME_UNIT: "",
                REAL_TIME: [],
                CPU_TIME: [],
                RANGE: "logarithmic",
            }

        for benchmark in data["benchmarks"]:
            if benchmark.get("skipped", False) == True:
                pytest.skip(benchmark.get("skip_message", "skipped"))
                break
            gbenchmarks[test_name][TIME_UNIT] = benchmark[TIME_UNIT]
            gbenchmarks[test_name][REAL_TIME].append(benchmark[REAL_TIME])
            gbenchmarks[test_name][CPU_TIME].append(benchmark[CPU_TIME])

    return _load


@pytest.fixture
def gmeasurement():
    def _record(value, label, unit, extra="", test_name=None, range=None):
        if test_name is None:
            test_name = (
                os.environ.get("PYTEST_CURRENT_TEST")
                .split(" ")[0]
                .replace("[", "_")
                .replace("]", "")
            )

        gbenchmarks[test_name] = {
            LABEL: label,
            TIME_UNIT: unit,
            VALUE: value,
            EXTRA: extra,
            RANGE: range,
        }

    return _record


def _get_benchmark(name, separator):
    data = gbenchmarks.get(name)
    if data is None:
        return None

    if VALUE in data:
        benchmark = {
            "name": data[LABEL],
            "unit": data[TIME_UNIT],
            "value": data[VALUE],
            "extra": data[EXTRA],
        }
        if data[RANGE] is not None:
            benchmark[RANGE] = data[RANGE]
        return benchmark

    unit = data[TIME_UNIT]
    real_time = data[REAL_TIME] if data[REAL_TIME] else []
    cpu_time = data[CPU_TIME] if data[CPU_TIME] else []

    extra = [
        f"Min {min(real_time):.3f}{unit}",
        f"Max {max(real_time):.3f}{unit}",
        f"Mean {statistics.mean(real_time):.3f}{unit}",
    ]
    if len(real_time) > 1:
        extra += [f"StdDev {statistics.stdev(real_time):.3f}{unit}"]
    extra += [
        f"Median {statistics.median(real_time):.3f}{unit}",
        f"CPU {statistics.mean(cpu_time):.3f}{unit}" if sys.platform != "win32" else "",
    ]

    benchmark = {
        "name": data[LABEL],
        "unit": unit,
        "value": statistics.median(real_time),
        "extra": separator.join(e for e in extra if e),
    }
    if data.get(RANGE) is not None:
        benchmark[RANGE] = data[RANGE]
    return benchmark


def pytest_report_teststatus(report, config):
    if report.when == "call" and report.passed:
        test_name = report.nodeid.replace("[", "_").replace("]", "")
        benchmark = _get_benchmark(test_name, ", ")
        if benchmark:
            return (
                "passed",
                None,
                f"PASSED\n{benchmark['extra']}",
            )
    return None


def pytest_sessionfinish(session, exitstatus):
    json_path = session.config.getoption("--benchmark_out")
    if json_path:
        with open(json_path, "w") as f:
            benchmarks = [_get_benchmark(name, "\n") for name in gbenchmarks.keys()]
            json.dump(benchmarks, f, indent=2)
    # hand the build stats of xdist workers to the controller
    if hasattr(session.config, "workeroutput"):
        session.config.workeroutput["build_stats"] = [
            (
                source_dir and str(source_dir),
                config,
                stats["seconds"],
                sorted(stats["targets"]),
                sorted(stats["tests"]),
            )
            for (source_dir, config), stats in build_stats.items()
        ]


@pytest.hookimpl(optionalhook=True)
def pytest_testnodedown(node, error):
    rows = getattr(node, "workeroutput", {}).get("build_stats", [])
    for source_dir, config, seconds, targets, nodeids in rows:
        stats = build_stats.setdefault(
            (source_dir, config), {"seconds": 0, "targets": set(), "tests": set()}
        )
        stats["seconds"] += seconds
        stats["targets"].update(targets)
        stats["tests"].update(nodeids)


def pytest_sessionstart(session):
    if is_wine:
        # Keep Wine diagnostics from obscuring test output.
        os.environ.setdefault("WINEDEBUG", "-all")
        # Prevent intentional crashes from opening WineDbg and fresh prefixes
        # from prompting to install Wine Mono.
        os.environ.setdefault("WINEDLLOVERRIDES", "winedbg.exe=d;mscoree=d")
    if has_sccache:
        subprocess.run(["sccache", "--zero-stats"], capture_output=True)


def pytest_terminal_summary(terminalreporter):
    if has_sccache and terminalreporter.verbosity > 1:
        result = subprocess.run(
            ["sccache", "--show-stats"], capture_output=True, text=True
        )
        if result.stdout:
            terminalreporter.section("sccache stats")
            terminalreporter.write(result.stdout)
    if build_stats and terminalreporter.verbosity > 1:
        terminalreporter.section("cmake builds")
        terminalreporter.write(format_build_stats(terminalreporter.verbosity > 2))
