#!/bin/sh
# @file_purpose Convenience wrapper that runs make in parallel for the all, test and clean targets.
# Builds FPM2.  Usage: ./build.sh [all|test|clean]   (default: all)
set -e
cd "$(dirname "$0")"
JOBS=$( (nproc || sysctl -n hw.ncpu || echo 2) 2>/dev/null )
target="${1:-all}"
make -j"$JOBS" "$target"
[ "$target" = all ] && echo "Built: build/fpm2"
exit 0
