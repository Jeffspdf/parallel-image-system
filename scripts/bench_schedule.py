#!/usr/bin/env python3
"""Discrete-event simulation of a fixed tile workload (all times in ms)."""
import argparse
from collections import deque
import heapq
from statistics import mean

# Submission time, priority, number of tiles, service time per tile.
WORKLOAD = (
    (0, "normal", 24, 80),
    (20, "normal", 16, 60),
    (50, "high", 6, 40),
    (105, "normal", 12, 70),
    (110, "high", 8, 50),
    (280, "high", 4, 55),
)


def simulate(workers, priority):
    high, normal = deque(), deque()
    busy = []  # One completion record per busy worker.
    first, last = {}, {}
    arrival = 0
    while arrival < len(WORKLOAD) or busy or high or normal:
        next_arrival = WORKLOAD[arrival][0] if arrival < len(WORKLOAD) else float("inf")
        now = min(next_arrival, busy[0][0] if busy else float("inf"))
        while busy and busy[0][0] == now:
            end, job = heapq.heappop(busy)
            last[job] = end
        while arrival < len(WORKLOAD) and WORKLOAD[arrival][0] == now:
            _, level, count, _ = WORKLOAD[arrival]
            queue = high if priority and level == "high" else normal
            queue.extend([arrival] * count)
            arrival += 1
        while len(busy) < workers and (high or normal):
            job = (high or normal).popleft()
            first.setdefault(job, now)
            heapq.heappush(busy, (now + WORKLOAD[job][3], job))
    high_wait = [first[j] - start for j, (start, level, _, _) in enumerate(WORKLOAD) if level == "high"]
    normal_time = [last[j] - start for j, (start, level, _, _) in enumerate(WORKLOAD) if level == "normal"]
    return mean(high_wait), mean(normal_time)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--workers", type=int, default=4)
    args = parser.parse_args()
    if args.workers < 1:
        parser.error("--workers must be positive")
    print(f"Simulation: {len(WORKLOAD)} jobs, {args.workers} workers")
    print("policy     high mean wait (ms)    normal mean turnaround (ms)")
    for policy in ("FIFO", "Priority"):
        wait, turnaround = simulate(args.workers, policy == "Priority")
        print(f"{policy:8} {wait:21.2f} {turnaround:30.2f}")


if __name__ == "__main__":
    main()
