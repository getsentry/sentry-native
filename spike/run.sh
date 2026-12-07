#!/bin/bash
# Spike runner, run inside the Linux container:
#   /spike/run.sh <kind> [samples] [interval_ms] [wait_ms]
# Prints the SPIKE lines and the symbolized tree. Sends to $SENTRY_DSN; without
# a real DSN set, it uses the stdout transport and nothing leaves the machine.
kind=$1
export SPIKE_SAMPLES=${2:-100} SPIKE_INTERVAL_MS=${3:-50} SPIKE_WAIT_MS=${4:-1000}
export SPIKE_HANG=$kind SPIKE_HANG_MS=${SPIKE_HANG_MS:-8000}
export SPIKE_DUMP_JSON=/tmp/fg-$kind.json SPIKE_DUMP_FRAMES=/tmp/frames-$kind.txt
transport=stdout
if [ -n "$SENTRY_DSN" ]; then transport=""; else export SENTRY_DSN=https://key@localhost/42; fi
echo "=== $kind samples=$SPIKE_SAMPLES interval=${SPIKE_INTERVAL_MS}ms wait=${SPIKE_WAIT_MS}ms"
/src/build-spike-linux/sentry_test_integration $transport app-hang >/dev/null 2>/tmp/err-$kind.txt
grep SPIKE /tmp/err-$kind.txt
[ -f /tmp/fg-$kind.json ] && [ -z "$QUIET" ] && python3 /src/spike/fgtree.py /tmp/fg-$kind.json /tmp/frames-$kind.txt
