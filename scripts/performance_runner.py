#!/usr/bin/env python3
"""Report-only A2A SDK performance test kit runner.

The runner orchestrates the matrix and report generation while delegating measured
operations to the C++ SDK-backed performance driver.
"""

from __future__ import annotations

import argparse
import csv
import json
import math
import os
import platform
import re
import secrets
import signal
import socket
import statistics
import subprocess
import threading
import time
import sys
from dataclasses import asdict, dataclass, replace
from itertools import product
from pathlib import Path
from typing import Callable, Iterable

try:
    import resource
except ImportError:
    resource = None

TRANSPORTS = ("grpc", "jsonrpc", "http_json")
STORE_BACKENDS = ("inmemory", "postgres")
TASK_CREATION_SCENARIO = "SendMessage_CreateTask"
OBSERVER_CLIENT_MODE = "observer"
SHARED_CLIENT_WIRE_SCENARIOS = (
    "SendStreamingMessage_FiniteStream_SharedClient",
    "SubscribeToTask_FirstEventLatency_SharedClient",
)
WIRE_OBSERVER_SCENARIOS = (
    "SendStreamingMessage_FiniteStream",
    "SubscribeToTask_FirstEventLatency",
    "IdleStream_ClientCancellationLatency",
    *SHARED_CLIENT_WIRE_SCENARIOS,
)
SCENARIOS = (
    TASK_CREATION_SCENARIO,
    "GetTask_ExistingTask",
    "CancelTask_WorkingTask",
    "ListTasks_NoPagination",
    "ListTasks_WithPagination",
    "SendMessage_FollowUpExistingTask",
    "SendMessage_FollowUpAtHistoryDepth/8",
    "GetTask_MissingTaskError",
    *WIRE_OBSERVER_SCENARIOS,
    "SubscribeToTask_MultiSubscriber",
    "SubscribeToTask_TerminalCompletionLatency",
    "SubscribeToTask_DisconnectOneSubscriber",
    "PushConfig_Create",
    "PushConfig_Get",
    "PushConfig_List",
    "PushConfig_Delete",
    "PushNotify_EndToEndManyConfigs",
    "PushConfig_ListManyConfigs",
    "PushDelivery_CallbackFanout",
    "PushConfig_CreateMany",
    "PushDelivery_BuildPayload",
)
DEFAULT_REQUESTS = 2_000
DEFAULT_CONCURRENCY = (1, 4)
DEFAULT_PUSH_CONFIG_FANOUT = 8
DEFAULT_BUILD_DIR = "build/performance"
SUBSCRIPTION_DIAGNOSTICS_BUILD_SUFFIX = "-subscription-diagnostics"
SUBSCRIPTION_DIAGNOSTICS_CMAKE_CACHE_PREFIX = "A2A_ENABLE_SUBSCRIPTION_DIAGNOSTICS:BOOL="
DRIVER_NAME = "a2a_performance_driver"
WIRE_DRIVER_NAME = "a2a_wire_performance_driver"
SUT_NAME = "performance_sut"
DEFAULT_WARMUP_SECONDS = 1.0
DEFAULT_DURATION_SECONDS = 0.0
DEFAULT_REPORT_DIR = "perf-artifacts"
FIRST_EVENT_LATENCY_FIELD = "first_event_latency_ms"
STREAM_COMPLETION_LATENCY_FIELD = "stream_completion_latency_ms"
POSTGRES_TAIL_PROFILE = "postgres-tail"
POSTGRES_TAIL_C1_PROFILE = "postgres-tail-c1"
POSTGRES_WRITE_PROFILE = "postgres-write"
POSTGRES_TAIL_PROFILES = (POSTGRES_TAIL_PROFILE, POSTGRES_TAIL_C1_PROFILE)
POSTGRES_PROFILES = (*POSTGRES_TAIL_PROFILES, POSTGRES_WRITE_PROFILE)
CI_PROFILE = "ci"
CI_BASELINE_WORKLOAD = "baseline"
CI_SCALABILITY_CONCURRENCY_LEVELS = (1024, 2048)
SCALABILITY_PROFILE = "scalability"
SCALABILITY_CONCURRENCY = (256, 512, 1024, 2048, 4096, 8192)
SCALABILITY_GET_TASK = "GetTask_ExistingTask"
SCALABILITY_FINITE_STREAM = "SendStreamingMessage_FiniteStream"
SCALABILITY_SUSPENDED = "GetTask_Suspended"
SCALABILITY_SUBSCRIPTIONS = "SubscribeToTask_LongLived"
SCALABILITY_SCENARIOS = (SCALABILITY_GET_TASK, SCALABILITY_SUSPENDED,
                         SCALABILITY_FINITE_STREAM, SCALABILITY_SUBSCRIPTIONS)
SCALABILITY_PARALLEL_GRPC_MIN_CONCURRENCY = 1024
SCALABILITY_MAX_LIMIT = 65536
SCALABILITY_DEFAULT_DURATION = 15.0
SCALABILITY_DEFAULT_HOLD_MS = 5000
SCALABILITY_DEFAULT_SHARD_SIZE = 64
SCALABILITY_DEFAULT_SUSPENDED_MS = 50
SCALABILITY_PENDING_SLOTS_PER_LANE = 4
SCALABILITY_MIN_UTILIZATION = 0.9
SCALABILITY_MAX_RATE_GROWTH = 1.1
SCALABILITY_MIN_LATENCY_GROWTH = 1.2
SCALABILITY_ERROR_FIELDS = ("overload_errors", "resource_errors", "client_errors", "deadline_errors", "other_errors",
                            "server_resource_errors")
SCALABILITY_ADMISSION_PATTERN = re.compile(r"^A2A_PERFORMANCE_ADMISSION measured=(\d+) warmup=(\d+)$", re.MULTILINE)
SCALABILITY_RESOURCE_MESSAGES = ("too many open files", "cannot allocate memory", "out of memory",
                                 "resource temporarily unavailable", "could not start a connection thread",
                                 "cannot assign requested address", "pthread_create failed", "std::bad_alloc")
SCALABILITY_ROW_FIELDS = ("scalability_status", "scalability_signals", "failure", "sut_log",
                          "mean_outstanding_requests", "peak_outstanding_requests", "mean_established_subscriptions",
                          "completed_in_window", "overload_errors", "client_errors", "resource_errors",
                          "deadline_errors", "other_errors", "warmup_errors", "request_limit_reached", "fixture_failed",
                          "fd_soft_limit", "fd_required", "client_shard_size", "suspended_ms", "http_connection_limit",
                          "http_pending_limit", "dispatcher_admission_limit", "dispatcher_pending_limit",
                          "peak_established_subscriptions", "server_admitted_requests", "server_admitted_warmup_requests",
                          "server_resource_errors", "server_resource_log", "host_resource_events", "client_coordinators",
                          "client_coordinator_cpu_seconds", "client_busiest_coordinator_cpu_seconds",
                          "warmup_operations", "warmup_scenario", "warmup_error_breakdown",
                          "measurement_error_breakdown", "first_event_p99_ms")
POSTGRES_WRITE_SCENARIOS = (
    TASK_CREATION_SCENARIO,
    "SendMessage_FollowUpExistingTask",
    "PushConfig_Create",
    "PushConfig_CreateMany",
)
POSTGRES_WRITE_CONCURRENCY = (1, 4, 16, 64)
POSTGRES_WRITE_POOL_SIZES = (64,)
POSTGRES_WRITE_REPETITIONS = 5
POSTGRES_SAMPLE_INTERVAL_SECONDS = 0.05
POSTGRES_TAIL_SCENARIOS = (
    "PushNotify_EndToEndManyConfigs",
    "PushConfig_CreateMany",
    "PushConfig_ListManyConfigs",
    "SendMessage_FollowUpExistingTask",
    TASK_CREATION_SCENARIO,
)
POSTGRES_TAIL_C1_SCENARIOS = ("PushConfig_ListManyConfigs",)
POSTGRES_TAIL_CONCURRENCY = (4, 16, 64)
POSTGRES_TAIL_C1_CONCURRENCY = (1,)
POSTGRES_TAIL_REPETITIONS = 5
DEFAULT_POSTGRES_POOL_SIZE = 4
POSTGRES_TAIL_POOL_SIZES = (4, 16, 64)
POSTGRES_TAIL_C1_POOL_SIZES = (64,)
WIRE_SCENARIOS = (
    "ListTasks_NoPagination",
    "ListTasks_WithPagination",
    TASK_CREATION_SCENARIO,
    "GetTask_ExistingTask",
    "CancelTask_WorkingTask",
    "SendMessage_FollowUpExistingTask",
    "SendMessage_FollowUpAtHistoryDepth/8",
    "GetTask_MissingTaskError",
    *WIRE_OBSERVER_SCENARIOS,
    "PushConfig_Create",
    "PushConfig_Get",
    "PushConfig_List",
    "PushConfig_Delete",
)
WIRE_TRANSPORT_PATHS = {"http_json": "wire_http_json", "jsonrpc": "wire_jsonrpc", "grpc": "wire_grpc"}
WIRE_ONLY_SCENARIOS = ("IdleStream_ClientCancellationLatency", *SHARED_CLIENT_WIRE_SCENARIOS)
SERVER_MODES = ("sync", "async")
ASYNC_SCENARIOS = WIRE_SCENARIOS
ASYNC_CLIENT_SCENARIOS = (
    TASK_CREATION_SCENARIO, "GetTask_ExistingTask", "ListTasks_NoPagination", "ListTasks_WithPagination",
)
RESOURCE_FIELDS = tuple(f"{side}_{metric}" for side in ("server", "client")
                        for metric in ("cpu_seconds", "peak_threads", "peak_rss_kib"))
POSTGRES_DRIVER_RESOURCE_FIELDS = ("driver_cpu_seconds", "driver_peak_threads", "driver_peak_rss_kib",
                                   "driver_resource_window_seconds")
IN_PROCESS_SCENARIOS = tuple(scenario for scenario in SCENARIOS if scenario not in WIRE_ONLY_SCENARIOS)
SUT_READY_TIMEOUT_SECONDS = 30.0
SUT_GRACEFUL_SHUTDOWN_TIMEOUT_SECONDS = 10.0
SUT_FORCE_KILL_TIMEOUT_SECONDS = 10.0
SUT_HEALTH_CHECK_INTERVAL_SECONDS = 0.1
SUT_PORT_RANGE_START = 20_000
SUT_PORT_RANGE_END = 30_000
SUT_PORT_PAIR_STEP = 2
SUT_PORT_PAIR_COUNT = (SUT_PORT_RANGE_END - SUT_PORT_RANGE_START) // SUT_PORT_PAIR_STEP
DEFAULT_DRIVER_TIMEOUT_SECONDS = 600.0
DEFAULT_WIRE_DRIVER_TIMEOUT_SECONDS = 600.0
MAX_ERROR_ROWS_TO_PRINT = 20
HTTP_DIAGNOSTICS_PATTERN = re.compile(
    r"A2A_HTTP_DIAGNOSTICS accepted_connections=(\d+) completed_unary_operations=(\d+) "
    r"operations_per_connection=([0-9]+(?:\.[0-9]*)?(?:[eE][+-]?[0-9]+)?) "
    r"finite_stream_connections=(\d+) completed_finite_streams=(\d+) "
    r"finite_streams_per_connection=([0-9]+(?:\.[0-9]*)?(?:[eE][+-]?[0-9]+)?) "
    r"connections_reused_after_finite_stream=(\d+)(?=\s|$)"
)
SUBSCRIPTION_DIAGNOSTICS_PREFIX = "A2A_SUBSCRIPTION_SERVER_DIAGNOSTICS"
SUBSCRIPTION_DIAGNOSTIC_PHASES = (
    "server_cancel_task_total",
    "terminal_store_update",
    "terminal_publication_total",
    "subscriber_resume_callback",
    "proto_to_json",
    "frame_construction",
    "http_delivery",
    "client_terminal_observer_callback",
    "client_completion_callback",
)
POSTGRES_DIAGNOSTIC_PHASES = (
    "connection_acquire_wait",
    "task_get",
    "task_upsert",
    "task_history_snapshot",
    "task_history_lock_read",
    "push_config_upsert",
    "push_config_get",
    "push_config_delete",
    "push_config_list_count",
    "push_config_list_select",
    "transaction_begin",
    "transaction_commit",
)
POSTGRES_QUERY_PLAN_TASK_ID = "a2a-query-plan-probe-task"
POSTGRES_QUERY_PLAN_CONFIG_ID = "a2a-query-plan-probe-config"
POSTGRES_QUERY_PLAN_URL = "https://example.invalid/a2a-query-plan"
POSTGRES_COMBINED_PLAN_START = "A2A_COMBINED_PLAN_START"
POSTGRES_COMBINED_PLAN_END = "A2A_COMBINED_PLAN_END"
POSTGRES_PUSH_ORDER_INDEX = "idx_a2a_push_configs_created_sequence"


@dataclass(frozen=True)
class ScalabilitySettings:
    http_connection_limit: int
    http_pending_limit: int
    dispatcher_admission_limit: int
    dispatcher_pending_limit: int
    client_shard_size: int
    suspended_ms: int
    client_coordinators: int | None = None

    def coordinators_for(self, scenario: str, transport: str, concurrency: int) -> int:
        if self.client_coordinators is not None:
            return self.client_coordinators
        finite_http = scenario == SCALABILITY_FINITE_STREAM and transport != "grpc"
        high_concurrency_grpc_read = (scenario == SCALABILITY_GET_TASK and transport == "grpc" and
                                      concurrency >= SCALABILITY_PARALLEL_GRPC_MIN_CONCURRENCY)
        return min(concurrency, 2) if finite_http or high_concurrency_grpc_read else 1

    def sut_environment(self, scenario: str) -> dict[str, str]:
        return {
            "A2A_PERF_RECORD_ADMISSION": "1",
            "A2A_PERF_HTTP_CONNECTION_LIMIT": str(self.http_connection_limit),
            "A2A_PERF_HTTP_PENDING_LIMIT": str(self.http_pending_limit),
            "A2A_PERF_SYNC_HTTP_PENDING_LIMIT": str(self.http_pending_limit),
            "A2A_PERF_DISPATCHER_ADMISSION_LIMIT": str(self.dispatcher_admission_limit),
            "A2A_PERF_DISPATCHER_PENDING_LIMIT": str(self.dispatcher_pending_limit),
            "A2A_PERF_GET_TASK_DELAY_MS": str(self.suspended_ms if scenario == SCALABILITY_SUSPENDED else 0),
        }


@dataclass(frozen=True)
class RunnerConfig:
    profile: str | None
    transports: tuple[str, ...]
    store_backends: tuple[str, ...]
    requests: int
    push_config_fanout: int
    concurrency_levels: tuple[int, ...]
    warmup_seconds: float
    duration_seconds: float
    report_dir: Path
    driver_timeout_seconds: float
    wire_driver_timeout_seconds: float
    repetitions: int
    scenarios: tuple[str, ...] | None
    postgres_pool_sizes: tuple[int, ...]
    server_modes: tuple[str, ...] = ("sync",)
    cpu_placement: str = "auto"
    server_mode: str = "sync"
    client_modes: tuple[str, ...] = ("sync",)
    client_mode: str = "sync"
    stream_hold_ms: int = 0
    scalability: ScalabilitySettings | None = None
    http_pending_limit: int | None = None


def cpu_quota() -> str | None:
    path = Path("/sys/fs/cgroup/cpu.max")
    return path.read_text(encoding="utf-8").strip() if path.exists() else None


