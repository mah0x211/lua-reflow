#!/bin/sh
# usage: retry.sh <command> [<args>...]
# Runs a command that downloads something up to three times.
n=1
until "$@"; do
    status=$?
    if [ "$n" -ge 3 ]; then
        exit "$status"
    fi
    echo "retry.sh: attempt $n failed with status $status: $*" >&2
    sleep $((n * 10))
    n=$((n + 1))
done
