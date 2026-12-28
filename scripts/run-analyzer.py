#!/usr/bin/env python3

import argparse
import fnmatch
import json
import os
import re
import subprocess
from pathlib import Path

BACKENDS = ("none", "inproc", "breakpad", "crashpad", "native")
PROJECT_DIR = Path(__file__).resolve().parent.parent
CFLAGS = {"gcc": "-fanalyzer", "msvc": "/analyze"}
WARNINGS = {
    "gcc": re.compile(
        r"^(?P<file>.+?):(?P<line>\d+):\d+: warning: "
        r"(?P<message>.*) \[(?P<code>-Wanalyzer-[\w-]+)\]$"
    ),
    "msvc": re.compile(
        r"^\s*(?P<file>.+?)\((?P<line>\d+)(?:,\d+)?\): warning "
        r"(?P<code>C(?:6\d{3}|2[68]\d{3}|33\d{3})): "
        r"(?P<message>.*?)(?: \[[^\]]+\.vcxproj\])?$"
    ),
}


def run(command, *, check=True, env=None):
    print("+ {}".format(" ".join(map(str, command))), flush=True)
    return subprocess.run(command, cwd=PROJECT_DIR, check=check, env=env)


def configure(build_dir, backend, env=None):
    run(
        [
            "cmake",
            "-S",
            PROJECT_DIR,
            "-B",
            build_dir,
            "-DCMAKE_BUILD_TYPE=Debug",
            "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
            "-DSENTRY_BUILD_EXAMPLES=OFF",
            "-DSENTRY_BUILD_TESTS=OFF",
            "-DSENTRY_BACKEND={}".format(backend),
        ],
        env=env,
    )


def codechecker(build_root):
    run(["CodeChecker", "version"])

    compilation = []

    for backend in BACKENDS:
        build_dir = build_root / backend
        configure(build_dir, backend)
        run(["cmake", "--build", build_dir, "--target", "sentry", "--parallel"])

        with (build_dir / "compile_commands.json").open() as commands:
            compilation.extend(json.load(commands))

    compilation_database = build_root / "compile_commands.json"
    with compilation_database.open("w") as commands:
        json.dump(compilation, commands)

    disabled_checkers = (
        "readability-magic-numbers",
        "cppcoreguidelines-avoid-magic-numbers",
        "readability-else-after-return",
        "clang-diagnostic-reserved-identifier",
        "clang-diagnostic-reserved-macro-identifier",
        "cert-err33-c",
    )
    result = run(
        [
            "CodeChecker",
            "check",
            "--jobs",
            str(os.cpu_count()),
            "--analyzers",
            "clangsa",
            "clang-tidy",
            "cppcheck",
            *("--disable={}".format(checker) for checker in disabled_checkers),
            "--print-steps",
            "--ignore",
            PROJECT_DIR / ".codechecker-ignore",
            "--suppress",
            PROJECT_DIR / ".codechecker-suppress",
            "--logfile",
            compilation_database,
        ],
        check=False,
    )
    return result.returncode


def compiler(analyzer, build_root):
    env = dict(os.environ, CFLAGS=CFLAGS[analyzer], CXXFLAGS=CFLAGS[analyzer])
    with (PROJECT_DIR / ".codechecker-ignore").open() as ignore:
        ignored = [line[1:].strip() for line in ignore if line.startswith("-")]
    findings = {}

    for backend in BACKENDS:
        build_dir = build_root / backend
        configure(build_dir, backend, env)
        command = [
            "cmake",
            "--build",
            build_dir,
            "--target",
            "sentry",
            "--parallel",
            "--clean-first",
        ]
        print("+ {}".format(" ".join(map(str, command))), flush=True)
        with subprocess.Popen(
            command,
            cwd=PROJECT_DIR,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            errors="replace",
        ) as build:
            for output in build.stdout:
                print(output, end="", flush=True)
                warning = WARNINGS[analyzer].match(output.rstrip())
                if not warning:
                    continue
                path = os.path.normpath(os.path.join(build_dir, warning["file"]))
                if any(fnmatch.fnmatch(path, glob) for glob in ignored):
                    continue
                path = Path(os.path.relpath(path, PROJECT_DIR)).as_posix()
                key = (path, int(warning["line"]), warning["code"])
                findings.setdefault(key, warning["message"])
        if build.returncode:
            raise subprocess.CalledProcessError(build.returncode, command)

    for (path, line, code), message in sorted(findings.items()):
        message = "{} [{}]".format(message, code).replace("%", "%25")
        print("::error file={},line={}::{}".format(path, line, message))
    return 1 if findings else 0


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("analyzer", choices=("codechecker", *CFLAGS))
    analyzer = parser.parse_args().analyzer
    build_root = PROJECT_DIR / "build" / analyzer

    if analyzer == "codechecker":
        return codechecker(build_root)
    return compiler(analyzer, build_root)


if __name__ == "__main__":
    raise SystemExit(main())
