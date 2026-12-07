# Hang flamegraph validation spike (throwaway, do not merge)

Milestone 1 of the native hang flamegraphs project. All spike code is marked
`SPIKE` in `src/sentry_app_hang_monitor.c` and `tests/fixtures/integration.c`.

Build and run on Linux (Docker image with clang, cmake and libcurl):

```sh
cd ~/Repos/sentry-native
docker run --rm -v "$PWD":/src sentry-linux-24-img bash -c '
  cmake -B build-spike-linux -DCMAKE_BUILD_TYPE=RelWithDebInfo -DSENTRY_BACKEND=inproc -DSENTRY_BUILD_TESTS=ON &&
  cmake --build build-spike-linux --target sentry_test_integration -j8 &&
  /src/spike/run.sh nanosleep'
```

`run.sh <kind> [samples] [interval_ms] [wait_ms]`, kinds: busy, nanosleep,
poll, mutex, read, vfork, sleep. Without `SENTRY_DSN` it uses the stdout
transport and nothing is sent.

Environment variables read by the SDK side:

| Variable | Meaning |
| --- | --- |
| `SPIKE_SAMPLES` | Samples to take when a hang fires (0: spike off) |
| `SPIKE_INTERVAL_MS` | Time between samples (default 50) |
| `SPIKE_WAIT_MS` | Per-sample wait for the hung thread (default 1000) |
| `SPIKE_DROP_STACKTRACE` | 1: send the event without the snapshot stack trace |
| `SPIKE_IN_APP` | Comma-separated in-app prefixes; unset: main executable; `none`: no flag |
| `SPIKE_DUMP_JSON` / `SPIKE_DUMP_FRAMES` | Write the flamegraph / frame list to a file |

`fgtree.py` prints the tree with symbols and the inline expansion factor
(uses `llvm-symbolizer` in the container).