def cpu_assignment(config: RunnerConfig, side: str) -> tuple[int, ...]:
    if not hasattr(os, "sched_getaffinity"):
        return ()
    available = sorted(os.sched_getaffinity(0))
    quota = cpu_quota()
    if quota and not quota.startswith("max"):
        budget, period = map(int, quota.split())
        available = available[:max(1, budget // period)]
    if getattr(config, "server_modes", ("sync",)) == ("sync",) or config.cpu_placement == "shared":
        return tuple(sorted(os.sched_getaffinity(0)))
    if len(available) < 2:
        return tuple(available)
    split = (len(available) + 1) // 2
    return tuple(available[split:] if side == "server" else available[:split])


def place_command(command: list[str], config: RunnerConfig, side: str) -> list[str]:
    cpus = cpu_assignment(config, side)
    if cpus and getattr(config, "server_modes", ("sync",)) != ("sync",):
        return ["taskset", "--cpu-list", ",".join(map(str, cpus)), *command]
    return command


def process_resources(pid: int) -> dict[str, float]:
    """Linux process counters; unsupported/vanished processes remain unavailable."""
    try:
        fields = Path(f"/proc/{pid}/stat").read_text().rpartition(")")[2].split()
        status = dict(line.split(":", 1) for line in Path(f"/proc/{pid}/status").read_text().splitlines())
        return {"cpu_seconds": (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK"),
                "peak_threads": float(status["Threads"].strip()),
                "peak_rss_kib": float(status.get("VmHWM", status["VmRSS"]).split()[0])}
    except (OSError, KeyError, ValueError, IndexError):
        return {}


def run_psql_json(dsn: str, sql: str) -> object:
    completed = subprocess.run(
        ["psql", dsn, "--no-psqlrc", "--tuples-only", "--no-align", "--set", "ON_ERROR_STOP=1",
         "--command", f"SELECT json_build_object({sql});"],
        check=True, capture_output=True, text=True,
    )
    output = completed.stdout.strip()
    if not output:
        raise ValueError("PostgreSQL diagnostic query returned no data")
    return json.loads(output)


POSTGRES_COUNTER_SQL = """
'database', (SELECT row_to_json(s) FROM (
  SELECT xact_commit, xact_rollback, blks_read, blks_hit, tup_inserted, tup_updated,
         blk_read_time, blk_write_time
  FROM pg_stat_database WHERE datname = current_database()) s),
'wal', (SELECT row_to_json(s) FROM (
  SELECT wal_records, wal_fpi, wal_bytes::text::numeric, wal_buffers_full,
         wal_write, wal_sync, wal_write_time, wal_sync_time FROM pg_stat_wal) s),
'slru', (SELECT coalesce(json_object_agg(name, row_to_json(s)), '{}'::json) FROM (
  SELECT name, blks_zeroed, blks_hit, blks_read, blks_written, flushes, truncates
  FROM pg_stat_slru WHERE name IN ('MultiXactMember', 'MultiXactOffset')) s)
"""

POSTGRES_ACTIVITY_SQL = """
'activity', (SELECT json_build_object(
  'sessions', count(*) FILTER (WHERE pid <> pg_backend_pid()),
  'active', count(*) FILTER (WHERE pid <> pg_backend_pid() AND state = 'active'),
  'idle_in_transaction', count(*) FILTER (
    WHERE pid <> pg_backend_pid() AND state LIKE 'idle in transaction%'),
  'waiting', count(*) FILTER (WHERE pid <> pg_backend_pid() AND wait_event IS NOT NULL),
  'waits', coalesce(json_object_agg(wait_name, samples) FILTER (WHERE wait_name IS NOT NULL), '{}'::json))
 FROM (
   SELECT pid, state, wait_event,
          CASE WHEN wait_event IS NULL THEN NULL ELSE wait_event_type || ':' || wait_event END AS wait_name,
          count(*) OVER (PARTITION BY wait_event_type, wait_event) AS samples
   FROM pg_stat_activity WHERE datname = current_database()
 ) activity),
'lock_waits', (SELECT coalesce(json_object_agg(lock_name, samples), '{}'::json)
 FROM (
   SELECT locktype || ':' || mode AS lock_name, count(*) AS samples
   FROM pg_locks
   WHERE NOT granted AND (database IS NULL OR database = (SELECT oid FROM pg_database WHERE datname = current_database()))
   GROUP BY locktype, mode
 ) locks)
"""


def subtract_postgres_counters(before: object, after: object) -> dict[str, object]:
    if not isinstance(before, dict) or not isinstance(after, dict):
        raise ValueError("PostgreSQL counter snapshots must be objects")
    delta: dict[str, object] = {}
    for group in ("database", "wal"):
        old_values = before.get(group, {})
        new_values = after.get(group, {})
        if not isinstance(old_values, dict) or not isinstance(new_values, dict):
            raise ValueError(f"PostgreSQL {group} counter snapshot must be an object")
        delta[group] = {
            key: float(value) - float(old_values.get(key, 0))
            for key, value in new_values.items()
        }
    old_slru = before.get("slru", {})
    new_slru = after.get("slru", {})
    if not isinstance(old_slru, dict) or not isinstance(new_slru, dict):
        raise ValueError("PostgreSQL slru counter snapshot must be an object")
    delta["slru"] = {}
    for name, values in new_slru.items():
        old_values = old_slru.get(name, {})
        if not isinstance(values, dict) or not isinstance(old_values, dict):
            raise ValueError("PostgreSQL slru counter row must be an object")
        delta["slru"][name] = {
            key: float(value) - float(old_values.get(key, 0))
            for key, value in values.items() if key != "name"
        }
    return delta


class PostgresDiagnosticsCollector:
    def __init__(self, dsn: str, interval_seconds: float = POSTGRES_SAMPLE_INTERVAL_SECONDS) -> None:
        self._dsn = dsn
        self._interval_seconds = interval_seconds
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None
        self._samples: list[dict[str, object]] = []
        self._error: BaseException | None = None
        self._before: object = {}

    def __enter__(self) -> "PostgresDiagnosticsCollector":
        self._before = run_psql_json(self._dsn, POSTGRES_COUNTER_SQL)
        self._thread = threading.Thread(target=self._sample, name="postgres-diagnostics", daemon=True)
        self._thread.start()
        return self

    def _sample(self) -> None:
        while not self._stop.wait(self._interval_seconds):
            try:
                sample = run_psql_json(self._dsn, POSTGRES_ACTIVITY_SQL)
                if isinstance(sample, dict) and isinstance(sample.get("activity"), dict):
                    activity = dict(sample["activity"])
                    activity["lock_waits"] = sample.get("lock_waits", {})
                    self._samples.append(activity)
            except BaseException as error:  # Preserve failures for the orchestrating thread.
                self._error = error
                return

    def __exit__(self, exception_type: object, exception: object, traceback: object) -> None:
        self._stop.set()
        if self._thread is not None:
            self._thread.join()

    def result(self) -> dict[str, object]:
        if self._error is not None:
            raise ValueError(f"PostgreSQL activity sampling failed: {self._error}") from self._error
        after = run_psql_json(self._dsn, POSTGRES_COUNTER_SQL)
        waits: dict[str, int] = {}
        lock_waits: dict[str, int] = {}
        for sample in self._samples:
            sample_waits = sample.get("waits", {})
            if isinstance(sample_waits, dict):
                for name, count in sample_waits.items():
                    waits[str(name)] = waits.get(str(name), 0) + int(count)
            sample_lock_waits = sample.get("lock_waits", {})
            if isinstance(sample_lock_waits, dict):
                for name, count in sample_lock_waits.items():
                    lock_waits[str(name)] = lock_waits.get(str(name), 0) + int(count)
        return {
            "sample_interval_ms": self._interval_seconds * 1000.0,
            "sample_count": len(self._samples),
            "max_sessions": max((int(row.get("sessions", 0)) for row in self._samples), default=0),
            "max_active_writers": max((int(row.get("active", 0)) for row in self._samples), default=0),
            "max_idle_in_transaction": max(
                (int(row.get("idle_in_transaction", 0)) for row in self._samples), default=0),
            "max_waiting": max((int(row.get("waiting", 0)) for row in self._samples), default=0),
            "wait_event_samples": waits,
            "lock_wait_samples": lock_waits,
            "counter_delta": subtract_postgres_counters(self._before, after),
        }



def driver_path_from_build(build_dir: Path) -> Path:
    candidates = [build_dir / "tests" / DRIVER_NAME, build_dir / DRIVER_NAME]
    for candidate in candidates:
        if candidate.exists():
            return candidate
    return candidates[0]


def executable_path_from_build(build_dir: Path, name: str) -> Path:
    candidates = [build_dir / "tests" / name, build_dir / name]
    for candidate in candidates:
        if candidate.exists():
            return candidate
    return candidates[0]


def subscription_diagnostics_requested() -> bool:
    return os.environ.get("A2A_SUBSCRIPTION_DIAGNOSTICS") == "1"


def performance_build_dir(diagnostics_requested: bool) -> Path:
    build_dir = Path(os.environ.get("A2A_PERF_BUILD_DIR", DEFAULT_BUILD_DIR))
    if diagnostics_requested:
        return build_dir.with_name(f"{build_dir.name}{SUBSCRIPTION_DIAGNOSTICS_BUILD_SUFFIX}")
    return build_dir


def build_matches_subscription_diagnostics_mode(build_dir: Path, diagnostics_requested: bool) -> bool:
    cache_path = build_dir / "CMakeCache.txt"
    if not cache_path.exists():
        return False
    expected_value = "ON" if diagnostics_requested else "OFF"
    expected_entry = f"{SUBSCRIPTION_DIAGNOSTICS_CMAKE_CACHE_PREFIX}{expected_value}"
    return expected_entry in cache_path.read_text(encoding="utf-8")


def ensure_executable(config: RunnerConfig, env_name: str, target_name: str, description: str,
                      refresh: bool = False) -> Path:
    explicit = os.environ.get(env_name)
    if explicit:
        executable = Path(explicit)
        if not executable.exists():
            raise ValueError(f"{env_name} does not exist: {executable}")
        return executable
    diagnostics_requested = subscription_diagnostics_requested()
    build_dir = performance_build_dir(diagnostics_requested)
    executable = executable_path_from_build(build_dir, target_name)
    if not refresh and executable.exists() and build_matches_subscription_diagnostics_mode(build_dir, diagnostics_requested):
        cache = (build_dir / "CMakeCache.txt").read_text(encoding="utf-8")
        if "async" not in getattr(config, "server_modes", ()) or (
            "A2A_ENABLE_ASIO:BOOL=ON" in cache and "CMAKE_BUILD_TYPE:STRING=Release" in cache
        ):
            return executable
    configure = [
        "cmake", "-S", ".", "-B", str(build_dir), "-DCMAKE_BUILD_TYPE=Release",
        "-DA2A_ENABLE_TESTING=ON",
        f"-DA2A_ENABLE_SUBSCRIPTION_DIAGNOSTICS={'ON' if diagnostics_requested else 'OFF'}",
    ]
    if "postgres" in config.store_backends:
        configure.append("-DA2A_ENABLE_POSTGRES_STORE=ON")
    if "async" in getattr(config, "server_modes", ()):
        configure.append("-DA2A_ENABLE_ASIO=ON")
    subprocess.run(configure, check=True)
    subprocess.run(["cmake", "--build", str(build_dir), "--target", target_name, "-j", str(os.cpu_count() or 2)], check=True)
    if not executable.exists():
        raise ValueError(f"{description} was not produced at {executable}")
    return executable


def ensure_driver(config: RunnerConfig) -> Path:
    return ensure_executable(config, "A2A_PERF_DRIVER", DRIVER_NAME, "performance driver")


def ensure_wire_driver(config: RunnerConfig) -> Path:
    return ensure_executable(config, "A2A_PERF_WIRE_DRIVER", WIRE_DRIVER_NAME, "wire performance driver")



def ensure_sut(config: RunnerConfig) -> Path:
    return ensure_executable(config, "A2A_PERF_SUT", SUT_NAME, "performance SUT")

def wait_for_port(host: str, port: int, process: subprocess.Popen[str], log_path: Path) -> None:
    deadline = time.monotonic() + SUT_READY_TIMEOUT_SECONDS
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise ValueError(f"performance_sut exited before port {port} became ready; logs:\n{read_tail(log_path)}")
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
            probe.settimeout(0.5)
            if probe.connect_ex((host, port)) == 0:
                return
        time.sleep(0.1)
    raise ValueError(f"timed out waiting for performance_sut port {port}; logs:\n{read_tail(log_path)}")


def find_available_sut_port(host: str = "127.0.0.1") -> int:
    # Do not ask the kernel for an ephemeral port here: after the probes close,
    # that port can immediately be reused before performance_sut binds its listeners.
    # Randomizing the first pair also prevents parallel runners from all probing
    # the same free pair before any performance_sut process has had a chance to bind it.
    start_pair = secrets.randbelow(SUT_PORT_PAIR_COUNT)
    for offset in range(SUT_PORT_PAIR_COUNT):
        pair = (start_pair + offset) % SUT_PORT_PAIR_COUNT
        port = SUT_PORT_RANGE_START + (pair * SUT_PORT_PAIR_STEP)
        with (socket.socket(socket.AF_INET, socket.SOCK_STREAM) as http_probe,
              socket.socket(socket.AF_INET, socket.SOCK_STREAM) as grpc_probe):
            try:
                http_probe.bind((host, port))
                grpc_probe.bind((host, port + 1))
            except OSError:
                continue
        return port
    raise ValueError("could not find adjacent free ports for performance_sut")

def read_tail(path: Path) -> str:
    if not path.exists():
        return "<no log file>"
    lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    return "\n".join(lines[-80:])


def read_http_diagnostics(path: Path) -> dict[str, int | float]:
    if not path.exists():
        return {}
    matches = HTTP_DIAGNOSTICS_PATTERN.findall(path.read_text(encoding="utf-8", errors="replace"))
    if not matches:
        return {}
    accepted, completed, reuse, finite_connections, completed_streams, streams_per_connection, reused_after_stream = (
        matches[-1]
    )
    return {
        "http_coordinate_accepted_connections": int(accepted),
        "http_coordinate_completed_unary_operations": int(completed),
        "http_coordinate_operations_per_connection": float(reuse),
        "http_finite_stream_connections": int(finite_connections),
        "http_completed_finite_streams": int(completed_streams),
        "http_finite_streams_per_connection": float(streams_per_connection),
        "http_connections_reused_after_finite_stream": int(reused_after_stream),
    }


def read_subscription_diagnostics(path: Path) -> dict[str, dict[str, int]]:
    if not path.exists():
        return {}
    lines = [line for line in path.read_text(encoding="utf-8", errors="replace").splitlines()
             if line.startswith(SUBSCRIPTION_DIAGNOSTICS_PREFIX)]
    if not lines:
        return {}
    fields = dict(field.split("=", 1) for field in lines[-1].split()[1:])
    return {
        phase: {
            "count": int(fields[f"{phase}_count"]),
            "total_ns": int(fields[f"{phase}_total_ns"]),
            "max_ns": int(fields[f"{phase}_max_ns"]),
        }
        for phase in SUBSCRIPTION_DIAGNOSTIC_PHASES
    }


def postgres_schema_name(transport: str, concurrency: int, port: int) -> str:
    safe_transport = "".join(ch if ch.isalnum() else "_" for ch in transport.lower())
    return f"a2a_perf_{safe_transport}_{concurrency}_{port}"


class SutProcess:
    def __init__(self, config: RunnerConfig, store_backend: str, port: int, transport: str,
                 concurrency: int, postgres_pool_size: int,
                 env_overrides: dict[str, str] | None = None) -> None:
        self.env_overrides = env_overrides or {}
        self.host = "127.0.0.1"
        self.port = port
        self.grpc_port = port + 1
        self.log_path = config.report_dir / f"performance_sut_{store_backend}_{port}.log"
        self.process: subprocess.Popen[str] | None = None
        self.sut = ensure_sut(config)
        self.store_backend = store_backend
        self.transport = transport
        self.concurrency = concurrency
        self.postgres_pool_size = postgres_pool_size
        self.server_mode = getattr(config, "server_mode", "sync")
        self.config = config
        self.executor_mode = "synchronous"

    def __enter__(self) -> "SutProcess":
        self.log_path.parent.mkdir(parents=True, exist_ok=True)
        env = os.environ.copy()
        env["A2A_TCK_STORE_BACKEND"] = self.store_backend
        env["A2A_PERF_SERVER_MODE"] = self.server_mode
        if (pending_limit := getattr(self.config, "http_pending_limit", None)) is not None:
            env["A2A_PERF_HTTP_PENDING_LIMIT"] = str(pending_limit)
        env.update(self.env_overrides)
        if self.store_backend == "postgres":
            if "A2A_TCK_POSTGRES_DSN" not in env and "A2A_TEST_POSTGRES_DSN" in env:
                env["A2A_TCK_POSTGRES_DSN"] = env["A2A_TEST_POSTGRES_DSN"]
            env["A2A_TCK_POSTGRES_SCHEMA"] = postgres_schema_name(self.transport, self.concurrency, self.port)
            env["A2A_TCK_POSTGRES_POOL_SIZE"] = str(self.postgres_pool_size)
        log_file = self.log_path.open("w", encoding="utf-8")
        creation_flags = subprocess.CREATE_NEW_PROCESS_GROUP if sys.platform == "win32" else 0
        self.process = subprocess.Popen(
            place_command([str(self.sut), f"{self.host}:{self.port}"], self.config, "server"),
            cwd=Path(__file__).resolve().parents[1],
            env=env,
            stdout=log_file,
            stderr=subprocess.STDOUT,
            text=True,
            creationflags=creation_flags,
        )
        log_file.close()
        try:
            wait_for_port(self.host, self.port, self.process, self.log_path)
            wait_for_port(self.host, self.grpc_port, self.process, self.log_path)
            if "async" in getattr(self.config, "server_modes", ()):
                marker = re.search(r"A2A_PERFORMANCE_MODE server=(sync|async) executor=(\w+)",
                                   self.log_path.read_text(encoding="utf-8"))
                if marker is None or marker[1] != self.server_mode:
                    raise ValueError("performance SUT did not confirm the requested execution mode")
                self.executor_mode = marker[2]
        except BaseException:
            self.__exit__(*sys.exc_info())
            raise
        return self

    def __exit__(self, exc_type: object, exc: object, tb: object) -> None:
        if self.process is None:
            return
        if self.process.poll() is None:
            if sys.platform == "win32":
                os.kill(self.process.pid, signal.CTRL_BREAK_EVENT)
            else:
                self.process.terminate()
            try:
                self.process.wait(timeout=SUT_GRACEFUL_SHUTDOWN_TIMEOUT_SECONDS)
            except subprocess.TimeoutExpired as timeout_error:
                self.process.kill()
                self.process.wait(timeout=SUT_FORCE_KILL_TIMEOUT_SECONDS)
                coordinate = f"{self.transport}/{self.store_backend}/c{self.concurrency}"
                raise ValueError(
                    f"performance_sut failed to terminate gracefully for {coordinate}; logs:\n{read_tail(self.log_path)}"
                ) from timeout_error
        elif exc_type is None:
            self.check_running("between scenarios")

    def check_running(self, scenario: str) -> None:
        if self.process is None:
            raise ValueError("performance_sut was not started")
        return_code = self.process.poll()
        if return_code is None:
            return
        coordinate = f"{self.transport}/{self.store_backend}/c{self.concurrency}"
        termination = f"exit code {return_code}"
        if return_code < 0:
            signal_number = -return_code
            try:
                signal_name = signal.Signals(signal_number).name
            except ValueError:
                signal_name = "unknown"
            termination = f"signal {signal_number} ({signal_name}); exit code {return_code}"
        raise ValueError(
            f"performance_sut exited unexpectedly for {coordinate} while running scenario={scenario}; "
            f"{termination}; logs:\n{read_tail(self.log_path)}"
        )


def run_command_json(command: list[str], timeout_seconds: float, error_context: str,
                     log_path: Path | None = None,
                     env: dict[str, str] | None = None,
                     health_check: Callable[[], None] | None = None,
                     server_pid: int | None = None,
                     resources: dict[str, object] | None = None) -> list[dict[str, object]]:
    child_cpu_before = resource.getrusage(resource.RUSAGE_CHILDREN) if resources is not None and resource is not None else None
    process = subprocess.Popen(
        command,
        cwd=Path(__file__).resolve().parents[1],
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        env=env,
    )
    deadline = time.monotonic() + timeout_seconds
    resource_started = time.monotonic()
    initial: dict[str, dict[str, float]] = {}
    def sample_resources() -> None:
        if resources is None:
            return
        for side, pid in (("client", process.pid), ("server", server_pid)):
            if pid is None:
                continue
            sample = process_resources(pid)
            first = initial.setdefault(side, sample) if sample else {}
            for metric, value in sample.items():
                key = f"{side}_{metric}"
                if metric == "cpu_seconds":
                    resources[key] = max(0.0, value - first[metric])
                else:
                    resources[key] = max(float(resources.get(key, 0)), value)
    def finish_resources(measure_child_cpu: bool) -> None:
        if resources is None:
            return
        sample_resources()
        resources["resource_window_seconds"] = time.monotonic() - resource_started
        if measure_child_cpu and resource is not None and child_cpu_before is not None:
            usage = resource.getrusage(resource.RUSAGE_CHILDREN)
            resources["client_cpu_seconds"] = (usage.ru_utime + usage.ru_stime -
                                                child_cpu_before.ru_utime - child_cpu_before.ru_stime)

    sample_resources()
    try:
        while True:
            sample_resources()
            if health_check is not None:
                health_check()
            remaining_seconds = deadline - time.monotonic()
            if remaining_seconds <= 0:
                raise subprocess.TimeoutExpired(command, timeout_seconds)
            try:
                stdout, stderr = process.communicate(
                    timeout=min(remaining_seconds, SUT_HEALTH_CHECK_INTERVAL_SECONDS)
                )
                break
            except subprocess.TimeoutExpired:
                continue
        if health_check is not None:
            health_check()
        sample_resources()
    except BaseException as exc:
        process.terminate()
        try:
            stdout, stderr = process.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
            stdout, stderr = process.communicate()
        timed_out = isinstance(exc, subprocess.TimeoutExpired)
        finish_resources(measure_child_cpu=timed_out)
        if not timed_out:
            raise
        message = f"{error_context} timed out after {timeout_seconds:.0f}s"
        if stderr.strip():
            message += f"; stderr: {stderr.strip()}"
        if log_path is not None:
            message += f"; performance_sut logs:\n{read_tail(log_path)}"
        raise ValueError(message) from exc
    finish_resources(measure_child_cpu=True)
    if process.returncode != 0:
        raise ValueError(f"{error_context} failed (exit {process.returncode}): {stderr.strip()}")
    payload = json.loads(stdout)
    if not isinstance(payload, list):
        raise ValueError(f"{error_context} returned malformed output")
    return payload


def run_driver(config: RunnerConfig, transport: str, store_backend: str, concurrency: int,
               postgres_pool_size: int, scenarios: tuple[str, ...] | None = None,
               schema: str | None = None) -> list[dict[str, object]]:
    driver = ensure_driver(config)
    command = [
        str(driver),
        "--transport", transport,
        "--store-backend", store_backend,
        "--requests", str(config.requests),
        "--concurrency", str(concurrency),
        "--push-config-fanout", str(config.push_config_fanout),
        "--warmup-seconds", str(config.warmup_seconds),
        "--duration-seconds", str(config.duration_seconds),
    ]
    if scenarios is not None:
        command.extend(["--scenarios", ",".join(scenarios)])
    env = os.environ.copy()
    env["A2A_PERF_POSTGRES_POOL_SIZE"] = str(postgres_pool_size)
    if schema is not None:
        env["A2A_PERF_POSTGRES_SCHEMA"] = schema
    resources = {} if config.profile == POSTGRES_WRITE_PROFILE else None
    payload = run_command_json(command, config.driver_timeout_seconds,
                               f"performance driver for {transport}/{store_backend}/c{concurrency}",
                               env=env, resources=resources)
    driver_resources = {
        f"driver_{name.removeprefix('client_')}": value
        for name, value in (resources or {}).items()
    }
    for result in payload:
        result["postgres_pool_size"] = postgres_pool_size if store_backend == "postgres" else None
        result.update(driver_resources)
    return payload



def wire_command(config: RunnerConfig, wire_driver: Path, transport: str, store_backend: str,
                 concurrency: int, sut: SutProcess, scenario: str) -> list[str]:
    command = [
        str(wire_driver), "--transport", transport, "--store-backend", store_backend,
        "--host", sut.host, "--port", str(sut.port), "--requests", str(config.requests),
        "--concurrency", str(concurrency), "--warmup-seconds", str(config.warmup_seconds),
        "--duration-seconds", str(config.duration_seconds),
        "--client-mode", "scalability" if getattr(config, "scalability", None) else getattr(config, "client_mode", "sync"),
        "--stream-hold-ms", str(getattr(config, "stream_hold_ms", 0)), "--scenarios", scenario,
    ]
    if getattr(config, "scalability", None):
        command.extend(("--client-shard-size", str(config.scalability.client_shard_size),
                        "--client-coordinators", str(config.scalability.coordinators_for(scenario, transport, concurrency))))
    return command


def run_wire_scenarios(config: RunnerConfig, wire_driver: Path, transport: str, store_backend: str,
                       concurrency: int, postgres_pool_size: int, port: int,
                       scenarios: tuple[str, ...]) -> list[dict[str, object]]:
    with SutProcess(config, store_backend, port, transport, concurrency, postgres_pool_size) as sut:
        payload = []
        for scenario in scenarios:
            resources: dict[str, object] = {}
            command = wire_command(config, wire_driver, transport, store_backend, concurrency, sut, scenario)
            scenario_payload = run_command_json(
                place_command(command, config, "client"), config.wire_driver_timeout_seconds,
                f"wire performance driver for {transport}/{store_backend}/c{concurrency} scenario={scenario}",
                sut.log_path, health_check=lambda scenario=scenario: sut.check_running(scenario),
                server_pid=getattr(getattr(sut, "process", None), "pid", None),
                resources=resources,
            )
            if len(scenario_payload) != 1:
                raise ValueError(
                    f"wire performance driver for scenario={scenario} must return exactly one result; "
                    f"received {len(scenario_payload)}"
                )
            if any(result.get("scenario") != scenario for result in scenario_payload):
                raise ValueError("wire performance driver returned an unrequested scenario")
            for result in scenario_payload:
                if "async" in getattr(config, "server_modes", ()) and any(
                    result.get(key) != expected for key, expected in (
                        ("transport", transport), ("store_backend", store_backend),
                        ("concurrency", concurrency), ("configured_requests", config.requests),
                        ("configured_duration_seconds", config.duration_seconds))
                ):
                    raise ValueError("wire performance driver returned mismatched comparison coordinates")
                result.update(resources)
                client_mode = getattr(config, "client_mode", "sync")
                if client_mode == "async" and result.get("client_execution_mode") != client_mode:
                    raise ValueError("wire driver did not confirm the requested client mode")
                result.update(client_execution_mode=OBSERVER_CLIENT_MODE if scenario in WIRE_OBSERVER_SCENARIOS else client_mode,
                              server_execution_mode=getattr(config, "server_mode", "sync"),
                              executor_mode=getattr(sut, "executor_mode", "synchronous"))
            payload.extend(scenario_payload)
    diagnostics = read_http_diagnostics(sut.log_path) if transport in {"http_json", "jsonrpc"} else {}
    server_subscription_diagnostics = read_subscription_diagnostics(sut.log_path)
    if os.environ.get("A2A_SUBSCRIPTION_DIAGNOSTICS") == "1" and not server_subscription_diagnostics:
        raise ValueError("subscription diagnostics were requested but the SUT did not report server diagnostics")
    if transport in {"http_json", "jsonrpc"} and not diagnostics and getattr(config, "server_mode", "sync") == "sync":
        raise ValueError(
            f"wire performance driver for {transport}/{store_backend}/c{concurrency} "
            "did not emit HTTP reuse diagnostics"
        )
    for result in payload:
        if result.get("driver_type") != "wire_tck_sut" or result.get("transport_path") != WIRE_TRANSPORT_PATHS[transport]:
            raise ValueError("wire performance driver returned misleading metadata")
        if result.get("scenario") not in scenarios:
            raise ValueError("wire performance driver returned an unrequested scenario")
        result["postgres_pool_size"] = postgres_pool_size if store_backend == "postgres" else None
        if os.environ.get("A2A_SUBSCRIPTION_DIAGNOSTICS") == "1" and "client_subscription_diagnostics" not in result:
            raise ValueError("subscription diagnostics were requested but the wire driver did not report client diagnostics")
        if diagnostics:
            result.update(diagnostics)
        if server_subscription_diagnostics:
            result["server_subscription_diagnostics"] = server_subscription_diagnostics
    return payload


def run_wire_driver(config: RunnerConfig, transport: str, store_backend: str, concurrency: int,
                    postgres_pool_size: int, port: int) -> list[dict[str, object]]:
    if transport not in WIRE_TRANSPORT_PATHS:
        raise ValueError(f"unsupported wire transport: {transport}")
    wire_scenarios = wire_scenarios_for_transport(transport, config.scenarios)
    if getattr(config, "server_mode", "sync") == "async":
        wire_scenarios = tuple(scenario for scenario in wire_scenarios if scenario in ASYNC_SCENARIOS)
        if store_backend != "inmemory":
            return []
    if not wire_scenarios:
        return []
    wire_driver = ensure_wire_driver(config)
    results = []
    if (not subscription_diagnostics_requested() and "async" not in getattr(config, "server_modes", ())
            and getattr(config, "client_modes", ("sync",)) == ("sync",)):
        if store_backend == "inmemory" and TASK_CREATION_SCENARIO in wire_scenarios:
            results.extend(run_wire_scenarios(
                config, wire_driver, transport, store_backend, concurrency,
                postgres_pool_size, port, (TASK_CREATION_SCENARIO,),
            ))
            wire_scenarios = tuple(scenario for scenario in wire_scenarios if scenario != TASK_CREATION_SCENARIO)
            if not wire_scenarios:
                return results
            port = find_available_sut_port()
        results.extend(run_wire_scenarios(
            config, wire_driver, transport, store_backend, concurrency, postgres_pool_size, port, wire_scenarios,
        ))
        return results

    for index, scenario in enumerate(wire_scenarios):
        client_modes = wire_client_modes(config, scenario, store_backend)
        if getattr(config, "server_mode", "sync") == "async":
            client_modes = tuple(reversed(client_modes))
        for client_mode in client_modes:
            scenario_port = port if index == 0 else find_available_sut_port()
            results.extend(run_wire_scenarios(
                config if client_mode == "sync" else replace(config, client_mode=client_mode), wire_driver, transport, store_backend, concurrency,
                postgres_pool_size, scenario_port, (scenario,),
            ))
    return results


def wire_client_modes(config: RunnerConfig, scenario: str, store_backend: str) -> tuple[str, ...]:
    # Streaming has one observer API. Keep PostgreSQL's existing sync coverage.
    if store_backend != "inmemory" or scenario not in ASYNC_CLIENT_SCENARIOS:
        return ("sync",)
    return config.client_modes


def expected_wire_rows(config: RunnerConfig, server_mode: str) -> int:
    if server_mode not in config.server_modes:
        return 0
    return sum(
        len(wire_client_modes(config, scenario, store)) * (len(config.postgres_pool_sizes) if store == "postgres" else 1)
        for transport in config.transports for store in config.store_backends
        for scenario in wire_scenarios_for_transport(transport, config.scenarios)
        if server_mode == "sync" or (store == "inmemory" and scenario in ASYNC_SCENARIOS)
    ) * len(config.concurrency_levels) * config.repetitions


def wire_scenarios_for_transport(transport: str, scenarios: tuple[str, ...] | None = None) -> tuple[str, ...]:
    selected = WIRE_SCENARIOS if scenarios is None else tuple(
        scenario for scenario in scenarios if scenario in WIRE_SCENARIOS
    )
    if transport == "grpc":
        return tuple(scenario for scenario in selected if scenario not in SHARED_CLIENT_WIRE_SCENARIOS)
    return selected


def in_process_scenarios(scenarios: tuple[str, ...] | None = None) -> tuple[str, ...]:
    if scenarios is None:
        return IN_PROCESS_SCENARIOS
    return tuple(scenario for scenario in scenarios if scenario in IN_PROCESS_SCENARIOS)


def validate_runnable_plan(config: RunnerConfig) -> None:
    if config.profile in POSTGRES_PROFILES:
        return
    if getattr(config, "server_modes", ()) == ("async",) and (
        "inmemory" not in config.store_backends or not any(
            set(wire_scenarios_for_transport(transport, config.scenarios)) & set(ASYNC_SCENARIOS)
            for transport in config.transports)
    ):
        raise ValueError("selected transport/store/scenario combination has no async wire scenario")
    has_in_process = bool(in_process_scenarios(config.scenarios))
    has_wire = any(wire_scenarios_for_transport(transport, config.scenarios) for transport in config.transports)
    if not has_in_process and not has_wire:
        raise ValueError(
            "selected transport/scenario combination has no runnable scenario"
        )


def split_csv(value: str, allowed: Iterable[str] | None = None) -> tuple[str, ...]:
    items = tuple(item.strip() for item in value.split(",") if item.strip())
    if not items:
        raise ValueError("selection must not be empty")
    if "all" in items:
        if allowed is None:
            raise ValueError("all is not valid for this selection")
        return tuple(allowed)
    if allowed is not None:
        invalid = sorted(set(items) - set(allowed))
        if invalid:
            raise ValueError(f"unsupported selection: {', '.join(invalid)}")
    return items


def parse_positive_int_csv(value: str, selection_name: str) -> tuple[int, ...]:
    levels = tuple(int(item.strip()) for item in value.split(",") if item.strip())
    if not levels or any(level <= 0 for level in levels):
        raise ValueError(f"{selection_name} must be positive integers")
    if len(levels) != len(set(levels)):
        raise ValueError(f"{selection_name} must not contain duplicates")
    return levels


def env_or_default(name: str, default: str) -> str:
    return os.environ.get(name, default)


def add_scalability_options(parser: argparse.ArgumentParser) -> None:
    group = parser.add_argument_group("scalability profile")
    group.add_argument("--http-connection-limit", type=int)
    group.add_argument("--http-pending-limit", type=int)
    group.add_argument("--dispatcher-admission-limit", type=int)
    group.add_argument("--dispatcher-pending-limit", type=int)
    group.add_argument("--client-shard-size", type=int, default=SCALABILITY_DEFAULT_SHARD_SIZE)
    group.add_argument("--client-coordinators", type=int)
    group.add_argument("--suspended-ms", type=int, default=SCALABILITY_DEFAULT_SUSPENDED_MS)


def parse_scalability_config(args: argparse.Namespace) -> RunnerConfig:
    levels = (SCALABILITY_CONCURRENCY if args.concurrency is None else
              parse_positive_int_csv(args.concurrency, "concurrency levels"))
    if max(levels) > SCALABILITY_MAX_LIMIT:
        raise ValueError(f"scalability concurrency levels must be at most {SCALABILITY_MAX_LIMIT}")
    capacity = min(2 * max(levels), SCALABILITY_MAX_LIMIT)
    pending_capacity = min(SCALABILITY_PENDING_SLOTS_PER_LANE * max(levels), SCALABILITY_MAX_LIMIT)
    limits = tuple(value if value is not None else int(os.environ.get(env_name, default))
                   for value, env_name, default in (
                       (args.http_connection_limit, "A2A_PERF_HTTP_CONNECTION_LIMIT", capacity),
                       (args.http_pending_limit, "A2A_PERF_HTTP_PENDING_LIMIT", capacity),
                       (args.dispatcher_admission_limit, "A2A_PERF_DISPATCHER_ADMISSION_LIMIT", capacity),
                       (args.dispatcher_pending_limit, "A2A_PERF_DISPATCHER_PENDING_LIMIT", pending_capacity)))
    if not all(0 < limit <= SCALABILITY_MAX_LIMIT for limit in limits):
        raise ValueError(f"scalability limits must be in [1, {SCALABILITY_MAX_LIMIT}]")
    if not 1 <= args.client_shard_size <= 512 or not 1 <= args.suspended_ms <= 1000:
        raise ValueError("scalability requires a client shard size of 1–512 and a suspension of 1–1000 ms")
    if args.client_coordinators is not None and not 1 <= args.client_coordinators <= min(8, min(levels)):
        raise ValueError("scalability client coordinators must be between 1 and 8 and at most the smallest concurrency")
    duration = SCALABILITY_DEFAULT_DURATION if args.duration_seconds is None else args.duration_seconds
    hold = SCALABILITY_DEFAULT_HOLD_MS if args.stream_hold_ms is None else args.stream_hold_ms
    if not 0 < duration <= 3600 or not 0 <= args.warmup_seconds <= 3600 or not 0 < hold <= 600_000:
        raise ValueError("scalability requires a positive duration and hold time within configured bounds")
    requests = 0 if args.requests is None else args.requests
    if requests != 0 and not max(levels) <= requests <= 2_147_483_647:
        raise ValueError("scalability requests must be zero (duration-only) or at least the largest concurrency")
    if (args.repetitions is not None and args.repetitions <= 0) or not args.wire_driver_timeout_seconds > 0:
        raise ValueError("scalability repetitions and driver timeout must be positive")
    if args.server_modes is not None and split_csv(args.server_modes, SERVER_MODES) != SERVER_MODES:
        raise ValueError("scalability compares --server-modes sync,async")
    if args.client_modes is not None and split_csv(args.client_modes, SERVER_MODES) != ("async",):
        raise ValueError("scalability uses --client-modes async for both servers")
    if args.store_backends is not None and split_csv(args.store_backends, STORE_BACKENDS) != ("inmemory",):
        raise ValueError("scalability uses the in-memory store")
    if subscription_diagnostics_requested():
        raise ValueError("scalability requires subscription diagnostics disabled")
    return RunnerConfig(
        profile=SCALABILITY_PROFILE, transports=split_csv(args.transports, TRANSPORTS),
        store_backends=("inmemory",), requests=requests, push_config_fanout=DEFAULT_PUSH_CONFIG_FANOUT,
        concurrency_levels=levels, warmup_seconds=args.warmup_seconds, duration_seconds=duration,
        report_dir=Path(args.report_dir), driver_timeout_seconds=args.driver_timeout_seconds,
        wire_driver_timeout_seconds=args.wire_driver_timeout_seconds, repetitions=args.repetitions or 1,
        scenarios=SCALABILITY_SCENARIOS if args.scenarios is None else split_csv(args.scenarios, SCALABILITY_SCENARIOS),
        postgres_pool_sizes=(), server_modes=SERVER_MODES, client_modes=("async",), client_mode="async",
        stream_hold_ms=hold, cpu_placement=args.cpu_placement,
        scalability=ScalabilitySettings(*limits, client_shard_size=args.client_shard_size,
                                        suspended_ms=args.suspended_ms, client_coordinators=args.client_coordinators),
    )


def parse_args(argv: list[str]) -> RunnerConfig:
    parser = argparse.ArgumentParser(description="Run report-only A2A performance scenarios.")
    parser.add_argument("--profile", choices=(*POSTGRES_PROFILES, SCALABILITY_PROFILE, CI_PROFILE))
    parser.add_argument("--server-modes", default=os.environ.get("A2A_PERF_SERVER_MODES"))
    parser.add_argument("--client-modes", default=os.environ.get("A2A_PERF_CLIENT_MODES"))
    parser.add_argument("--stream-hold-ms", type=int, default=os.environ.get("A2A_PERF_STREAM_HOLD_MS"))
    parser.add_argument("--repetitions", type=int, default=os.environ.get("A2A_PERF_REPETITIONS"))
    parser.add_argument("--cpu-placement", choices=("auto", "shared"), default="auto")
    parser.add_argument("--transports", default=env_or_default("A2A_PERF_TRANSPORTS", ",".join(TRANSPORTS)))
    parser.add_argument("--store-backends", default=os.environ.get("A2A_PERF_STORE_BACKENDS"))
    parser.add_argument("--requests", type=int, default=os.environ.get("A2A_PERF_REQUESTS"))
    parser.add_argument("--concurrency", default=os.environ.get("A2A_PERF_CONCURRENCY"))
    parser.add_argument("--push-config-fanout", type=int,
                        default=int(env_or_default("A2A_PERF_PUSH_CONFIG_FANOUT", str(DEFAULT_PUSH_CONFIG_FANOUT))))
    parser.add_argument("--scenarios", default=os.environ.get("A2A_PERF_SCENARIOS"))
    parser.add_argument("--warmup-seconds", type=float, default=float(env_or_default("A2A_PERF_WARMUP_SECONDS", str(DEFAULT_WARMUP_SECONDS))))
    parser.add_argument("--duration-seconds", type=float, default=os.environ.get("A2A_PERF_DURATION_SECONDS"))
    parser.add_argument("--report-dir", default=env_or_default("A2A_PERF_REPORT_DIR", DEFAULT_REPORT_DIR))
    parser.add_argument("--postgres-pool-sizes", default=os.environ.get("A2A_PERF_POSTGRES_POOL_SIZES"))
    parser.add_argument("--driver-timeout-seconds", type=float, default=float(env_or_default("A2A_PERF_DRIVER_TIMEOUT_SECONDS", str(DEFAULT_DRIVER_TIMEOUT_SECONDS))))
    parser.add_argument("--wire-driver-timeout-seconds", type=float, default=float(env_or_default("A2A_PERF_WIRE_DRIVER_TIMEOUT_SECONDS", str(DEFAULT_WIRE_DRIVER_TIMEOUT_SECONDS))))
    add_scalability_options(parser)
    args = parser.parse_args(argv)
    if args.profile == SCALABILITY_PROFILE:
        return parse_scalability_config(args)
    args.requests = DEFAULT_REQUESTS if args.requests is None else args.requests
    args.duration_seconds = DEFAULT_DURATION_SECONDS if args.duration_seconds is None else args.duration_seconds
    args.stream_hold_ms = 0 if args.stream_hold_ms is None else args.stream_hold_ms
    if args.requests <= 0:
        raise ValueError("requests must be positive")
    if args.stream_hold_ms < 0:
        raise ValueError("stream hold must be non-negative")
    if args.push_config_fanout <= 0:
        raise ValueError("push-config fanout must be positive")
    if args.warmup_seconds < 0 or args.duration_seconds < 0:
        raise ValueError("durations must be non-negative")
    if args.driver_timeout_seconds <= 0 or args.wire_driver_timeout_seconds <= 0:
        raise ValueError("driver timeouts must be positive")
    profile = args.profile
    is_postgres_profile = profile in POSTGRES_PROFILES
    server_modes = split_csv("sync" if args.server_modes is None else args.server_modes, SERVER_MODES)
    client_modes = split_csv("sync" if args.client_modes is None else args.client_modes, SERVER_MODES)
    if client_modes not in (("sync",), ("sync", "async")):
        raise ValueError("client modes must be sync or sync,async")
    if "async" in client_modes and (server_modes != ("sync", "async") or is_postgres_profile or subscription_diagnostics_requested()):
        raise ValueError("client comparisons require --server-modes sync,async in the normal suite")
    if len(set(server_modes)) != len(server_modes):
        raise ValueError("server modes must not contain duplicates")
    if args.repetitions is not None and args.repetitions <= 0:
        raise ValueError("repetitions must be positive")
    if "async" in server_modes and (is_postgres_profile or subscription_diagnostics_requested()):
        raise ValueError("async comparisons require the normal suite with subscription diagnostics disabled")
    if args.postgres_pool_sizes is not None:
        postgres_pool_sizes = parse_positive_int_csv(args.postgres_pool_sizes, "PostgreSQL pool sizes")
    elif profile == POSTGRES_TAIL_PROFILE:
        postgres_pool_sizes = POSTGRES_TAIL_POOL_SIZES
    elif profile == POSTGRES_TAIL_C1_PROFILE:
        postgres_pool_sizes = POSTGRES_TAIL_C1_POOL_SIZES
    elif profile == POSTGRES_WRITE_PROFILE:
        postgres_pool_sizes = POSTGRES_WRITE_POOL_SIZES
    else:
        postgres_pool_sizes = (DEFAULT_POSTGRES_POOL_SIZE,)
    if profile == POSTGRES_TAIL_PROFILE:
        default_concurrency = POSTGRES_TAIL_CONCURRENCY
        scenarios = POSTGRES_TAIL_SCENARIOS
    elif profile == POSTGRES_TAIL_C1_PROFILE:
        default_concurrency = POSTGRES_TAIL_C1_CONCURRENCY
        scenarios = POSTGRES_TAIL_C1_SCENARIOS
    elif profile == POSTGRES_WRITE_PROFILE:
        default_concurrency = POSTGRES_WRITE_CONCURRENCY
        scenarios = POSTGRES_WRITE_SCENARIOS
    else:
        default_concurrency = DEFAULT_CONCURRENCY
        scenarios = None if args.scenarios is None else split_csv(args.scenarios, SCENARIOS)
    concurrency_levels = (default_concurrency if args.concurrency is None
                          else parse_positive_int_csv(args.concurrency, "concurrency levels"))
    return RunnerConfig(
        profile=profile,
        transports=("grpc",) if is_postgres_profile else split_csv(args.transports, TRANSPORTS),
        store_backends=("postgres",) if is_postgres_profile else split_csv(
            ",".join(STORE_BACKENDS) if args.store_backends is None else args.store_backends, STORE_BACKENDS),
        requests=DEFAULT_REQUESTS if is_postgres_profile else args.requests,
        push_config_fanout=args.push_config_fanout,
        concurrency_levels=concurrency_levels,
        warmup_seconds=DEFAULT_WARMUP_SECONDS if is_postgres_profile else args.warmup_seconds,
        duration_seconds=DEFAULT_DURATION_SECONDS if is_postgres_profile else args.duration_seconds,
        report_dir=Path(args.report_dir),
        driver_timeout_seconds=args.driver_timeout_seconds,
        wire_driver_timeout_seconds=args.wire_driver_timeout_seconds,
        repetitions=(POSTGRES_WRITE_REPETITIONS if profile == POSTGRES_WRITE_PROFILE
                     else POSTGRES_TAIL_REPETITIONS if profile in POSTGRES_TAIL_PROFILES
                     else args.repetitions or 1),
        scenarios=scenarios,
        postgres_pool_sizes=postgres_pool_sizes,
        server_modes=server_modes,
        client_modes=client_modes,
        stream_hold_ms=args.stream_hold_ms,
        cpu_placement=args.cpu_placement,
    )


def commit_sha() -> str:
    try:
        return subprocess.check_output(["git", "rev-parse", "HEAD"], text=True).strip()
    except (OSError, subprocess.CalledProcessError):
        return "unknown"


def worktree_dirty() -> bool | None:
    try:
        return bool(subprocess.check_output(["git", "status", "--porcelain", "--untracked-files=no"], text=True).strip())
    except (OSError, subprocess.CalledProcessError):
        return None


def host_metadata() -> dict[str, str]:
    return {"os": platform.platform(), "cpu": platform.processor() or platform.machine(), "python": platform.python_version()}


def write_reports(results: list[dict[str, object]], config: RunnerConfig,
                  aggregates: list[dict[str, object]] | None = None,
                  query_plans: str | None = None, *, workload_errors: list[str] | None = None) -> None:
    config.report_dir.mkdir(parents=True, exist_ok=True)
    cache_path = performance_build_dir(subscription_diagnostics_requested()) / "CMakeCache.txt"
    cache = cache_path.read_text(encoding="utf-8") if cache_path.exists() else ""
    build_type = re.search(r"^CMAKE_BUILD_TYPE:STRING=(.*)$", cache, re.MULTILINE)
    metadata = {
        "sdk_commit_sha": commit_sha(),
        "worktree_dirty": worktree_dirty(),
        "host": host_metadata(),
        "push_config_fanout": config.push_config_fanout,
        "server_modes": config.server_modes,
        "client_modes": config.client_modes,
        "stream_hold_ms": config.stream_hold_ms,
        "repetitions": config.repetitions,
        "build_type": ("external binaries (unverified)" if any(os.environ.get(name) for name in
                       ("A2A_PERF_DRIVER", "A2A_PERF_WIRE_DRIVER", "A2A_PERF_SUT"))
                       else build_type[1] if build_type else "unknown"),
        "cpu_quota": cpu_quota(),
        "server_cpus": cpu_assignment(config, "server"),
        "client_cpus": cpu_assignment(config, "client"),
        "memory_limit": (Path("/sys/fs/cgroup/memory.max").read_text().strip()
                         if Path("/sys/fs/cgroup/memory.max").exists() else None),
        "resource_scope": "whole driver invocation including setup/warmup; Linux thread/RSS peaks sampled at 100ms",
    }
    if getattr(config, "scalability", None):
        metadata["profile"] = SCALABILITY_PROFILE
        metadata["scalability_settings"] = asdict(config.scalability)
    elif getattr(config, "profile", None) == CI_PROFILE:
        metadata["profile"] = CI_PROFILE
        metadata["workload_errors"] = workload_errors or []
    payload: dict[str, object] = {"metadata": metadata, "results": results}
    if "async" in config.server_modes:
        payload["sync_async_comparisons"] = sync_async_comparisons(results, config.repetitions)
    if aggregates is not None:
        payload["median_aggregates"] = aggregates
    if query_plans is not None:
        payload["query_plans"] = query_plans
    (config.report_dir / "results.json").write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
    write_csv(results, config.report_dir / "results.csv")
    if aggregates is not None:
        write_aggregate_csv(aggregates, config.report_dir / "median-aggregates.csv")
    summary = render_markdown_summary(results, metadata, aggregates, query_plans)
    (config.report_dir / "summary.md").write_text(summary + "\n", encoding="utf-8")


def write_csv(results: list[dict[str, object]], csv_path: Path) -> None:
    fieldnames = ["repetition", "scenario", "transport", "store_backend", "driver_type", "transport_path", "concurrency", "postgres_pool_size", "operations", "success", "errors", "throughput_ops_per_sec", "configured_requests", "push_config_fanout", "configured_duration_seconds", "measured_duration_seconds", "history_depth", "successful_deliveries", "failed_deliveries", "callback_count", "event_count", "first_event_p50_ms", "first_event_p95_ms", "stream_completion_p50_ms", "stream_completion_p95_ms", "fanout_per_operation", "total_fanout_count", "fanout_count", "p50_ms", "p90_ms", "p95_ms", "p99_ms", "max_ms"]
    fieldnames.extend((
        "client_execution_mode", "server_execution_mode", "executor_mode",
        "stream_hold_ms",
        "async_vs_sync_throughput_ratio", "resource_window_seconds", *RESOURCE_FIELDS,
        "http_coordinate_accepted_connections",
        "http_coordinate_completed_unary_operations",
        "http_coordinate_operations_per_connection",
        "http_finite_stream_connections",
        "http_completed_finite_streams",
        "http_finite_streams_per_connection",
        "http_connections_reused_after_finite_stream",
    ))
    for phase in POSTGRES_DIAGNOSTIC_PHASES:
        fieldnames.extend((f"{phase}_p95_ms", f"{phase}_p99_ms", f"{phase}_max_ms",
                           f"{phase}_call_count", f"{phase}_calls_per_operation"))
    if any("scalability_status" in result for result in results):
        fieldnames.extend(SCALABILITY_ROW_FIELDS)
    if any("driver_resource_window_seconds" in result for result in results):
        fieldnames.extend(POSTGRES_DRIVER_RESOURCE_FIELDS)
    if any("workload" in result for result in results):
        fieldnames.insert(0, "workload")
    with csv_path.open("w", encoding="utf-8", newline="") as csv_file:
        writer = csv.DictWriter(csv_file, fieldnames=fieldnames)
        writer.writeheader()
        for result in results:
            latency = result["latency_ms"]
            assert isinstance(latency, dict)
            row = {key: result.get(key, 0) for key in fieldnames}
            row.update({key: result.get(key) for key in (*RESOURCE_FIELDS, *POSTGRES_DRIVER_RESOURCE_FIELDS,
                        "resource_window_seconds",
                        "async_vs_sync_throughput_ratio", "client_execution_mode", "server_execution_mode", "executor_mode")
                        if key in row})
            first_event_latency = result.get("first_event_latency_ms", {})
            if not isinstance(first_event_latency, dict):
                first_event_latency = {}
            completion_latency = result.get("stream_completion_latency_ms", {})
            if not isinstance(completion_latency, dict):
                completion_latency = {}
            row.update({"p50_ms": latency["p50"], "p90_ms": latency["p90"], "p95_ms": latency["p95"], "p99_ms": latency["p99"], "max_ms": latency["max"]})
            row.update({
                "first_event_p50_ms": first_event_latency.get("p50", 0),
                "first_event_p95_ms": first_event_latency.get("p95", 0),
                "stream_completion_p50_ms": completion_latency.get("p50", 0),
                "stream_completion_p95_ms": completion_latency.get("p95", 0),
            })
            phase_latencies = result.get("postgres_phase_latency_ms", {})
            phase_call_counts = result.get("postgres_phase_call_count", {})
            phase_calls_per_operation = result.get("postgres_phase_calls_per_operation", {})
            if not isinstance(phase_latencies, dict):
                phase_latencies = {}
            for phase in POSTGRES_DIAGNOSTIC_PHASES:
                phase_values = phase_latencies.get(phase, {})
                if not isinstance(phase_values, dict):
                    phase_values = {}
                row.update({
                    f"{phase}_p95_ms": phase_values.get("p95", 0),
                    f"{phase}_p99_ms": phase_values.get("p99", 0),
                    f"{phase}_max_ms": phase_values.get("max", 0),
                    f"{phase}_call_count": phase_call_counts.get(phase, 0),
                    f"{phase}_calls_per_operation": phase_calls_per_operation.get(phase, 0),
                })
            if "scalability_status" in result:
                row.update({name: result.get(name) for name in SCALABILITY_ROW_FIELDS})
                row["scalability_signals"] = ", ".join(result["scalability_signals"])
                row["first_event_p99_ms"] = first_event_latency.get("p99")
                for name in ("warmup_error_breakdown", "measurement_error_breakdown", "host_resource_events"):
                    row[name] = json.dumps(row[name]) if row[name] is not None else ""
            writer.writerow(row)


def store_label(store: str) -> str:
    return {"inmemory": "In-memory", "postgres": "PostgreSQL"}.get(store, store)


def path_label(path: str) -> str:
    return "In-process" if path == "in_process" else "Wire"


def transport_label(result: dict[str, object]) -> str:
    if result["transport_path"] == "in_process":
        return "—"
    return {"grpc": "gRPC", "http_json": "HTTP+JSON", "jsonrpc": "JSON-RPC"}.get(
        str(result["transport"]), str(result["transport"])
    )


def append_collapsible_start(lines: list[str], summary: str) -> None:
    lines.extend(["", "<details>", f"<summary>{summary}</summary>"])


def append_collapsible_end(lines: list[str]) -> None:
    lines.extend(["", "</details>"])


def result_groups(results: list[dict[str, object]]) -> list[tuple[tuple[str, str, str, int | None], list[dict[str, object]]]]:
    groups: dict[tuple[str, str, str, int | None], list[dict[str, object]]] = {}
    for result in results:
        path = "in_process" if result["transport_path"] == "in_process" else "wire"
        transport = "" if path == "in_process" else str(result["transport"])
        pool_size = int(result["postgres_pool_size"]) if result.get("postgres_pool_size") is not None else None
        key = (str(result["store_backend"]), path, transport, pool_size)
        groups.setdefault(key, []).append(result)
    return [(key, groups[key]) for key in sorted(groups, key=lambda item: tuple(str(value) for value in item))]


def append_pivot_table(lines: list[str], results: list[dict[str, object]]) -> None:
    concurrency_levels = sorted({int(result["concurrency"]) for result in results})
    header = "| Scenario | " + " | ".join(
        value for concurrency in concurrency_levels
        for value in (f"c{concurrency} ops/s", f"c{concurrency} p95 ms")
    ) + " |"
    lines.extend(["", header, "| --- | " + " | ".join("---:" for _ in range(2 * len(concurrency_levels))) + " |"])
    by_coordinate: dict[tuple[str, str, int], list[dict[str, object]]] = {}
    for result in results:
        coordinate = (str(result["scenario"]), str(result.get("workload", "")), int(result["concurrency"]))
        by_coordinate.setdefault(coordinate, []).append(result)
    for scenario, workload in sorted({coordinate[:2] for coordinate in by_coordinate}):
        values = []
        for concurrency in concurrency_levels:
            selected = by_coordinate.get((scenario, workload, concurrency))
            if not selected:
                values.extend(("—", "—"))
                continue
            throughput = statistics.median(float(row["throughput_ops_per_sec"]) for row in selected)
            p95 = statistics.median(float(row["latency_ms"]["p95"]) for row in selected)
            values.extend((f"{throughput:.2f}", f"{p95:.4f}"))
        label = f"{scenario} ({workload})" if workload else scenario
        lines.append(f"| {label} | " + " | ".join(values) + " |")


def append_grouped_result_sections(lines: list[str], results: list[dict[str, object]]) -> None:
    for (store, path, transport, pool_size), selected in result_groups(results):
        title = f"{path_label(path)} results — {store_label(store)}"
        if path == "wire":
            title += f" — {transport_label(selected[0])}"
        if store == "postgres" and pool_size is not None:
            title += f" — pool {pool_size}"
        lines.extend(["", f"## {title}"])
        append_collapsible_start(lines, f"Show {title}")
        append_pivot_table(lines, selected)
        append_collapsible_end(lines)


def safe_ratio(high: float, low: float) -> float | None:
    return None if low == 0 else high / low


def cross_backend_scaling(results: list[dict[str, object]]) -> list[dict[str, object]]:
    coordinates: dict[tuple[str, str, str, int | None], dict[int, dict[str, object]]] = {}
    for result in results:
        path = "in_process" if result["transport_path"] == "in_process" else "wire"
        transport = "" if path == "in_process" else str(result["transport"])
        pool = int(result["postgres_pool_size"]) if result.get("postgres_pool_size") is not None else None
        key = (str(result["scenario"]), path, transport, pool)
        coordinates.setdefault(key, {})[int(result["concurrency"])] = result
    signals = []
    postgres_keys = [key for key in coordinates if key[3] is not None]
    for scenario, path, transport, pool in sorted(postgres_keys):
        postgres_rows = coordinates[(scenario, path, transport, pool)]
        memory_rows = coordinates.get((scenario, path, transport, None), {})
        levels = sorted(set(postgres_rows) & set(memory_rows))
        if len(levels) < 2:
            continue
        low, high = levels[0], levels[-1]
        memory_low, memory_high = memory_rows[low], memory_rows[high]
        postgres_low, postgres_high = postgres_rows[low], postgres_rows[high]
        signals.append({
            "scenario": scenario, "path": path, "transport": transport, "pool_size": pool,
            "low": low, "high": high,
            "memory_p95_growth": metric_ratio(memory_low, memory_high, "p95"),
            "postgres_p95_growth": metric_ratio(postgres_low, postgres_high, "p95"),
            "memory_throughput_scaling": safe_ratio(float(memory_high["throughput_ops_per_sec"]), float(memory_low["throughput_ops_per_sec"])),
            "postgres_throughput_scaling": safe_ratio(float(postgres_high["throughput_ops_per_sec"]), float(postgres_low["throughput_ops_per_sec"])),
        })
    return signals


def metric_ratio(low: dict[str, object], high: dict[str, object], metric: str) -> float | None:
    low_latency, high_latency = low["latency_ms"], high["latency_ms"]
    assert isinstance(low_latency, dict) and isinstance(high_latency, dict)
    return safe_ratio(float(high_latency[metric]), float(low_latency[metric]))


def format_ratio(value: object) -> str:
    return "n/a" if value is None else f"{float(value):.2f}×"


def append_cross_backend_markdown(lines: list[str], signals: list[dict[str, object]]) -> None:
    lines.extend(["", "## Cross-backend scaling signals", "",
                  "Relative scaling between the lowest and highest shared concurrency; this is diagnostic, not a pass/fail verdict."])
    append_collapsible_start(lines, "Show cross-backend scaling signals")
    lines.extend(["",
                  "| Scenario | Path | Transport | PostgreSQL pool | Concurrency range | In-memory p95 growth | PostgreSQL p95 growth | In-memory throughput scaling | PostgreSQL throughput scaling |",
                  "| --- | --- | --- | ---: | --- | ---: | ---: | ---: | ---: |"])
    if not signals:
        lines.append("| _No comparable coordinates_ | — | — | — | — | n/a | n/a | n/a | n/a |")
    for row in signals:
        transport = "—" if row["path"] == "in_process" else transport_label(
            {"transport_path": "wire", "transport": row["transport"]}
        )
        lines.append(
            f"| {row['scenario']} | {path_label(str(row['path']))} | {transport} | {row['pool_size']} | "
            f"c{row['low']}–c{row['high']} | {format_ratio(row['memory_p95_growth'])} | "
            f"{format_ratio(row['postgres_p95_growth'])} | {format_ratio(row['memory_throughput_scaling'])} | "
            f"{format_ratio(row['postgres_throughput_scaling'])} |"
        )
    append_collapsible_end(lines)


def execution_mode_label(row: dict[str, object]) -> str:
    if "server_execution_mode" not in row:
        return ""
    return f" ({row.get('client_execution_mode', 'n/a')}/{row['server_execution_mode']})"


def append_detailed_matrix(lines: list[str], results: list[dict[str, object]]) -> None:
    repeated = any(result.get("repetition") is not None for result in results)
    repetition_header = " Repetition |" if repeated else ""
    repetition_rule = " ---: |" if repeated else ""
    lines.extend(["", "## Detailed matrix results", "", "<details>", "<summary>Show all raw result rows</summary>", "",
                  f"|{repetition_header} Scenario | Driver | Path | Transport | Store | Concurrency | Pool size | Success | Errors | Ops/sec | Total p50 ms | Total p95 ms | Total p99 ms | Total max ms | First event p50 ms | First event p95 ms | Completion p50 ms | Completion p95 ms |",
                  f"|{repetition_rule} --- | --- | --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"])
    for result in results:
        latency = result["latency_ms"]
        assert isinstance(latency, dict)
        repetition = f" {result.get('repetition', 1)} |" if repeated else ""
        lines.append(
            f"|{repetition} {result['scenario']} | {result['driver_type']}{execution_mode_label(result)} | {path_label(str(result['transport_path']))} | "
            f"{transport_label(result)} | {store_label(str(result['store_backend']))} | {result['concurrency']} | "
            f"{result.get('postgres_pool_size') or ''} | {result['success']} | {result['errors']} | "
            f"{float(result['throughput_ops_per_sec']):.2f} | {float(latency['p50']):.4f} | "
            f"{float(latency['p95']):.4f} | {float(latency['p99']):.4f} | {float(latency['max']):.4f} | "
            f"{format_latency_percentile(result, FIRST_EVENT_LATENCY_FIELD, 'p50')} | "
            f"{format_latency_percentile(result, FIRST_EVENT_LATENCY_FIELD, 'p95')} | "
            f"{format_latency_percentile(result, STREAM_COMPLETION_LATENCY_FIELD, 'p50')} | "
            f"{format_latency_percentile(result, STREAM_COMPLETION_LATENCY_FIELD, 'p95')} |"
        )
    lines.extend(["", "</details>"])


def format_latency_percentile(result: dict[str, object], dimension: str, percentile: str) -> str:
    latency = result.get(dimension)
    if not isinstance(latency, dict) or percentile not in latency:
        return "n/a"
    return f"{float(latency[percentile]):.4f}"


def append_streaming_latency_rollup(lines: list[str], results: list[dict[str, object]]) -> None:
    streaming_results = [
        result for result in results
        if isinstance(result.get(FIRST_EVENT_LATENCY_FIELD), dict)
        or isinstance(result.get(STREAM_COMPLETION_LATENCY_FIELD), dict)
    ]
    if not streaming_results:
        return
    lines.extend(["", "## Streaming latency rollup", "",
                  "Total operation latency, time to first event, and stream completion are reported separately."])
    append_collapsible_start(lines, "Show streaming latency rollup")
    lines.extend([
        "",
        "| Scenario | Path | Transport | Store | Concurrency | Total p95 ms | First event p50 ms | First event p95 ms | Completion p50 ms | Completion p95 ms |",
        "| --- | --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |",
    ])
    for result in streaming_results:
        latency = result["latency_ms"]
        assert isinstance(latency, dict)
        lines.append(
            f"| {result['scenario']}{execution_mode_label(result)} | {path_label(str(result['transport_path']))} | "
            f"{transport_label(result)} | {store_label(str(result['store_backend']))} | "
            f"{result['concurrency']} | {float(latency['p95']):.4f} | "
            f"{format_latency_percentile(result, FIRST_EVENT_LATENCY_FIELD, 'p50')} | "
            f"{format_latency_percentile(result, FIRST_EVENT_LATENCY_FIELD, 'p95')} | "
            f"{format_latency_percentile(result, STREAM_COMPLETION_LATENCY_FIELD, 'p50')} | "
            f"{format_latency_percentile(result, STREAM_COMPLETION_LATENCY_FIELD, 'p95')} |"
        )
    append_collapsible_end(lines)


def scalability_metric(row: dict[str, object], name: str) -> str:
    value = row.get(name)
    return "—" if value is None else f"{float(value):.2f}"


def scalability_latency(row: dict[str, object], field: str) -> str:
    return " / ".join(format_latency_percentile(row, field, percentile) for percentile in ("p50", "p95", "p99"))


def append_scalability_markdown(lines: list[str], results: list[dict[str, object]], *, collapsible: bool = False) -> None:
    lines.extend([
        "", "## Scalability measurements", "",
        "Outstanding counts client submissions awaiting completion. Server admissions count tagged requests that reached "
        "the dispatch pipeline. A request can still be queued on the client or rejected before dispatch.",
        "Mean established counts the subscriptions that delivered a first event and remained open during the window. "
        "Throughput counts successful unary and finite-stream completions in the window. Errors and latency include drain.",
        "Coordinator CPU seconds cover measurement and drain. Process CPU seconds also include setup and warmup.",
        "The raw rows include separate warmup and measurement error breakdowns.",
    ])
    if collapsible:
        append_collapsible_start(lines, "Show outstanding requests, admissions, resources and status by coordinate")
    lines.extend(["",
        "| Scenario | Transport | Server | C | Rep | Status | Mean / peak established | "
        "First event p50 / p95 / p99 ms | Server / client CPU s | Coordinators / total / busiest CPU s | "
        "Server / client peak RSS KiB | "
        "Server / client peak threads | Client mean / peak outstanding | Server admitted | Ops/s | "
        "Total p50 / p95 / p99 ms | Errors / warmup | Overload / server resource errors | Signals |",
        "| --- | --- | --- | ---: | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | "
        "---: | ---: | ---: | ---: | --- |",
    ])
    for row in results:
        def metric(name: str) -> str:
            return scalability_metric(row, name)

        subscriptions = row["scenario"] == SCALABILITY_SUBSCRIPTIONS
        latency = scalability_latency(row, "latency_ms") if row["success"] and not subscriptions else "—"
        throughput = metric("throughput_ops_per_sec") if not subscriptions else "—"
        established = (f"{metric('mean_established_subscriptions')} / {metric('peak_established_subscriptions')}"
                       if subscriptions else "—")
        signals = ", ".join(row["scalability_signals"]) or "—"
        lines.append(
            f"| {row['scenario']} | {row['transport']} | {row['server_execution_mode']} | {row['concurrency']} | "
            f"{row['repetition']} | {row['scalability_status']} | {established} | "
            f"{scalability_latency(row, FIRST_EVENT_LATENCY_FIELD)} | "
            f"{metric('server_cpu_seconds')} / {metric('client_cpu_seconds')} | "
            f"{row.get('client_coordinators', '—')} / {metric('client_coordinator_cpu_seconds')} / "
            f"{metric('client_busiest_coordinator_cpu_seconds')} | "
            f"{metric('server_peak_rss_kib')} / {metric('client_peak_rss_kib')} | "
            f"{metric('server_peak_threads')} / {metric('client_peak_threads')} | "
            f"{metric('mean_outstanding_requests')} / {metric('peak_outstanding_requests')} | "
            f"{row.get('server_admitted_requests', '—')} | {throughput} | {latency} | "
            f"{row['errors']} / {row.get('warmup_errors', 0)} | "
            f"{row.get('overload_errors', '—')} / {row.get('server_resource_errors', '—')} | {signals} |"
        )
    if collapsible:
        append_collapsible_end(lines)
    failures = [row for row in results if row.get("failure")]
    if failures:
        lines.extend(["", "### Failed coordinates", ""])
        for row in failures:
            detail = str(row["failure"]).splitlines()[0]
            lines.append(f"- {row['server_execution_mode']}/{row['transport']}/{row['scenario']}/C{row['concurrency']} "
                         f"({row['repetition']}) — {detail}")


def append_ci_coverage(lines: list[str], results: list[dict[str, object]], errors: list[str]) -> None:
    groups: dict[str, list[dict[str, object]]] = {}
    for row in results:
        groups.setdefault(str(row["workload"]), []).append(row)
    lines.extend(["", "## Execution summary", "",
                  "| Workload | Concurrency tested | Rows | Operations | Success | Errors | Incomplete scalability rows |",
                  "| --- | --- | ---: | ---: | ---: | ---: | ---: |"])
    for workload, rows in groups.items():
        levels = ", ".join(f"C{level}" for level in sorted({int(row["concurrency"]) for row in rows}))
        incomplete = sum(row.get("scalability_status") == "incomplete" for row in rows)
        operations = sum(int(row["operations"]) for row in rows)
        success = sum(int(row["success"]) for row in rows)
        lines.append(f"| {workload} | {levels} | {len(rows)} | {operations} | {success} | "
                     f"{sum(map(result_error_count, rows))} | {incomplete} |")
    if errors:
        lines.extend(["", "### Workload failures", "", *(f"- {error.splitlines()[0]}" for error in errors)])


def render_markdown_summary(results: list[dict[str, object]], metadata: dict[str, object],
                            aggregates: list[dict[str, object]] | None = None,
                            query_plans: str | None = None) -> str:
    host = metadata["host"]
    assert isinstance(host, dict)
    ci = metadata.get("profile") == CI_PROFILE
    lines = [
        "# A2A performance test summary",
        "",
        f"* SDK commit: `{metadata['sdk_commit_sha']}`",
        f"* Host: {host['os']} ({host['cpu']})",
        f"* Result rows: {len(results)}",
        f"* Push-config fanout fixture: {metadata.get('push_config_fanout', DEFAULT_PUSH_CONFIG_FANOUT)}",
        "* Mode: report-only; no performance thresholds are enforced.",
    ]
    if ci:
        append_ci_coverage(lines, results, metadata.get("workload_errors", []))
    else:
        lines.insert(-1, f"* Idle subscription hold: {metadata.get('stream_hold_ms', 0)} ms before cancellation.")
        lines.extend(["", "## Execution summary", "", "| Store | Path | Rows | Operations | Success | Errors |",
                      "| --- | --- | ---: | ---: | ---: | ---: |"])
        for row in execution_rollups(results):
            lines.append(
                f"| {store_label(str(row['store']))} | {path_label(str(row['path']))} | {row['rows']} | "
                f"{row['operations']} | {row['success']} | {row['errors']} |"
            )
    compare_modes = "async" in metadata.get("server_modes", ())
    scalability = metadata.get("profile") == SCALABILITY_PROFILE
    if compare_modes:
        lines.extend(["", f"CPU placement: server {metadata.get('server_cpus') or 'unavailable/shared'}, "
                      f"client {metadata.get('client_cpus') or 'unavailable/shared'}; "
                      f"cgroup cpu.max: {metadata.get('cpu_quota') or 'unavailable'}. "
                      "Overlapping CPU sets and shared quotas can limit capacity for either process."])
        append_sync_async_markdown(lines, results, int(metadata.get("repetitions", 1)), scalability=scalability, ci=ci)
    if scalability:
        append_scalability_markdown(lines, results)
    elif ci and (scalability_rows := [row for row in results if "scalability_status" in row]):
        append_scalability_markdown(lines, scalability_rows, collapsible=True)
    if aggregates is None:
        sync_results = [row for row in results if row.get("server_execution_mode") != "async"]
        grouped = [row for row in sync_results if row["transport_path"] == "in_process" or row["store_backend"] == "postgres"] if compare_modes else sync_results
        append_grouped_result_sections(lines, grouped)
        # The existing cross-backend diagnostic uses one row per coordinate.
        first_runs = [row for row in sync_results if row.get("repetition", 1) == 1
                      and (not ci or row["workload"] == CI_BASELINE_WORKLOAD)
                      and row.get("client_execution_mode", "sync") != "async"]
        append_cross_backend_markdown(lines, cross_backend_scaling(first_runs))
    if not compare_modes:
        append_streaming_latency_rollup(lines, results)
        append_detailed_matrix(lines, results)
    diagnostic_results = [result for result in results if "postgres_phase_latency_ms" in result]
    if diagnostic_results:
        lines.extend([
            "",
            "## PostgreSQL phase diagnostics",
        ])
        append_collapsible_start(lines, "Show PostgreSQL phase diagnostics")
        lines.extend([
            "",
            "| Scenario | Transport | Concurrency | Pool size | Phase | p95 ms | p99 ms | Max ms | Calls | Calls/op |",
            "| --- | --- | ---: | ---: | --- | ---: | ---: | ---: | ---: | ---: |",
        ])
        for result in diagnostic_results:
            phases = result["postgres_phase_latency_ms"]
            assert isinstance(phases, dict)
            for phase in POSTGRES_DIAGNOSTIC_PHASES:
                values = phases[phase]
                assert isinstance(values, dict)
                call_count = int(result.get('postgres_phase_call_count', {}).get(phase, 0))
                if "postgres_phase_call_count" in result and call_count == 0:
                    continue
                lines.append(
                    f"| {result['scenario']} | {transport_label(result)} | {result['concurrency']} | {result['postgres_pool_size']} | {phase} | "
                    f"{float(values['p95']):.4f} | {float(values['p99']):.4f} | {float(values['max']):.4f} | "
                    f"{call_count} | "
                    f"{float(result.get('postgres_phase_calls_per_operation', {}).get(phase, 0)):.4f} |"
                )
        append_collapsible_end(lines)
    if aggregates is not None:
        append_aggregate_markdown(lines, aggregates)
    if query_plans is not None:
        lines.extend(["", "## Query-plan review", "", "```text", query_plans.rstrip(), "```"])
    return "\n".join(lines)


def execution_rollups(results: list[dict[str, object]]) -> list[dict[str, object]]:
    rollups: dict[tuple[str, str], dict[str, object]] = {}
    for result in results:
        path = "in_process" if result["transport_path"] == "in_process" else "wire"
        key = (str(result["store_backend"]), path)
        rollup = rollups.setdefault(key, {"store": key[0], "path": key[1], "rows": 0,
                                          "operations": 0, "success": 0, "errors": 0})
        rollup["rows"] = int(rollup["rows"]) + 1
        rollup["operations"] = int(rollup["operations"]) + int(result["operations"])
        rollup["success"] = int(rollup["success"]) + int(result["success"])
        rollup["errors"] = int(rollup["errors"]) + int(result["errors"])
    return [rollups[key] for key in sorted(rollups)]


def median_aggregates(results: list[dict[str, object]], repetitions: int) -> list[dict[str, object]]:
    aggregates = []
    keys = sorted({(str(row["scenario"]), int(row["concurrency"]), int(row["postgres_pool_size"])) for row in results})
    for scenario, concurrency, pool_size in keys:
        selected = [row for row in results
                    if row["scenario"] == scenario and int(row["concurrency"]) == concurrency
                    and int(row["postgres_pool_size"]) == pool_size]
        if len(selected) != repetitions:
            raise ValueError(
                f"aggregate {scenario}/c{concurrency} contains {len(selected)}/{repetitions} repetitions"
            )
        aggregate: dict[str, object] = {
            "scenario": scenario,
            "concurrency": concurrency,
            "postgres_pool_size": pool_size,
            "repetitions": len(selected),
            "throughput_ops_per_sec": statistics.median(
                float(row["throughput_ops_per_sec"]) for row in selected
            ),
        }
        for metric in ("p95", "p99", "max"):
            aggregate[f"{metric}_ms"] = statistics.median(
                float(row["latency_ms"][metric]) for row in selected  # type: ignore[index]
            )
        phase_medians = {}
        for phase in POSTGRES_DIAGNOSTIC_PHASES:
            phase_medians[phase] = {
                metric: statistics.median(
                    float(row["postgres_phase_latency_ms"][phase][metric])  # type: ignore[index]
                    for row in selected
                )
                for metric in ("p95", "p99", "max")
            }
        aggregate["postgres_phase_latency_ms"] = phase_medians
        aggregate["postgres_phase_call_count"] = {
            phase: statistics.median(
                float(row.get("postgres_phase_call_count", {}).get(phase, 0)) for row in selected
            )
            for phase in POSTGRES_DIAGNOSTIC_PHASES
        }
        aggregate["postgres_phase_calls_per_operation"] = {
            phase: statistics.median(
                float(row.get("postgres_phase_calls_per_operation", {}).get(phase, 0)) for row in selected
            )
            for phase in POSTGRES_DIAGNOSTIC_PHASES
        }
        aggregates.append(aggregate)
    return aggregates


def write_aggregate_csv(aggregates: list[dict[str, object]], csv_path: Path) -> None:
    fieldnames = ["scenario", "concurrency", "postgres_pool_size", "repetitions", "throughput_ops_per_sec",
                  "p95_ms", "p99_ms", "max_ms"]
    for phase in POSTGRES_DIAGNOSTIC_PHASES:
        fieldnames.extend(f"{phase}_{metric}_ms" for metric in ("p95", "p99", "max"))
        fieldnames.extend((f"{phase}_call_count", f"{phase}_calls_per_operation"))
    with csv_path.open("w", encoding="utf-8", newline="") as csv_file:
        writer = csv.DictWriter(csv_file, fieldnames=fieldnames)
        writer.writeheader()
        for aggregate in aggregates:
            row = {key: aggregate.get(key, 0) for key in fieldnames}
            phases = aggregate["postgres_phase_latency_ms"]
            assert isinstance(phases, dict)
            for phase in POSTGRES_DIAGNOSTIC_PHASES:
                for metric in ("p95", "p99", "max"):
                    row[f"{phase}_{metric}_ms"] = phases[phase][metric]
                row[f"{phase}_call_count"] = aggregate["postgres_phase_call_count"][phase]
                row[f"{phase}_calls_per_operation"] = aggregate["postgres_phase_calls_per_operation"][phase]
            writer.writerow(row)


def append_aggregate_markdown(lines: list[str], aggregates: list[dict[str, object]]) -> None:
    lines.extend(["", "## Median aggregates"])
    append_collapsible_start(lines, "Show median aggregates")
    lines.extend(["",
                  "| Scenario | Concurrency | Pool size | Repetitions | Ops/sec | p95 ms | p99 ms | Max ms |",
                  "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"])
    for row in aggregates:
        lines.append(
            f"| {row['scenario']} | {row['concurrency']} | {row['postgres_pool_size']} | {row['repetitions']} | "
            f"{float(row['throughput_ops_per_sec']):.2f} | {float(row['p95_ms']):.4f} | "
            f"{float(row['p99_ms']):.4f} | {float(row['max_ms']):.4f} |"
        )
    append_collapsible_end(lines)
    lines.extend(["", "## Median PostgreSQL phases"])
    append_collapsible_start(lines, "Show median PostgreSQL phases")
    lines.extend(["",
                  "| Scenario | Concurrency | Pool size | Phase | p95 ms | p99 ms | Max ms | Calls | Calls/op |",
                  "| --- | ---: | ---: | --- | ---: | ---: | ---: | ---: | ---: |"])
    for row in aggregates:
        phases = row["postgres_phase_latency_ms"]
        assert isinstance(phases, dict)
        for phase in POSTGRES_DIAGNOSTIC_PHASES:
            values = phases[phase]
            lines.append(
                f"| {row['scenario']} | {row['concurrency']} | {row['postgres_pool_size']} | {phase} | "
                f"{float(values['p95']):.4f} | {float(values['p99']):.4f} | {float(values['max']):.4f} | "
                f"{float(row['postgres_phase_call_count'][phase]):.1f} | "
                f"{float(row['postgres_phase_calls_per_operation'][phase]):.4f} |"
            )
    append_collapsible_end(lines)


def explain_postgres_queries(dsn: str, schema: str, push_config_fanout: int = DEFAULT_PUSH_CONFIG_FANOUT) -> str:
    fixture_fanout = max(push_config_fanout - 1, 0)
    sql = f'''SET search_path TO "{schema}";
BEGIN;
INSERT INTO a2a_tasks (id, context_id, state, task_proto)
VALUES ('{POSTGRES_QUERY_PLAN_TASK_ID}', '{POSTGRES_QUERY_PLAN_TASK_ID}', 0, decode('', 'hex'))
ON CONFLICT (id) DO NOTHING;
INSERT INTO a2a_push_notification_configs (task_id, config_id, url, config_proto)
SELECT '{POSTGRES_QUERY_PLAN_TASK_ID}',
       '{POSTGRES_QUERY_PLAN_CONFIG_ID}-' || generated.config_number::text,
       '{POSTGRES_QUERY_PLAN_URL}', decode('', 'hex')
FROM generate_series(1, {fixture_fanout}) AS generated(config_number)
ON CONFLICT (task_id, config_id) DO NOTHING;
EXPLAIN (ANALYZE, BUFFERS, WAL)
INSERT INTO a2a_tasks AS target
  (id, context_id, state, has_status_timestamp, status_seconds, status_nanos, task_proto, updated_at)
VALUES ('{POSTGRES_QUERY_PLAN_TASK_ID}', '{POSTGRES_QUERY_PLAN_TASK_ID}', 0, false, 0, 0,
        decode('', 'hex'), now())
ON CONFLICT (id) DO UPDATE SET context_id = EXCLUDED.context_id, state = EXCLUDED.state,
  has_status_timestamp = EXCLUDED.has_status_timestamp, status_seconds = EXCLUDED.status_seconds,
  status_nanos = EXCLUDED.status_nanos, task_proto = EXCLUDED.task_proto,
  revision = target.revision + 1, updated_at = now();
EXPLAIN (ANALYZE, BUFFERS, WAL)
INSERT INTO a2a_push_notification_configs AS target
  (task_id, config_id, url, config_proto, local_postgres_task, updated_at)
VALUES ('{POSTGRES_QUERY_PLAN_TASK_ID}', '{POSTGRES_QUERY_PLAN_CONFIG_ID}-insert',
        '{POSTGRES_QUERY_PLAN_URL}', decode('', 'hex'), true, now())
ON CONFLICT (task_id, config_id) DO UPDATE SET url = EXCLUDED.url,
  config_proto = EXCLUDED.config_proto, local_postgres_task = EXCLUDED.local_postgres_task,
  updated_at = now();
SELECT '{POSTGRES_COMBINED_PLAN_START}';
EXPLAIN (ANALYZE, BUFFERS)
WITH task AS MATERIALIZED (
 SELECT 1 FROM a2a_tasks WHERE id = '{POSTGRES_QUERY_PLAN_TASK_ID}'
),
config_count AS MATERIALIZED (
 SELECT count(*) AS total FROM a2a_push_notification_configs
 WHERE task_id = '{POSTGRES_QUERY_PLAN_TASK_ID}'
)
SELECT page.config_proto, config_count.total::text
FROM task CROSS JOIN config_count
LEFT JOIN LATERAL (
 SELECT config_proto FROM a2a_push_notification_configs
 WHERE task_id = '{POSTGRES_QUERY_PLAN_TASK_ID}' AND 0 <= config_count.total
 ORDER BY created_sequence ASC LIMIT ALL OFFSET 0
) AS page ON true;
SELECT '{POSTGRES_COMBINED_PLAN_END}';
ROLLBACK;
'''
    completed = subprocess.run(
        ["psql", dsn, "--no-psqlrc", "--set", "ON_ERROR_STOP=1", "--command", sql],
        check=True, capture_output=True, text=True,
    )
    try:
        combined_plan = completed.stdout.split(POSTGRES_COMBINED_PLAN_START, 1)[1].split(
            POSTGRES_COMBINED_PLAN_END, 1
        )[0]
    except IndexError as error:
        raise ValueError("query-plan review did not capture the combined query plan") from error

    if POSTGRES_PUSH_ORDER_INDEX in combined_plan:
        raise ValueError("query-plan review unexpectedly used the removed push ordering index")
    if "Sort" not in combined_plan or "created_sequence" not in combined_plan:
        raise ValueError("query-plan review did not expose the required created_sequence sort")
    return completed.stdout


def log_progress(message: str) -> None:
    print(f"[perf] {message}", flush=True)


def postgres_tail_expected_rows(config: RunnerConfig) -> int:
    return (len(config.scenarios or ()) * len(config.concurrency_levels) *
            len(config.postgres_pool_sizes) * config.repetitions)


def run_profile_coordinate(config: RunnerConfig, transport: str, concurrency: int,
                           postgres_pool_size: int, schema: str, repetition: int,
                           scenarios: tuple[str, ...]) -> list[dict[str, object]]:
    if config.profile != POSTGRES_WRITE_PROFILE:
        return run_driver(config, transport, "postgres", concurrency, postgres_pool_size, scenarios, schema)
    dsn = os.environ.get("A2A_TEST_POSTGRES_DSN", "")
    if not dsn:
        raise ValueError("A2A_TEST_POSTGRES_DSN must be set for postgres-write")
    collected: list[dict[str, object]] = []
    for scenario_index, scenario in enumerate(scenarios):
        scenario_schema = f"{schema}_s{scenario_index}"
        with PostgresDiagnosticsCollector(dsn) as diagnostics:
            rows = run_driver(
                config, transport, "postgres", concurrency, postgres_pool_size,
                (scenario,), scenario_schema,
            )
        database_diagnostics = diagnostics.result()
        for row in rows:
            row["postgres_database_diagnostics"] = database_diagnostics
            row["repetition"] = repetition
        collected.extend(rows)
    return collected


def log_workload_estimate(config: RunnerConfig) -> None:
    if config.profile in POSTGRES_TAIL_PROFILES:
        estimated_rows = postgres_tail_expected_rows(config)
        log_progress(
            f"profile={config.profile} estimated_rows={estimated_rows} "
            f"estimated_operations={estimated_rows * config.requests}"
        )
        return
    store_pool_count = sum(
        len(config.postgres_pool_sizes) if store_backend == "postgres" else 1
        for store_backend in config.store_backends
    )
    store_concurrency_rows = store_pool_count * len(config.concurrency_levels)
    selected_in_process_scenarios = in_process_scenarios(config.scenarios)
    in_process_rows = store_concurrency_rows * len(selected_in_process_scenarios)
    estimated_rows = in_process_rows * config.repetitions + sum(expected_wire_rows(config, mode) for mode in SERVER_MODES)
    estimated_operations = estimated_rows * config.requests
    log_progress(
        f"estimated_rows={estimated_rows} estimated_operations={estimated_operations} "
        f"transports={len(config.transports)} stores={len(config.store_backends)} "
        f"concurrency_levels={len(config.concurrency_levels)} requests={config.requests}"
    )


def result_error_count(result: dict[str, object]) -> int:
    return int(result.get("errors", 0))


def valid_comparison_result(row: dict[str, object]) -> bool:
    try:
        operations, success, errors = (int(row[key]) for key in ("operations", "success", "errors"))
        throughput = float(row["throughput_ops_per_sec"])
        duration = float(row.get("configured_duration_seconds", 0))
        complete = (float(row.get("measured_duration_seconds", 0)) >= duration if duration > 0
                    else operations == int(row["configured_requests"]))
        return (row.get("scalability_status", "ok") == "ok" and
                operations > 0 and success == operations and errors == 0 and complete and
                math.isfinite(throughput) and throughput > 0 and
                all(math.isfinite(float(row["latency_ms"][key])) and float(row["latency_ms"][key]) >= 0
                    for key in ("p50", "p95", "p99")))
    except (KeyError, TypeError, ValueError):
        return False


def sync_async_comparisons(results: list[dict[str, object]], repetitions: int) -> list[dict[str, object]]:
    fields = ("scenario", "transport", "store_backend", "concurrency", "postgres_pool_size",
              "client_execution_mode", "configured_requests", "configured_duration_seconds", "stream_hold_ms", "workload")
    groups: dict[tuple, dict[str, list[dict[str, object]]]] = {}
    for row in results:
        if row.get("transport_path") == "in_process" or row["scenario"] == SCALABILITY_SUBSCRIPTIONS:
            continue
        key = tuple(row.get(field) for field in fields)
        groups.setdefault(key, {}).setdefault(str(row.get("server_execution_mode", "sync")), []).append(row)
    comparisons = []
    for key, modes in sorted(groups.items(), key=lambda item: (str(item[0][:3]), int(item[0][3]), str(item[0][4:]))):
        comparison = dict(zip(fields, key))
        if comparison["workload"] is None:
            del comparison["workload"]
        comparison["throughput_ratio"] = None
        summaries = {}
        for mode, rows in modes.items():
            complete = (len(rows) == repetitions and
                        {row.get("repetition", 1) for row in rows} == set(range(1, repetitions + 1)) and
                        all(valid_comparison_result(row) for row in rows))
            summary = {"valid": complete, "repetitions": len(rows),
                       "errors": sum(result_error_count(row) for row in rows),
                       "executor_mode": rows[0].get("executor_mode", "unknown")}
            summary["throughput_ops_per_sec"] = statistics.median(float(row["throughput_ops_per_sec"]) for row in rows)
            summary["throughput_min"] = min(float(row["throughput_ops_per_sec"]) for row in rows)
            summary["throughput_max"] = max(float(row["throughput_ops_per_sec"]) for row in rows)
            for metric in ("p50", "p95", "p99"):
                summary[f"{metric}_ms"] = statistics.median(float(row["latency_ms"][metric]) for row in rows)
            for dimension, prefix in ((FIRST_EVENT_LATENCY_FIELD, "first_event"),
                                      (STREAM_COMPLETION_LATENCY_FIELD, "stream_completion")):
                for percentile in ("p50", "p95"):
                    values = [float(row[dimension][percentile]) for row in rows
                              if isinstance(row.get(dimension), dict) and percentile in row[dimension]]
                    summary[f"{prefix}_{percentile}_ms"] = statistics.median(values) if len(values) == len(rows) else None
            for metric in RESOURCE_FIELDS:
                values = [float(row[metric]) for row in rows if row.get(metric) is not None]
                summary[metric] = statistics.median(values) if len(values) == len(rows) else None
            summaries[mode] = summary
        comparison["modes"] = summaries
        sync, asynchronous = summaries.get("sync"), summaries.get("async")
        if sync and asynchronous and sync["valid"] and asynchronous["valid"]:
            comparison["throughput_ratio"] = safe_ratio(asynchronous["throughput_ops_per_sec"], sync["throughput_ops_per_sec"])
        for rows in modes.values():
            for row in rows:
                row["async_vs_sync_throughput_ratio"] = comparison["throughput_ratio"]
        comparisons.append(comparison)
    return comparisons


def comparison_value(modes: dict, mode: str, metric: str, digits: int = 2) -> str:
    data = modes.get(mode)
    value = data.get(metric) if data is not None and data["valid"] else None
    return "n/a" if value is None else f"{float(value):.{digits}f}"


def comparison_pair(modes: dict, metric: str, digits: int = 2) -> str:
    return " / ".join(comparison_value(modes, mode, metric, digits) for mode in SERVER_MODES)


def comparison_coordinate(row: dict) -> str:
    workload = f"{row['workload']} | " if "workload" in row else ""
    return f"| {workload}{row['scenario']} | {row['transport']} | {row['store_backend']} | {row['concurrency']} | {row.get('client_execution_mode', 'sync')} | "


def append_sync_async_markdown(lines: list[str], results: list[dict[str, object]], repetitions: int,
                               *, scalability: bool = False, ci: bool = False) -> None:
    measurement = ("Single measurement per mode; no variation estimate. " if repetitions == 1
                   else "Medians of repeated runs. ")
    if ci:
        explanation = ("Each pair uses the same workload, transport, concurrency and client mode. "
                       "The ratio divides async server throughput by sync server throughput. "
                       "Incomplete measurements appear in the scalability details.")
    elif scalability:
        explanation = ("Both server modes use the same bounded async client. Throughput ratios require complete "
                       "measurements from both modes. The scalability measurements below include every coordinate.")
    else:
        explanation = (
            "Client mode is explicit. Ratio = async/sync server ops/s: >1 gain, <1 regression, ~1 parity. "
            "Callback-driven async client coverage includes task creation, GetTask, and ListTasks. "
            "Streaming and subscription rows use the observer label and run once per server mode. "
            "To compare server modes, read across one client row. To compare client modes, read down one server column. "
            "Missing or invalid pairs are n/a; no speed thresholds. All supported in-memory wire workloads run both modes. "
            "PostgreSQL async is n/a (not measured); its wire tables below are sync-only. "
            "In-process measurements bypass the gRPC/HTTP server transports. "
            "Raw repetitions remain in results.json and results.csv.")
    lines.extend(["", "## Sync / async server comparison", "", measurement + explanation])
    append_collapsible_start(lines, "Show sync/async throughput and latency")
    workload_heading = "Workload | " if ci else ""
    workload_separator = "--- | " if ci else ""
    lines.extend(["",
                  f"| {workload_heading}Scenario | Transport | Store | c | Client | Sync server ops/s | Async server ops/s | Ratio | Sync p50/p95/p99 ms | Async p50/p95/p99 ms | Ops/s range sync / async | Errors sync/async |",
                  f"| {workload_separator}--- | --- | --- | ---: | --- | ---: | ---: | ---: | --- | --- | --- | --- |"])
    comparisons = [row for row in sync_async_comparisons(results, repetitions) if row["store_backend"] == "inmemory"]
    for row in comparisons:
        modes = row["modes"]
        def latency(mode: str) -> str:
            return "/".join(comparison_value(modes, mode, metric) for metric in ("p50_ms", "p95_ms", "p99_ms"))
        errors = "/".join(str(modes[mode]["errors"]) if mode in modes else "n/a" for mode in SERVER_MODES)
        ranges = ("n/a" if repetitions == 1 else " / ".join(
            f"{comparison_value(modes, mode, 'throughput_min', 0)}–{comparison_value(modes, mode, 'throughput_max', 0)}"
            for mode in SERVER_MODES))
        lines.append(comparison_coordinate(row) +
                     f"{comparison_value(modes, 'sync', 'throughput_ops_per_sec')} | "
                     f"{comparison_value(modes, 'async', 'throughput_ops_per_sec')} | "
                     f"{format_ratio(row['throughput_ratio'])} | {latency('sync')} | {latency('async')} | {ranges} | {errors} |")
    append_collapsible_end(lines)
    append_paired_streaming_latency(lines, comparisons, ci=ci)
    lines.extend(["", "Resources cover each whole driver invocation, including setup/warmup. "
                  "Every resource cell shows sync / async. CPU seconds are process CPU time; threads are sampled peaks; "
                  "RSS is process high-water KiB. Unsupported counters are n/a; short-lived threads may be missed."])
    append_collapsible_start(lines, "Show sync/async process resources")
    lines.extend(["",
                  f"| {workload_heading}Scenario | Transport | Store | c | Client | Server CPU s | Client CPU s | Server threads | Client threads | Server RSS KiB | Client RSS KiB | Executor sync/async |",
                  f"| {workload_separator}--- | --- | --- | ---: | --- | --- | --- | --- | --- | --- | --- | --- |"])
    for row in comparisons:
        modes = row["modes"]
        values = [comparison_pair(modes, metric, 2 if metric.endswith("cpu_seconds") else 0) for metric in (
            "server_cpu_seconds", "client_cpu_seconds", "server_peak_threads", "client_peak_threads",
            "server_peak_rss_kib", "client_peak_rss_kib")]
        executors = " / ".join(str(modes[mode]["executor_mode"]) if mode in modes else "n/a" for mode in SERVER_MODES)
        lines.append(comparison_coordinate(row) + " | ".join(values) + f" | {executors} |")
    append_collapsible_end(lines)


def append_paired_streaming_latency(lines: list[str], comparisons: list[dict[str, object]], *, ci: bool = False) -> None:
    fields = ("first_event_p50_ms", "first_event_p95_ms", "stream_completion_p50_ms", "stream_completion_p95_ms")
    streaming = [row for row in comparisons if any(data.get(field) is not None
                 for data in row["modes"].values() for field in fields)]
    if not streaming:
        return
    lines.extend(["", "## Streaming latency rollup", "", "Every latency cell shows sync / async in milliseconds; repeated runs use medians."])
    append_collapsible_start(lines, "Show paired streaming latencies")
    workload_heading = "Workload | " if ci else ""
    workload_separator = "--- | " if ci else ""
    lines.extend(["", f"| {workload_heading}Scenario | Transport | Store | c | Client | First event p50 | First event p95 | Completion p50 | Completion p95 |",
                  f"| {workload_separator}--- | --- | --- | ---: | --- | --- | --- | --- | --- |"])
    for row in streaming:
        lines.append(comparison_coordinate(row) + " | ".join(comparison_pair(row["modes"], field, 4) for field in fields) + " |")
    append_collapsible_end(lines)


def format_error_summary(results: list[dict[str, object]]) -> str:
    error_rows = [result for result in results if result_error_count(result) > 0]
    total_errors = sum(result_error_count(result) for result in error_rows)
    lines = [f"performance scenarios reported {total_errors} operation errors across {len(error_rows)} rows"]
    for result in error_rows[:MAX_ERROR_ROWS_TO_PRINT]:
        lines.append(
            "- "
            f"scenario={result.get('scenario')} "
            f"driver_type={result.get('driver_type')} "
            f"transport_path={result.get('transport_path')} "
            f"transport={result.get('transport')} "
            f"client={result.get('client_execution_mode', 'unknown')} "
            f"server={result.get('server_execution_mode', 'unknown')} "
            f"store={result.get('store_backend')} "
            f"concurrency={result.get('concurrency')} "
            f"success={result.get('success')} "
            f"errors={result.get('errors')}"
        )
    if len(error_rows) > MAX_ERROR_ROWS_TO_PRINT:
        lines.append(f"- ... {len(error_rows) - MAX_ERROR_ROWS_TO_PRINT} additional error rows omitted")
    return "\n".join(lines)


def run_with_progress(label: str, runner: Callable[[], list[dict[str, object]]], transport: str, store_backend: str, concurrency: int, requests: int) -> list[dict[str, object]]:
    log_progress(f"start {label} transport={transport} store={store_backend} concurrency={concurrency} requests={requests}")
    started = time.monotonic()
    results = runner()
    elapsed = time.monotonic() - started
    errors = sum(result_error_count(result) for result in results)
    log_progress(
        f"done  {label} transport={transport} store={store_backend} concurrency={concurrency} "
        f"rows={len(results)} errors={errors} elapsed={elapsed:.2f}s"
    )
    return results


def fd_capacity(concurrency: int, transport: str, shard_size: int) -> tuple[int | None, int]:
    sockets = concurrency if transport != "grpc" else math.ceil(concurrency / shard_size)
    required = sockets + 128
    target = 2 * sockets + 128
    if resource is None or not hasattr(resource, "RLIMIT_NOFILE"):
        return None, required
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    if soft != resource.RLIM_INFINITY and soft < target:
        available = target if hard == resource.RLIM_INFINITY else min(target, hard)
        try:
            resource.setrlimit(resource.RLIMIT_NOFILE, (available, hard))
        except (ValueError, OSError):
            pass
        soft, _ = resource.getrlimit(resource.RLIMIT_NOFILE)
    return (None if soft == resource.RLIM_INFINITY else soft), required


def resource_event_counts() -> dict[str, int]:
    events = {}
    for filename, key in (("memory.events", "oom_kill"), ("pids.events", "max")):
        try:
            values = dict(line.split() for line in (Path("/sys/fs/cgroup") / filename).read_text().splitlines())
            events[filename] = int(values[key])
        except (OSError, KeyError, ValueError):
            continue
    return events


def scalability_signals(row: dict[str, object], resource_exhausted: bool) -> list[str]:
    signals = []
    warmup = row.get("warmup_error_breakdown", {})
    server_exhausted = row.get("server_resource_errors") or row.get("server_resource_log") or warmup.get(
        "server_resource_errors")
    if resource_exhausted or row.get("resource_errors") or server_exhausted or warmup.get("resource_errors"):
        signals.append("resource_exhaustion")
    if server_exhausted:
        signals.append("server_resource_exhaustion")
    if row.get("host_resource_events") or row.get("fd_preflight_failed"):
        signals.append("host_resource_limit")
    if row.get("overload_errors"):
        signals.append("graceful_overload")
    if warmup.get("overload_errors"):
        signals.append("warmup_graceful_overload")
    if row.get("client_errors"):
        signals.append("client_submission_failure")
    if row.get("failure") or row.get("fixture_failed"):
        signals.append("coordinate_failed")
    if row.get("request_limit_reached"):
        signals.append("request_budget_exhausted")
    if row.get("deadline_errors"):
        signals.append("deadline_exceeded")
    if row.get("other_errors"):
        signals.append("other_request_errors")
    if row.get("warmup_errors"):
        signals.append("warmup_errors")
    minimum_concurrency = int(row["concurrency"]) * SCALABILITY_MIN_UTILIZATION
    if row["operations"] and float(row.get("mean_outstanding_requests", 0)) < minimum_concurrency:
        signals.append("concurrency_shortfall")
    if row["operations"] and row["scenario"] == SCALABILITY_SUBSCRIPTIONS and float(
            row.get("mean_established_subscriptions", 0)) < minimum_concurrency:
        signals.append("subscription_shortfall")
    if not row.get("completed_in_window") and not row.get("failure"):
        signals.append("no_successful_completions_in_window")
    return signals


def verify_scalability_payload(payload: list[dict[str, object]], coordinate: dict[str, object]) -> dict[str, object]:
    fields = ("scenario", "transport", "store_backend", "concurrency", "transport_path",
              "client_execution_mode", "configured_requests", "configured_duration_seconds")
    if len(payload) != 1 or not isinstance(payload[0], dict) or any(
            payload[0].get(key) != coordinate[key] for key in fields):
        raise ValueError("wire driver returned an invalid scalability coordinate")
    row = payload[0]
    error_fields = SCALABILITY_ERROR_FIELDS
    count_fields = ("operations", "success", "errors", "completed_in_window", "peak_outstanding_requests", *error_fields)
    if any(type(row.get(field)) is not int or row[field] < 0 for field in count_fields):
        raise ValueError("wire driver returned invalid scalability counts")
    if (row["operations"] != row["success"] + row["errors"] or row["errors"] != sum(row[key] for key in error_fields)
            or row["completed_in_window"] > row["success"]):
        raise ValueError("wire driver returned inconsistent scalability counts")
    return row


def read_scalability_observations(path: Path) -> dict[str, object]:
    if not path.exists():
        return {}
    log = path.read_text(encoding="utf-8", errors="replace")
    matches = SCALABILITY_ADMISSION_PATTERN.findall(log)
    observations = {}
    if matches:
        measured, warmup = matches[-1]
        observations.update(server_admitted_requests=int(measured), server_admitted_warmup_requests=int(warmup))
    lowered = log.lower()
    if any(marker in lowered for marker in SCALABILITY_RESOURCE_MESSAGES):
        observations["server_resource_log"] = True
    return observations


def run_scalability_coordinate(config: RunnerConfig, wire_driver: Path, transport: str, concurrency: int,
                              scenario: str, repetition: int) -> dict[str, object]:
    settings = config.scalability
    assert settings is not None
    resources: dict[str, object] = {}
    fd_limit, fd_required = fd_capacity(concurrency, transport, settings.client_shard_size)
    row = {
        "operations": 0, "success": 0, "errors": 0, "throughput_ops_per_sec": 0.0,
        "latency_ms": dict.fromkeys(("p50", "p90", "p95", "p99", "max"), 0.0),
    }
    coordinate = {
        "scenario": scenario, "transport": transport, "store_backend": "inmemory", "concurrency": concurrency,
        "client_execution_mode": "async", "server_execution_mode": config.server_mode, "repetition": repetition,
        "configured_requests": config.requests, "configured_duration_seconds": config.duration_seconds,
        "stream_hold_ms": config.stream_hold_ms, "transport_path": WIRE_TRANSPORT_PATHS[transport],
        "driver_type": "wire_tck_sut", "fd_soft_limit": fd_limit, "fd_required": fd_required,
        **asdict(settings),
        "client_coordinators": settings.coordinators_for(scenario, transport, concurrency),
    }
    sut = None
    before = resource_event_counts()
    resource_exhausted = fd_limit is not None and fd_limit < fd_required
    if resource_exhausted:
        row["fd_preflight_failed"] = True
        row["failure"] = f"file descriptor limit {fd_limit} is below required {fd_required}"
    else:
        try:
            sut = SutProcess(config, "inmemory", find_available_sut_port(), transport, concurrency,
                             DEFAULT_POSTGRES_POOL_SIZE, env_overrides=settings.sut_environment(scenario))
            with sut:
                command = wire_command(config, wire_driver, transport, "inmemory", concurrency, sut, scenario)
                payload = run_command_json(
                    place_command(command, config, "client"), config.wire_driver_timeout_seconds,
                    f"scalability {config.server_mode}/{transport}/{scenario}/c{concurrency}", sut.log_path,
                    health_check=lambda: sut.check_running(scenario), server_pid=sut.process.pid, resources=resources,
                )
                row.update(verify_scalability_payload(payload, coordinate))
        except (ValueError, OSError) as exc:
            row["failure"] = str(exc)
    after = resource_event_counts()
    events = {k: after.get(k, v) - v for k, v in before.items() if after.get(k, v) > v}
    if events:
        row["host_resource_events"] = events
    row.update(coordinate, **resources)
    if sut is not None:
        row.update(read_scalability_observations(sut.log_path))
        row.update(sut_log=str(sut.log_path), executor_mode=sut.executor_mode)
    resource_exhausted |= bool(events or row.get("server_resource_log") or
                               any(marker in str(row.get("failure", "")).lower()
                                   for marker in SCALABILITY_RESOURCE_MESSAGES))
    signals = scalability_signals(row, resource_exhausted)
    if row.get("fixture_failed"):
        row["failure"] = "wire driver could not seed the task fixture"
    row["scalability_status"] = "incomplete" if signals or row["errors"] else "ok"
    row["scalability_signals"] = signals
    return row


def process_cpu_utilization(config: RunnerConfig, row: dict[str, object], side: str) -> float | None:
    cpus = cpu_assignment(config, side)
    elapsed = row.get("resource_window_seconds")
    used = row.get(f"{side}_cpu_seconds")
    if not cpus or not elapsed or used is None:
        return None
    capacity = len(cpus)
    quota = cpu_quota()
    if quota and not quota.startswith("max"):
        budget, period = map(int, quota.split())
        capacity = min(capacity, budget / period)
    return float(used) / (float(elapsed) * capacity)


def mark_scalability_bottlenecks(config: RunnerConfig, results: list[dict[str, object]]) -> None:
    groups: dict[tuple, list[dict[str, object]]] = {}
    for row in results:
        key = tuple(row[name] for name in ("scenario", "transport", "server_execution_mode", "repetition"))
        groups.setdefault(key, []).append(row)
    for series in groups.values():
        previous = None
        for row in sorted(series, key=lambda item: int(item["concurrency"])):
            client = process_cpu_utilization(config, row, "client")
            server = process_cpu_utilization(config, row, "server")
            signals = row["scalability_signals"]
            if "concurrency_shortfall" in signals:
                if client is not None and client >= SCALABILITY_MIN_UTILIZATION:
                    signals.append("client_bottleneck")
                if server is not None and server >= SCALABILITY_MIN_UTILIZATION:
                    signals.append("server_saturation")
            if previous is not None and row["scalability_status"] == "ok" and row["scenario"] != SCALABILITY_SUBSCRIPTIONS:
                prior_latency = float(previous["latency_ms"]["p95"])
                latency = float(row["latency_ms"]["p95"])
                plateaus = (float(row["throughput_ops_per_sec"]) <=
                            float(previous["throughput_ops_per_sec"]) * SCALABILITY_MAX_RATE_GROWTH)
                if plateaus and prior_latency > 0 and latency >= prior_latency * SCALABILITY_MIN_LATENCY_GROWTH:
                    if client is not None and client >= SCALABILITY_MIN_UTILIZATION:
                        signals.append("client_bottleneck")
                    if server is not None and server >= SCALABILITY_MIN_UTILIZATION:
                        signals.append("server_saturation")
                    if client is None or server is None or not any(
                            hint in signals for hint in ("client_bottleneck", "server_saturation")):
                        signals.append("throughput_plateau")
            previous = row if row["scalability_status"] == "ok" else None


def collect_scalability_results(config: RunnerConfig, wire: Path) -> list[dict[str, object]]:
    results = []
    for transport in config.transports:
        for scenario in config.scenarios or ():
            for concurrency in config.concurrency_levels:
                for repetition in range(1, config.repetitions + 1):
                    modes = config.server_modes if repetition % 2 else tuple(reversed(config.server_modes))
                    for mode in modes:
                        name = f"{mode}/{transport}/{scenario}/c{concurrency} repetition={repetition}"
                        log_progress(f"start scalability {name}")
                        row = run_scalability_coordinate(replace(config, server_mode=mode), wire, transport,
                                                         concurrency, scenario, repetition)
                        results.append(row)
                        log_progress(f"done  scalability {name} status={row['scalability_status']} "
                                     f"errors={row['errors']} warmup_errors={row.get('warmup_errors', 0)}")
                        if row.get("warmup_errors"):
                            log_progress(f"warmup errors {name} {json.dumps(row['warmup_error_breakdown'])}")
    mark_scalability_bottlenecks(config, results)
    return results


def run_scalability_profile(config: RunnerConfig) -> int:
    wire = ensure_executable(config, "A2A_PERF_WIRE_DRIVER", WIRE_DRIVER_NAME, "wire performance driver", refresh=True)
    ensure_executable(config, "A2A_PERF_SUT", SUT_NAME, "performance SUT", refresh=True)
    results = collect_scalability_results(config, wire)
    write_reports(results, config)
    incomplete = sum(row["scalability_status"] != "ok" for row in results)
    if incomplete:
        print(f"error: {incomplete}/{len(results)} scalability rows have failures or incomplete measurements",
              file=sys.stderr)
    return 2 if incomplete else 0


def collect_normal_results(config: RunnerConfig) -> tuple[list[dict[str, object]], str | None]:
    results = []
    log_workload_estimate(config)
    in_process_transport = config.transports[0]
    selected_in_process_scenarios = in_process_scenarios(config.scenarios)
    last_schema = None
    for store_backend in config.store_backends:
        pool_sizes = config.postgres_pool_sizes if store_backend == "postgres" else (DEFAULT_POSTGRES_POOL_SIZE,)
        for postgres_pool_size in pool_sizes:
            for concurrency in config.concurrency_levels:
                for repetition in range(1, config.repetitions + 1):
                    schema = None
                    if config.profile in POSTGRES_PROFILES:
                        profile_name = "write" if config.profile == POSTGRES_WRITE_PROFILE else "tail"
                        schema = (f"a2a_{profile_name}_p{postgres_pool_size}_c{concurrency}_"
                                  f"r{repetition}_{os.getpid()}")
                    run_results = []
                    if config.profile == POSTGRES_WRITE_PROFILE or selected_in_process_scenarios:
                        run_results = run_with_progress(
                            "in-process",
                            lambda schema=schema: (
                                run_profile_coordinate(
                                    config, in_process_transport, concurrency, postgres_pool_size,
                                    schema or "", repetition, config.scenarios or (),
                                ) if config.profile == POSTGRES_WRITE_PROFILE else
                                run_driver(config, in_process_transport, store_backend, concurrency,
                                           postgres_pool_size, selected_in_process_scenarios, schema)
                            ),
                            in_process_transport, store_backend, concurrency, config.requests,
                        )
                    if config.profile in POSTGRES_PROFILES or config.repetitions > 1:
                        for result in run_results:
                            result["repetition"] = repetition
                        last_schema = (f"{schema}_s{len(config.scenarios or ()) - 1}"
                                       if config.profile == POSTGRES_WRITE_PROFILE else schema)
                    results.extend(run_results)
    if config.profile not in POSTGRES_PROFILES:
        for transport in config.transports:
            for store_backend in config.store_backends:
                pool_sizes = config.postgres_pool_sizes if store_backend == "postgres" else (DEFAULT_POSTGRES_POOL_SIZE,)
                for postgres_pool_size in pool_sizes:
                    for concurrency in config.concurrency_levels:
                        for repetition in range(1, config.repetitions + 1):
                            # Alternate order to reduce first/second-run bias.
                            modes = config.server_modes if repetition % 2 else tuple(reversed(config.server_modes))
                            for mode in modes:
                                mode_config = replace(config, server_mode=mode)
                                rows = run_with_progress(
                                    f"wire server={mode} repetition={repetition}" if "async" in config.server_modes else "wire",
                                    lambda: run_wire_driver(
                                        mode_config, transport, store_backend, concurrency, postgres_pool_size,
                                        find_available_sut_port()
                                    ),
                                    transport, store_backend, concurrency, config.requests,
                                )
                                for row in rows:
                                    if config.repetitions > 1:
                                        row["repetition"] = repetition
                                results.extend(rows)
    for row in results:
        row.setdefault("client_execution_mode", "n/a" if row["transport_path"] == "in_process" else "sync")
        row.setdefault("server_execution_mode", "in_process" if row["transport_path"] == "in_process" else "sync")
        row.setdefault("executor_mode", "synchronous")
    results.sort(key=lambda result: (str(result["scenario"]), str(result["store_backend"]), str(result["driver_type"]), str(result["transport_path"]), str(result["transport"]), int(result["concurrency"]), int(result.get("postgres_pool_size") or 0), int(result.get("repetition", 0))))
    return results, last_schema


def validate_normal_results(config: RunnerConfig, results: list[dict[str, object]]) -> None:
    if any(result_error_count(result) > 0 for result in results):
        raise ValueError(format_error_summary(results))
    if "async" in config.server_modes:
        invalid = [row for row in results if row["transport_path"] != "in_process" and not valid_comparison_result(row)]
        comparisons = sync_async_comparisons(results, config.repetitions)
        incomplete = any(not data["valid"] for row in comparisons for data in row["modes"].values())
        expected_async = expected_wire_rows(config, "async")
        actual_async = sum(row.get("server_execution_mode") == "async" for row in results)
        expected_sync = expected_wire_rows(config, "sync")
        actual_sync = sum(row.get("server_execution_mode") == "sync" for row in results)
        if invalid or incomplete or actual_async != expected_async or actual_sync != expected_sync:
            raise ValueError(f"performance comparison has {len(invalid)} invalid rows; "
                             f"sync rows {actual_sync}/{expected_sync}, async rows {actual_async}/{expected_async}")


def ci_workloads(config: RunnerConfig) -> tuple[tuple[str, RunnerConfig], ...]:
    baseline = replace(
        config, profile=None, requests=1000, concurrency_levels=(1, 16, 64, 256), warmup_seconds=0.1,
        duration_seconds=0, repetitions=1, scenarios=None, postgres_pool_sizes=(64,),
        server_modes=SERVER_MODES, client_modes=("sync",), stream_hold_ms=0, http_pending_limit=512,
    )
    comparison = replace(baseline, store_backends=("inmemory",), concurrency_levels=(1, 64),
                         warmup_seconds=0.25, client_modes=SERVER_MODES, http_pending_limit=None)
    sustained = replace(comparison, requests=1_000_000, duration_seconds=3, stream_hold_ms=100,
                        scenarios=("GetTask_ExistingTask", "ListTasks_WithPagination", "SendStreamingMessage_FiniteStream",
                                   "IdleStream_ClientCancellationLatency"))
    task_creation = replace(comparison, requests=2000, scenarios=(TASK_CREATION_SCENARIO,))
    concurrency = max(CI_SCALABILITY_CONCURRENCY_LEVELS)
    capacity = concurrency * 2
    scalability = replace(baseline, profile=SCALABILITY_PROFILE, store_backends=("inmemory",), requests=0,
                          concurrency_levels=CI_SCALABILITY_CONCURRENCY_LEVELS, warmup_seconds=DEFAULT_WARMUP_SECONDS,
                          duration_seconds=SCALABILITY_DEFAULT_DURATION, scenarios=SCALABILITY_SCENARIOS,
                          wire_driver_timeout_seconds=90, client_modes=("async",), client_mode="async",
                          stream_hold_ms=SCALABILITY_DEFAULT_HOLD_MS, http_pending_limit=None,
                          scalability=ScalabilitySettings(capacity, capacity, capacity,
                                                          SCALABILITY_PENDING_SLOTS_PER_LANE * concurrency,
                                                          SCALABILITY_DEFAULT_SHARD_SIZE, SCALABILITY_DEFAULT_SUSPENDED_MS))
    return ((CI_BASELINE_WORKLOAD, baseline), ("sustained", sustained), ("task-creation", task_creation),
            (SCALABILITY_PROFILE, scalability))


def prepare_comparison_executables(config: RunnerConfig) -> Path:
    ensure_executable(config, "A2A_PERF_DRIVER", DRIVER_NAME, DRIVER_NAME, refresh=True)
    ensure_executable(config, "A2A_PERF_SUT", SUT_NAME, SUT_NAME, refresh=True)
    return ensure_executable(config, "A2A_PERF_WIRE_DRIVER", WIRE_DRIVER_NAME, WIRE_DRIVER_NAME, refresh=True)


def validate_ci_scalability_results(config: RunnerConfig, rows: list[dict[str, object]]) -> None:
    expected = set(product(config.transports, config.scenarios or (), config.server_modes, config.concurrency_levels))
    actual = {(row["transport"], row["scenario"], row["server_execution_mode"], row["concurrency"]) for row in rows}
    if actual != expected or len(rows) != len(expected):
        levels = ", ".join(f"C{level}" for level in config.concurrency_levels)
        raise ValueError(f"scalability must record every coordinate exactly once at {levels}")
    completed_levels = {row["concurrency"] for row in rows if row.get("completed_in_window", 0) > 0}
    if missing := set(config.concurrency_levels) - completed_levels:
        levels = ", ".join(f"C{level}" for level in sorted(missing))
        raise ValueError(f"scalability recorded no successful operation completions at {levels}")


def run_ci_profile(config: RunnerConfig) -> int:
    if subscription_diagnostics_requested():
        raise ValueError("the CI matrix requires subscription diagnostics disabled")
    config = replace(config, server_modes=SERVER_MODES, client_modes=SERVER_MODES, repetitions=1)
    wire = prepare_comparison_executables(config)
    results = []
    errors = []
    for name, workload in ci_workloads(config):
        log_progress(f"start CI workload {name}")
        workload = replace(workload, report_dir=config.report_dir / "logs" / name)
        try:
            rows = (collect_scalability_results(workload, wire) if workload.scalability is not None
                    else collect_normal_results(workload)[0])
            results.extend(dict(row, workload=name) for row in rows)
            if workload.scalability is not None:
                validate_ci_scalability_results(workload, rows)
            else:
                validate_normal_results(workload, rows)
        except ValueError as exc:
            errors.append(f"{name}: {exc}")
    write_reports(results, config, workload_errors=errors)
    for error in errors:
        print(f"error: {error}", file=sys.stderr)
    return 2 if errors else 0


def main(argv: list[str]) -> int:
    try:
        config = parse_args(argv)
        if config.profile == CI_PROFILE:
            return run_ci_profile(config)
        if config.scalability is not None:
            return run_scalability_profile(config)
        validate_runnable_plan(config)
        if "async" in config.server_modes:
            prepare_comparison_executables(config)
        results, last_schema = collect_normal_results(config)
        aggregates = None
        query_plans = None
        if config.profile in POSTGRES_PROFILES:
            errors = sum(result_error_count(result) for result in results)
            expected_rows = postgres_tail_expected_rows(config)
            if len(results) != expected_rows or errors:
                raise ValueError(
                    f"postgres-tail produced {len(results)}/{expected_rows} rows and {errors} errors"
                )
            aggregates = median_aggregates(results, config.repetitions)
            dsn = os.environ.get("A2A_TEST_POSTGRES_DSN", "")
            if not dsn or last_schema is None:
                raise ValueError("A2A_TEST_POSTGRES_DSN must be set for postgres-tail")
            query_plans = explain_postgres_queries(dsn, last_schema, config.push_config_fanout)
        write_reports(results, config, aggregates, query_plans)
        validate_normal_results(config, results)
        return 0
    except ValueError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
