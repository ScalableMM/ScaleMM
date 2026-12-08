#!/usr/bin/env python3
import argparse
import ctypes
import mmap
import multiprocessing as mp
import multiprocessing.connection
import os
import re
import resource
import signal
import time
from pathlib import Path
from collections import defaultdict

PAGE = os.sysconf("SC_PAGE_SIZE")
MADV_NOHUGEPAGE = 15

libc = ctypes.CDLL(None, use_errno=True)
libc.madvise.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]
libc.memset.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_size_t]
libc.mlock.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
libc.munlock.argtypes = [ctypes.c_void_p, ctypes.c_size_t]


def gib(n):
    return n / (1024 ** 3)


def get_node(cpu):
    paths = list(
        Path(f"/sys/devices/system/cpu/cpu{cpu}").glob("node[0-9]*")
    )
    if len(paths) != 1:
        raise RuntimeError(f"Cannot identify NUMA node for CPU {cpu}")
    return int(paths[0].name[4:])


def get_memfree(node):
    text = Path(
        f"/sys/devices/system/node/node{node}/meminfo"
    ).read_text()

    m = re.search(
        rf"Node\s+{node}\s+MemFree:\s+(\d+)\s+kB", text
    )
    if not m:
        raise RuntimeError(f"Cannot read NUMA {node} MemFree")

    return int(m.group(1)) * 1024


def get_topology():
    nodes = defaultdict(dict)

    for cpu in sorted(os.sched_getaffinity(0)):
        path = Path(f"/sys/devices/system/cpu/cpu{cpu}/topology")

        core = int((path / "core_id").read_text())
        package = int((path / "physical_package_id").read_text())
        node = get_node(cpu)

        # One worker per physical core (exclude SMT siblings).
        key = (package, core)
        nodes[node][key] = min(
            cpu, nodes[node].get(key, cpu)
        )

    result = {}

    for node, cores in nodes.items():
        # Physical cores sorted by representative CPU id.
        all_cores = sorted(
            ((pkg, core, cpu) for (pkg, core), cpu in cores.items()),
            key=lambda x: x[2],
        )

        result[node] = all_cores

    return result


def fill_order(n):
    """Order in which core indices 0..n-1 become 'full'.

    Group by the number of trailing 1-bits of the index:
      group 0: 0, 2, 4, 6, ...   (i % 2 == 0)   -> 1/2 of cores
      group 1: 1, 5, 9, 13, ...  (i % 4 == 1)   -> next 1/4
      group 2: 3, 11, 19, ...    (i % 8 == 3)   -> next 1/8
      ...
    So 50% = even cores, 75% = even + 1,5,9,..., and so on.
    """
    groups = defaultdict(list)
    for i in range(n):
        t, x = 0, i
        while x & 1:
            t += 1
            x >>= 1
        groups[t].append(i)
    return [groups[t] for t in sorted(groups)]


