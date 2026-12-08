#!/usr/bin/env python3

import argparse
import csv
import os
import time
import subprocess

from pathlib import Path
from datetime import datetime

GIB = 1024 ** 3
PAGE_SIZE = os.sysconf("SC_PAGE_SIZE")
INTERVAL = 1.0

# ==========================================
# Arguments
# ==========================================
parser = argparse.ArgumentParser()

parser.add_argument(
    "--system",
    required=True,
    choices=[
        "linuxmm",
        "llfree",
        "intervalvm",
        "scaleswap",
        "hawkeye",
        "scalemm"
    ]
)

parser.add_argument("command", nargs=argparse.REMAINDER)
args = parser.parse_args()

command = args.command

if command and command[0] == "--":
    command = command[1:]

if not command:
    parser.error("Benchmark command is required")

# ==========================================
# Result directory
# ==========================================
timestamp = datetime.now().strftime("%Y%m%d_%H%M%S")

result = (
    Path(__file__).resolve().parent
    / "resource_results"
    / args.system
    / timestamp
)

result.mkdir(parents=True, exist_ok=False)

# ==========================================
# CPU utilization
# ==========================================
def read_cpu():
    with open("/proc/stat") as f:
        return list(map(int, f.readline().split()[1:9]))


def calculate_cpu(before, after):
    delta = [b - a for a, b in zip(before, after)]

    user, nice, system, idle, iowait, irq, softirq, steal = delta

    total = sum(delta)

    if total <= 0:
        return [0.0] * 5

    busy = user + nice + system + irq + softirq

    return [
        100 * busy / total,
        100 * (user + nice) / total,
        100 * (system + irq + softirq) / total,
        100 * idle / total,
        100 * iowait / total
    ]


# ==========================================
# Page allocation counter
# ==========================================
def read_alloc(filename):
    raw = Path("/proc/vmstat").read_text()

    (result / filename).write_text(raw)

    counters = [
        int(line.split()[1])
        for line in raw.splitlines()
        if line.startswith("pgalloc_")
    ]

    if not counters:
        raise RuntimeError("pgalloc counters not found")

    return sum(counters)


# ==========================================
# Memory usage
# ==========================================
def read_memory():
    info = {}

    with open("/proc/meminfo") as f:
        for line in f:
            key, value = line.split(":", 1)
            info[key] = int(value.split()[0])

    used = info["MemTotal"] - info["MemAvailable"]

    return used * 1024 / GIB


# ==========================================
# Benchmark
# ==========================================
print("=" * 60)
print(f"System : {args.system}")
print(f"Kernel : {os.uname().release}")
print(f"CPU    : {os.cpu_count()}")
print(f"Command: {' '.join(command)}")
print(f"Result : {result}")
print("=" * 60, flush=True)

memory_samples = []

with open(result / "resource_usage.csv", "w") as csvfile, \
     open(result / "stress.log", "w") as logfile:

    writer = csv.writer(csvfile)

    writer.writerow([
        "elapsed_sec",
        "cpu_util_pct",
        "user_pct",
        "system_pct",
        "idle_pct",
        "iowait_pct",
        "memory_used_gib"
    ])

    initial_memory = read_memory()
    alloc_before = read_alloc("vmstat_before.txt")
    cpu_before = read_cpu()

    cpu_previous = cpu_before

    start = time.monotonic()

    process = subprocess.Popen(
        command,
        stdout=logfile,
        stderr=subprocess.STDOUT
    )

    next_sample = start + INTERVAL

    try:
        while True:
            try:
                returncode = process.wait(
                    timeout=max(
                        0,
                        next_sample - time.monotonic()
                    )
                )
                break

            except subprocess.TimeoutExpired:
                now = time.monotonic()

                cpu_current = read_cpu()
                cpu_usage = calculate_cpu(
                    cpu_previous, cpu_current
                )

                memory = read_memory()
                memory_samples.append(memory)

                writer.writerow([
                    f"{now - start:.3f}",
                    *[f"{v:.4f}" for v in cpu_usage],
                    f"{memory:.6f}"
                ])

                csvfile.flush()

                print(
                    f"[{now - start:7.2f}s] "
                    f"CPU: {cpu_usage[0]:6.2f}% | "
                    f"Memory: {memory:8.3f} GiB",
                    flush=True
                )

                cpu_previous = cpu_current
                next_sample += INTERVAL

    except KeyboardInterrupt:
        process.terminate()
        process.wait()
        raise

    end = time.monotonic()

    cpu_after = read_cpu()
    alloc_after = read_alloc("vmstat_after.txt")
    final_memory = read_memory()

    # Final partial interval
    cpu_usage = calculate_cpu(cpu_previous, cpu_after)

    writer.writerow([
        f"{end - start:.3f}",
        *[f"{v:.4f}" for v in cpu_usage],
        f"{final_memory:.6f}"
    ])

# ==========================================
# Calculate summary
# ==========================================
execution_time = end - start

cpu_average = calculate_cpu(cpu_before, cpu_after)

allocated_pages = alloc_after - alloc_before
allocated_memory = allocated_pages * PAGE_SIZE / GIB

average_memory = (
    sum(memory_samples) / len(memory_samples)
    if memory_samples else None
)

peak_memory = max(
    [initial_memory, final_memory] + memory_samples
)

peak_increase = peak_memory - initial_memory

summary = [
    "=" * 60,
    "Stress Resource Usage Summary",
    "=" * 60,
    f"System                   : {args.system}",
    f"Kernel                   : {os.uname().release}",
    f"Execution Time           : {execution_time:.3f} s",
    f"Exit Status              : {returncode}",
    "",
    "[CPU Utilization]",
    f"Average CPU Utilization  : {cpu_average[0]:.3f} %",
    f"Average User CPU         : {cpu_average[1]:.3f} %",
    f"Average System CPU       : {cpu_average[2]:.3f} %",
    f"Average Idle CPU         : {cpu_average[3]:.3f} %",
    f"Average IO Wait          : {cpu_average[4]:.3f} %",
    "",
    "[Page Allocation]",
    f"Page Size                : {PAGE_SIZE} bytes",
    f"Allocated Pages Before   : {alloc_before:,}",
    f"Allocated Pages After    : {alloc_after:,}",
    f"Total Allocated Pages    : {allocated_pages:,}",
    f"Total Allocated Memory   : {allocated_memory:.3f} GiB",
    "",
    "[Memory Usage]",
    f"Initial Memory Usage     : {initial_memory:.3f} GiB",
    f"Final Memory Usage       : {final_memory:.3f} GiB"
]

if average_memory is not None:
    summary.append(
        f"Average Memory Usage     : {average_memory:.3f} GiB"
    )
else:
    summary.append("Average Memory Usage     : N/A")

summary.extend([
    f"Peak Memory Usage        : {peak_memory:.3f} GiB",
    f"Peak Memory Increase     : {peak_increase:.3f} GiB",
    f"Memory Samples           : {len(memory_samples)}",
    "",
    f"Result Directory         : {result}",
    "=" * 60
])

summary = "\n".join(summary)

(result / "summary.txt").write_text(summary + "\n")

print()
print(summary)

if allocated_pages <= 0:
    print("WARNING: Check pgalloc counters")

raise SystemExit(returncode)

