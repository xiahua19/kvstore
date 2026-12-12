#!/usr/bin/env python3
"""Turns one --json line of kvstore_bench into a markdown table row.

The first argument names the case in the first column. With --disk the row
ends in the columns of the disk tier table of the README.
"""
import json
import sys


def main():
    arguments = sys.argv[1:]
    row = json.loads(sys.stdin.readline())
    label = next(a for a in arguments if not a.startswith("--"))
    disk = "--disk" in arguments
    value = row["value_size"]
    if value >= 1 << 20:
        size = f"{value >> 20} MiB"
    elif value >= 1 << 10:
        size = f"{value >> 10} KiB"
    else:
        size = f"{value} B"
    if row.get("batch", 1) > 1:
        label += f"={row['batch']}"
    if row.get("replicas", 1) > 1:
        label += f"={row['replicas']}x"

    cells = [
        label,
        size,
        str(row["threads"]),
        f"{row['ops_per_second']:,.0f}",
    ]
    if disk:
        cells += [
            f"{row['put_p50_us']:.1f} / {row['put_p99_us']:.1f}",
            f"{row['get_p50_us']:.1f} / {row['get_p99_us']:.1f}",
            f"{row['hit_rate'] * 100:.1f}%",
            f"{row['disk_offloads']:,.0f}",
            f"{row['disk_dropped']:,.0f}",
            f"{row['disk_hits']:,.0f}",
            str(row["disk_evicted_objects"]),
        ]
    else:
        cells += [
            f"{row['put_ops_per_second']:,.0f}",
            f"{row['put_mb_per_second']:,.0f}",
            f"{row['put_p50_us']:.1f} / {row['put_p99_us']:.1f}",
            f"{row['get_ops_per_second']:,.0f}",
            f"{row['get_mb_per_second']:,.0f}",
            f"{row['get_p50_us']:.1f} / {row['get_p99_us']:.1f}",
            f"{row['hit_rate'] * 100:.1f}%",
            str(row["evicted_objects"]),
        ]
    cells.append(str(row["errors"]))
    print("| " + " | ".join(cells) + " |")


if __name__ == "__main__":
    main()
