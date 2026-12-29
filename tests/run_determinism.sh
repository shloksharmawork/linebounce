#!/bin/sh
set -e
BIN="$1"
FIRST=$("$BIN")
i=2
while [ "$i" -le 100 ]; do
    GOT=$("$BIN")
    if [ "$GOT" != "$FIRST" ]; then
        echo "Determinism FAILED on launch $i: expected $FIRST, got $GOT" >&2
        exit 1
    fi
    i=$((i + 1))
done
echo "PASS: identical trace hash ($FIRST) across 100 separate process launches"