def pick_full(n, k):
    """Pick k of n core indices following fill_order().

    A partially used group is sampled evenly so the chosen cores
    stay spread out instead of clustering at low indices.
    """
    chosen = []
    for group in fill_order(n):
        need = k - len(chosen)
        if need <= 0:
            break
        if need >= len(group):
            chosen.extend(group)
        else:
            g = len(group)
            chosen.extend(group[(j * g) // need] for j in range(need))
    return sorted(chosen)


def set_memlock_limit(size):
    soft, hard = resource.getrlimit(resource.RLIMIT_MEMLOCK)

    if soft != resource.RLIM_INFINITY and soft < size:
        if hard != resource.RLIM_INFINITY and hard < size:
            raise RuntimeError(
                "MEMLOCK limit too small. "
                "Run: ulimit -l unlimited"
            )

        resource.setrlimit(
            resource.RLIMIT_MEMLOCK, (size, hard)
        )


def worker(cpu, size, ready, stop_r, stop_w):
    mm = None
    view = None

    try:
        # Only the parent may hold the write end, so that closing it
        # wakes every worker with EOF.
        os.close(stop_w)

        # Pin worker to the target physical CPU.
        os.sched_setaffinity(0, {cpu})
        signal.signal(signal.SIGINT, signal.SIG_IGN)
        # Parent's SIGTERM handler is inherited via fork; restore default.
        signal.signal(signal.SIGTERM, signal.SIG_DFL)

        set_memlock_limit(size)

        # Anonymous memory allocation.
        mm = mmap.mmap(
            -1,
            size,
            flags=mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS,
            prot=mmap.PROT_READ | mmap.PROT_WRITE,
        )

        view = ctypes.c_char.from_buffer(mm)
        addr = ctypes.addressof(view)

        # Use regular 4KB pages.
        if libc.madvise(addr, size, MADV_NOHUGEPAGE) != 0:
            raise OSError(ctypes.get_errno(), "madvise failed")

        # First-touch: allocate physical pages on this CPU.
        libc.memset(addr, 0xA5, size)

        # Keep allocated pages resident.
        if libc.mlock(addr, size) != 0:
            raise OSError(ctypes.get_errno(), "mlock failed")

        ready.put(("OK", cpu, size, os.getpid()))

        # Hold memory until the main process closes the stop pipe.
        # Blocks in read(): no CPU use, and it cannot hang the parent
        # even if some other worker has died.
        os.read(stop_r, 1)

        libc.munlock(addr, size)
        del view
        mm.close()

    except BaseException as e:
        ready.put(("ERROR", cpu, str(e), os.getpid()))
        raise


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--ratio", type=float, required=True,
        help="Fraction of physical cores (per NUMA node) whose "
             "memory share is filled completely. 50 = even cores, "
             "75 = even + 1,5,9,..., 25 = 0,4,8,...; others stay empty "
             ", 0 < ratio < 100 (e.g. 80, 85, 87.5).",
    )
    parser.add_argument(
        "--headroom-mib", type=int, default=0,
        help="MiB left free in each core's share when it is 'full' "
             "(covers page tables / process overhead).",
    )
    parser.add_argument(
        "--ready-file",
        help="Create this file once every worker has locked its memory "
             "(lets a wrapper script know when to start the workload).",
    )
    parser.add_argument("--dry-run", action="store_true")
    args = parser.parse_args()

    if not 0 < args.ratio < 100:
        parser.error("--ratio must be between 0 and 100 (exclusive)")

    if os.geteuid() != 0:
        raise SystemExit("Run as root.")

    topology = get_topology()
    plans = []
    max_size = 0

    print(f"\nScaleMM Skewed Memory Reservation")
    print(f"Ratio: {args.ratio}%")
    print("Full cores: even first, then 1,5,9,..., then 3,11,19,...\n")

    for node in sorted(topology):
        all_cores = topology[node]
        n = len(all_cores)

        free = get_memfree(node)

        # Each physical core's fair share of the node's free memory.
        per_core = free // n
        size = per_core - args.headroom_mib * 1024 * 1024
        size = (size // PAGE) * PAGE
        if size <= 0:
            raise SystemExit(f"NUMA {node}: headroom >= per-core share")

        # Number of cores to fill completely on this node.
        k = round(n * args.ratio / 100)
        idx = pick_full(n, k)

        full_cpus = [all_cores[i][2] for i in idx]
        empty_cpus = [c for _, _, c in all_cores if c not in set(full_cpus)]

        jobs = [(cpu, size) for cpu in full_cpus]
        total = size * len(jobs)
        plans.append((node, jobs))
        max_size = max(max_size, size)

        print(
            f"NUMA {node}: "
            f"MemFree={gib(free):.2f} GiB, "
            f"Cores={n}, "
            f"Per-core share={gib(per_core):.3f} GiB"
        )
        print(
            f"  Full  {len(full_cpus)} cores "
            f"({100 * len(full_cpus) / n:.1f}%): "
            f"{gib(size):.3f} GiB each"
        )
        print(f"  Empty {len(empty_cpus)} cores")
        print(f"  Node total: {gib(total):.2f} GiB "
              f"({100 * total / free:.1f}% of MemFree)")
        print(f"  Full  CPUs: {full_cpus}")
        print(f"  Empty CPUs: {empty_cpus}")

    total = sum(sz for _, jobs in plans for _, sz in jobs)

    print(f"\nTotal reservation: {gib(total):.2f} GiB")

    if args.dry_run:
        print("Dry run completed.")
        return

    set_memlock_limit(max_size)

    # A backgrounded process started from a script has SIGINT ignored,
    # so the wrapper stops us with SIGTERM; treat it like Ctrl-C.
    def _on_term(signum, frame):
        raise KeyboardInterrupt

    signal.signal(signal.SIGTERM, _on_term)

    ctx = mp.get_context("fork")
    ready = ctx.Queue()
    stop_r, stop_w = os.pipe()
    workers = []

    try:
        # Launch one reservation worker per selected core.
        for node, jobs in plans:
            for cpu, size in jobs:
                p = ctx.Process(
                    target=worker,
                    args=(cpu, size, ready, stop_r, stop_w),
                    name=f"NUMA{node}-CPU{cpu}",
                    daemon=True,
                )
                p.start()
                workers.append(p)

        # Wait until all workers finish allocation and mlock.
        count = 0

        while count < len(workers):
            status = ready.get(timeout=600)

            if status[0] == "ERROR":
                raise RuntimeError(
                    f"CPU {status[1]} failed: {status[2]}"
                )

            _, cpu, size, pid = status
            count += 1

            print(
                f"[{count}/{len(workers)}] "
                f"CPU {cpu}: {gib(size):.3f} GiB locked "
                f"(PID {pid})",
                flush=True,
            )

        print("\nReservation completed.", flush=True)

        if args.ready_file:
            Path(args.ready_file).write_text(f"{os.getpid()}\n")
        print("Run stress-buddy in another terminal.")
        print("Press Ctrl-C here to release reserved memory.\n")

        # Block (no polling, no CPU) until a worker dies or we get
        # SIGTERM / Ctrl-C, which raises KeyboardInterrupt here.
        mp.connection.wait([p.sentinel for p in workers])
        dead = [p for p in workers if not p.is_alive()]
        raise RuntimeError(
            f"Worker exited unexpectedly: "
            f"{[(p.pid, p.exitcode) for p in dead]}"
        )

    except KeyboardInterrupt:
        print("\nStopping workers...")

    finally:
        os.close(stop_w)

        for p in workers:
            p.join(timeout=10)

        for p in workers:
            if p.is_alive():
                p.terminate()
                p.join()

        ready.close()
        print("Reserved memory released.")


if __name__ == "__main__":
    main()

