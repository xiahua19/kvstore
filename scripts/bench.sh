#!/usr/bin/env bash
# Runs the benchmark matrix of the README and prints it as markdown tables.
#
#   scripts/bench.sh [BUILD_DIR] [SECONDS]
#
# Every case preloads its working set, then runs for SECONDS (default 3).
# The working set is about 600 MB of values in the default 1 GiB store. The
# disk tier cases write to a temporary directory, which is removed at exit.
set -euo pipefail

BUILD_DIR="${1:-build}"
SECONDS_PER_RUN="${2:-3}"
BENCH="$BUILD_DIR/bin/kvstore_bench"
HERE="$(cd "$(dirname "$0")" && pwd)"
DISK_DIR="$(mktemp -d)"
trap 'rm -rf "$DISK_DIR"' EXIT
if [[ ! -x "$BENCH" ]]; then
    echo "build the benchmarks first: cmake -S . -B $BUILD_DIR -DKVSTORE_BUILD_BENCH=ON" >&2
    exit 1
fi

# label|bench arguments
CASES=(
    "value|--threads 1 --value-size 128 --keys 1000000"
    "value|--threads 4 --value-size 128 --keys 1000000"
    "value|--threads 8 --value-size 128 --keys 1000000"
    "value|--threads 16 --value-size 128 --keys 1000000"
    "value|--threads 1 --value-size 1024 --keys 500000"
    "value|--threads 4 --value-size 1024 --keys 500000"
    "value|--threads 8 --value-size 1024 --keys 500000"
    "value|--threads 16 --value-size 1024 --keys 500000"
    "value|--threads 1 --value-size 16384 --keys 40000"
    "value|--threads 4 --value-size 16384 --keys 40000"
    "value|--threads 8 --value-size 16384 --keys 40000"
    "value|--threads 16 --value-size 16384 --keys 40000"
    "value|--threads 1 --value-size 262144 --keys 2400"
    "value|--threads 4 --value-size 262144 --keys 2400"
    "value|--threads 8 --value-size 262144 --keys 2400"
    "value|--threads 16 --value-size 262144 --keys 2400"
    "put-only|--threads 16 --value-size 1024 --keys 500000 --put-ratio 1"
    "get-only|--threads 16 --value-size 1024 --keys 500000 --put-ratio 0"
    "batch|--threads 16 --value-size 1024 --keys 500000 --batch 16"
    "batch|--threads 16 --value-size 1024 --keys 500000 --batch 64"
    "checksum|--threads 16 --value-size 16384 --keys 40000 --checksum"
    "replicas|--threads 16 --value-size 1024 --keys 250000 --replicas 2 --segments 2"
    "segments|--threads 16 --value-size 1024 --keys 500000 --segments 4"
    "frequency|--threads 16 --value-size 1024 --keys 500000 --policy frequency"
)

# With the disk tier on; --disk-path is added below. The `disk` cases are
# the 1 KiB `value` cases with every object also written to disk. The
# `cold-read` cases empty memory after every key was given a disk copy and
# read each key once, so that every read copies its value back from disk.
DISK_CASES=(
    "disk|--threads 1 --value-size 1024 --keys 500000"
    "disk|--threads 4 --value-size 1024 --keys 500000"
    "disk|--threads 16 --value-size 1024 --keys 500000"
    "cold-read|--threads 1 --value-size 1024 --keys 400000 --capacity 2147483648 --cold-reads"
    "cold-read|--threads 4 --value-size 1024 --keys 400000 --capacity 2147483648 --cold-reads"
    "cold-read|--threads 16 --value-size 1024 --keys 400000 --capacity 2147483648 --cold-reads"
)

echo "| 场景 | 值 | 线程 | 总 ops/s | put ops/s | put MB/s | put p50/p99 µs | get ops/s | get MB/s | get p50/p99 µs | 命中率 | 驱逐 | 错误 |"
echo "|---|---|---:|---:|---:|---:|---|---:|---:|---|---:|---:|---:|"

for entry in "${CASES[@]}"; do
    label="${entry%%|*}"
    args="${entry#*|}"
    # shellcheck disable=SC2086
    "$BENCH" $args --seconds "$SECONDS_PER_RUN" --json |
        python3 "$HERE/bench_report.py" "$label"
done

echo
echo "| 场景 | 值 | 线程 | 总 ops/s | put p50/p99 µs | get p50/p99 µs | 命中率 | 写入磁盘 | 未写磁盘 | 磁盘读 | 磁盘驱逐 | 错误 |"
echo "|---|---|---:|---:|---|---|---:|---:|---:|---:|---:|---:|"

for entry in "${DISK_CASES[@]}"; do
    label="${entry%%|*}"
    args="${entry#*|}"
    # shellcheck disable=SC2086
    "$BENCH" $args --disk-path "$DISK_DIR/$label" \
        --seconds "$SECONDS_PER_RUN" --json |
        python3 "$HERE/bench_report.py" --disk "$label"
done
