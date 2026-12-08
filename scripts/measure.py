#!/usr/bin/env python3
"""Run one workload and sample ScaleMM's preallocated pool usage."""

import argparse
import math
from pathlib import Path
import subprocess
import sys
import time

MIB = 1024 * 1024
PAGE_SIZE = 4096
DEFAULT_STATS = Path('/sys/module/module_buddy/parameters/pool_stats')


def read_pool_stats(path):
    values = {}
    for line in path.read_text().splitlines():
        if '=' not in line:
            continue
        key, value = line.split('=', 1)
        raw_value = value.strip()
        try:
            values[key.strip()] = int(raw_value)
        except ValueError:
            values[key.strip()] = float(raw_value)

    required = (
        'pool_reserved_bytes', 'pool_buddy_allocated_bytes',
        'pool_buddy_free_bytes', 'pool_live_payload_bytes',
        'pool_buddy_internal_fragmentation_bytes',
        'compressed_pages_total', 'compressed_payload_bytes_total',
        'live_compressed_pages',
    )
    missing = [key for key in required if key not in values]
    if missing:
        raise ValueError('missing fields in pool_stats: ' + ', '.join(missing))

    reserved = values['pool_reserved_bytes']
    buddy_used = values['pool_buddy_allocated_bytes']
    buddy_free = values['pool_buddy_free_bytes']
    payload = values['pool_live_payload_bytes']
    fragmentation = values['pool_buddy_internal_fragmentation_bytes']
    if any(values[key] < 0 for key in required):
        raise ValueError('negative Pool statistic')
    if buddy_used + buddy_free != reserved:
        raise ValueError(
            'Buddy allocated + free capacity does not equal Pool reserved capacity'
        )
    if payload + fragmentation != buddy_used:
        raise ValueError(
            'Live payload + Buddy internal fragmentation does not equal '
            'Buddy allocated capacity'
        )
    if reserved == 0:
        raise ValueError(
            'Pool reserved size is zero; check that module_buddy was built '
            'with POOL_LIMIT > 0 and the module is loaded'
        )

    return values


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--stats', type=Path, default=DEFAULT_STATS,
                        help=f'pool statistics parameter (default: {DEFAULT_STATS})')
    parser.add_argument('--interval', type=float, default=0.1,
                        help='sampling interval in seconds (default: 0.1)')
    parser.add_argument('command', nargs=argparse.REMAINDER,
                        help='workload command; separate it with --')
    args = parser.parse_args()

    command = args.command
    if command and command[0] == '--':
        command = command[1:]
    if not command:
        parser.error('specify a workload command after --')
    if not math.isfinite(args.interval) or args.interval <= 0:
        parser.error('--interval must be a positive finite number')

    try:
        before = read_pool_stats(args.stats)
    except (OSError, ValueError) as exc:
        parser.error(f'cannot read Pool statistics: {exc}')

    reserved = before['pool_reserved_bytes']
    peak_buddy_used = before['pool_buddy_allocated_bytes']
    peak_buddy_free = before['pool_buddy_free_bytes']
    peak_payload = before['pool_live_payload_bytes']
    peak_fragmentation = before['pool_buddy_internal_fragmentation_bytes']
    peak_pages = before['live_compressed_pages']
    peak_time = 0.0
    after = before
    start = time.monotonic()
    process = None
    return_code = None

    try:
        def record():
            nonlocal peak_buddy_used, peak_buddy_free, peak_payload
            nonlocal peak_fragmentation, peak_time, peak_pages, after
            now = time.monotonic() - start
            after = read_pool_stats(args.stats)
            if after['pool_reserved_bytes'] != reserved:
                raise RuntimeError(
                    'Pool reserved size changed during measurement '
                    f"({reserved} -> {after['pool_reserved_bytes']})"
                )
            current_used = after['pool_buddy_allocated_bytes']
            if current_used > peak_buddy_used:
                peak_buddy_used = current_used
                peak_buddy_free = after['pool_buddy_free_bytes']
                peak_payload = after['pool_live_payload_bytes']
                peak_fragmentation = after['pool_buddy_internal_fragmentation_bytes']
                peak_time = now
                peak_pages = after['live_compressed_pages']

        process = subprocess.Popen(command)
        while True:
            try:
                return_code = process.wait(timeout=args.interval)
                record()
                break
            except subprocess.TimeoutExpired:
                record()

    except KeyboardInterrupt:
        if process is not None and process.poll() is None:
            process.terminate()
            return_code = process.wait()
        print('Measurement interrupted.', file=sys.stderr)
        return 130
    except (OSError, ValueError, RuntimeError) as exc:
        if process is not None and process.poll() is None:
            print(f'Measurement error: {exc}; stopping workload.', file=sys.stderr)
            process.terminate()
            return_code = process.wait()
        else:
            print(f'Measurement error: {exc}', file=sys.stderr)
        return 1

    # Take one final snapshot even if the workload exited between samples.
    try:
        after = read_pool_stats(args.stats)
        if after['pool_reserved_bytes'] != reserved:
            raise RuntimeError('Pool reserved size changed during measurement')
        final_used = after['pool_buddy_allocated_bytes']
        if final_used > peak_buddy_used:
            peak_buddy_used = final_used
            peak_buddy_free = after['pool_buddy_free_bytes']
            peak_payload = after['pool_live_payload_bytes']
            peak_fragmentation = after['pool_buddy_internal_fragmentation_bytes']
            peak_time = time.monotonic() - start
            peak_pages = after['live_compressed_pages']
    except (OSError, ValueError, RuntimeError) as exc:
        print(f'WARNING: final Pool snapshot unavailable: {exc}', file=sys.stderr)

    compressed_pages = (after['compressed_pages_total'] -
                        before['compressed_pages_total'])
    compressed_payload = (after['compressed_payload_bytes_total'] -
                          before['compressed_payload_bytes_total'])
    if compressed_pages < 0 or compressed_payload < 0:
        print('ERROR: compression counters decreased during measurement', file=sys.stderr)
        return 1

    original_bytes = compressed_pages * PAGE_SIZE
    average_payload = compressed_payload / compressed_pages if compressed_pages else 0.0
    average_ratio = 100.0 * average_payload / PAGE_SIZE if compressed_pages else None
    utilization = 100.0 * peak_buddy_used / reserved

    print('\n===== Compression Summary (Cumulative) =====')
    print(f'Total Compressed Pages       : {compressed_pages:,}')
    print(f'Original Data Size           : {original_bytes / MIB:,.2f} MiB')
    print(f'Compressed Data Size         : {compressed_payload / MIB:,.2f} MiB')
    print(f'Avg. Compressed Page Size    : {average_payload:,.2f} B' if compressed_pages
          else 'Avg. Compressed Page Size    : N/A')
    if average_ratio is not None:
        print(f'Compressed Size Ratio        : {average_ratio:.2f}%')
        print(f'Space Saving Ratio           : {100.0 - average_ratio:.2f}%')
    else:
        print('Compressed Size Ratio        : N/A')
        print('Space Saving Ratio           : N/A')

    print('\n===== Compression Pool =====')
    print(f'Total Pool Reserved          : {reserved / MIB:,.6f} MiB')
    print(f'Peak Buddy Allocated         : {peak_buddy_used / MIB:,.6f} MiB')
    print(f'Peak Buddy Free              : {peak_buddy_free / MIB:,.6f} MiB')
    print(f'Peak Buddy Utilization       : {utilization:.2f}%')
    print(f'Peak Live Compressed Payload : {peak_payload / MIB:,.6f} MiB')
    print(f'Peak Buddy Internal Frag.    : {peak_fragmentation / MIB:,.6f} MiB')
    print(f'Compressed Pages at Peak     : {peak_pages:,}')
    print(f'Original Data Size at Peak   : {peak_pages * PAGE_SIZE / MIB:,.2f} MiB')
    print(f'Time to Peak                 : {peak_time:.2f} s')
    print(f'Sampling Interval            : {args.interval * 1000:.0f} ms')

    print('\n===== Workload Status =====')
    print('Exit Status                  : ' +
          ('Success' if return_code == 0 else f'Failed ({return_code})'))
    return return_code if return_code is not None else 1


if __name__ == '__main__':
    sys.exit(main())

