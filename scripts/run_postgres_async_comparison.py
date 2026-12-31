#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0

"""Run the PostgreSQL sync/async research matrix and retain each paired measurement."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import statistics
import subprocess
import sys


WORKLOADS = ("lookup", "write", "transaction", "hot_transaction", "slow_lookup")
MODES = ("sync", "async")
SETTINGS = (
    "postgres_version", "libpq_version", "max_connections", "shared_buffers",
    "synchronous_commit", "fsync", "track_io_timing", "jit",
)
TIMINGS = (
    "ops_per_second", "p50_ms", "p95_ms", "p99_ms", "max_ms", "queue_p99_ms",
    "cpu_ms_per_1000_ops", "worker_threads", "peak_leases", "pool_utilization",
)
WAITS = (
    "running_observations", "io_waits", "lock_waits", "client_waits", "lwlock_waits", "timeout_waits", "other_waits",
)


def positive(text):
    value = int(text)
    if value < 1:
        raise argparse.ArgumentTypeError("must be at least one")
    return value


def load_case(text):
    try:
        pool, concurrency = map(positive, text.split(":"))
    except (ValueError, argparse.ArgumentTypeError) as error:
        raise argparse.ArgumentTypeError("expected POOL:CONCURRENCY") from error
    return pool, concurrency


def arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--case", type=load_case, action="append", metavar="POOL:CONCURRENCY")
    parser.add_argument("--requests", type=positive, default=2000)
    parser.add_argument("--slow-requests", type=positive, default=400)
    parser.add_argument("--warmup", type=int, default=200)
    parser.add_argument("--repetitions", type=positive, default=5)
    parser.add_argument("--cancel-repetitions", type=positive, default=5)
    args = parser.parse_args()
    if args.warmup < 0:
        parser.error("--warmup must be nonnegative")
    args.case = args.case or [(1, 1), (4, 16), (16, 32)]
    if len(set(args.case)) != len(args.case):
        parser.error("--case values must be unique")
    if not os.environ.get("A2A_TEST_POSTGRES_DSN"):
        parser.error("set A2A_TEST_POSTGRES_DSN to a disposable benchmark database")
    return args


def measurements(args):
    for repetition in range(args.repetitions):
        for workload in WORKLOADS:
            requests = args.slow_requests if workload == "slow_lookup" else args.requests
            for pool, concurrency in args.case:
                yield from pair(workload, repetition, requests, concurrency, pool, args.warmup)
    for repetition in range(args.cancel_repetitions):
        yield from pair("cancel", repetition, 1, 1, 1, 0)


def pair(workload, repetition, requests, concurrency, pool, warmup):
    order = MODES if repetition % 2 == 0 else MODES[::-1]
    for mode in order:
        yield dict(mode=mode, workload=workload, repetition=repetition + 1,
                   requests=requests, concurrency=concurrency, pool=pool, warmup=warmup)


def measure(binary, row):
    keys = ("mode", "workload", "requests", "concurrency", "pool", "warmup")
    result = subprocess.run(
        [binary, *(str(row[key]) for key in keys)], text=True, capture_output=True, timeout=600, check=False,
    )
    row.update(returncode=result.returncode, stderr=result.stderr)
    for line in result.stdout.splitlines():
        key, value = line.split("=", 1)
        row[key] = value if key in SETTINGS else float(value)
    if "cpu_seconds" in row:
        row["cpu_ms_per_1000_ops"] = row["cpu_seconds"] * 1_000_000 / row["requests"]
    return row


def paired_ratio(group, field):
    baseline = {row["repetition"]: row[field] for row in group["sync"]}
    if any(value == 0 for value in baseline.values()):
        return "n/a"
    ratios = [row[field] / baseline[row["repetition"]] for row in group["async"]]
    return f"{statistics.median(ratios):.2f} ({min(ratios):.2f}–{max(ratios):.2f})"


def summary(rows):
    lines = [
        "# PostgreSQL sync/async comparison", "",
        "Cells show sync / async. Timings and utilization are medians of individual runs.",
        "Worker counts exclude the sampler and the blocking driver's controller.",
        "Wait observations are sums of sampled active PostgreSQL backends across repetitions.", "",
        "| Workload | Pool | Concurrency | Ops/s | p50 ms | p95 ms | p99 ms | Max ms | Queue p99 ms | "
        "CPU ms/1k ops | Workers | Peak leases | Utilization % |",
        "|" + "|".join(["---"] * 13) + "|",
    ]
    groups = {}
    for row in rows:
        key = row["workload"], row["pool"], row["concurrency"]
        groups.setdefault(key, {mode: [] for mode in MODES})[row["mode"]].append(row)

    def values(group, key, aggregate, scale=1):
        return " / ".join(
            f"{aggregate(row[key] for row in group[mode]) * scale:.3g}" for mode in MODES
        )

    for (workload, pool, concurrency), group in groups.items():
        if workload != "cancel":
            cells = [values(group, field, statistics.median, 100 if field == "pool_utilization" else 1)
                     for field in TIMINGS]
            lines.append("| " + " | ".join([workload, str(pool), str(concurrency), *cells]) + " |")
    lines.extend([
        "",
        "Paired async/sync ratios show the median and range across repetitions.",
        "",
        "| Workload | Pool | Concurrency | Ops/s | p99 | Driver CPU per operation |",
        "|---|---|---|---|---|---|",
    ])
    for (workload, pool, concurrency), group in groups.items():
        if workload != "cancel":
            cells = [paired_ratio(group, field) for field in ("ops_per_second", "p99_ms", "cpu_ms_per_1000_ops")]
            lines.append("| " + " | ".join([workload, str(pool), str(concurrency), *cells]) + " |")
    lines.extend([
        "",
        "| Workload | Pool | Concurrency | Samples | Running | I/O | Locks | Client | LWLocks | Timeout | Other |",
        "|" + "|".join(["---"] * 11) + "|",
    ])
    for (workload, pool, concurrency), group in groups.items():
        if workload != "cancel":
            cells = [values(group, field, sum) for field in ("wait_samples", *WAITS)]
            lines.append("| " + " | ".join([workload, str(pool), str(concurrency), *cells]) + " |")
    lines.extend(["", "| Cancellation | Median ms | Maximum ms |", "|---|---|---|"])
    cancellation = groups["cancel", 1, 1]
    for label, field in (("Caller completion", "cancel_caller_ms"), ("Backend cleanup", "cancel_backend_ms")):
        lines.append(f"| {label} | {values(cancellation, field, statistics.median)} | "
                     f"{values(cancellation, field, max)} |")
    lines.append(f"\nErrors across {len(rows)} runs: {sum(int(row['errors']) for row in rows)}.")
    return "\n".join(lines) + "\n"


def git(*args):
    return subprocess.run(
        ["git", *args], cwd=Path(__file__).resolve().parents[1], capture_output=True, text=True, check=False,
    )


def metadata(binary):
    quota = Path("/sys/fs/cgroup/cpu.max")
    revision = git("rev-parse", "HEAD")
    status = git("status", "--porcelain", "--untracked-files=no")
    with binary.open("rb") as executable:
        digest = hashlib.file_digest(executable, "sha256").hexdigest()
    return {
        "platform": platform.platform(),
        "logical_cpus": len(os.sched_getaffinity(0)) if hasattr(os, "sched_getaffinity") else os.cpu_count(),
        "cpu_quota": quota.read_text(encoding="utf-8").strip() if quota.is_file() else None,
        "git_revision": revision.stdout.strip() or None,
        "tracked_changes": status.stdout.splitlines() if status.returncode == 0 else None,
        "binary_sha256": digest,
    }


def main():
    args = arguments()
    binary = args.binary.resolve(strict=True)
    args.out.mkdir(parents=True, exist_ok=True)
    rows = []
    settings = None
    with (args.out / "results.jsonl").open("x", encoding="utf-8") as raw:
        for sample in measurements(args):
            print(" ".join(f"{key}={value}" for key, value in sample.items()), flush=True)
            row = measure(binary, sample)
            raw.write(json.dumps(row) + "\n")
            raw.flush()
            if row["returncode"] or row.get("errors") != 0 or row.get("sampler_errors", 0):
                raise RuntimeError(f"comparison failed, see {raw.name}")
            current = {key: row[key] for key in SETTINGS}
            if settings is not None and current != settings:
                raise RuntimeError(f"PostgreSQL settings changed, see {raw.name}")
            settings = current
            rows.append(row)
    (args.out / "metadata.json").write_text(
        json.dumps({**metadata(binary), **settings}, indent=2) + "\n", encoding="utf-8",
    )
    (args.out / "summary.md").write_text(summary(rows), encoding="utf-8")


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.SubprocessError) as error:
        sys.exit(str(error))
