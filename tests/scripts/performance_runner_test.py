#!/usr/bin/env python3
import csv
import importlib.util
import io
import json
import os
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import unittest
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from unittest import mock
from pathlib import Path
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[2]
RUNNER = ROOT / "scripts" / "run_performance_tests.sh"
RUNNER_MODULE = ROOT / "scripts" / "performance_runner.py"
TASK_CREATION_SCENARIO = "SendMessage_CreateTask"
COMPARISON_MODES = ("sync", "async")
COMPARISON_REQUESTS = 8
TASK_CREATION_SEND_PATH = "/a2a/message:send"
DIAGNOSTICS_RESET_PATH = "/_a2a/performance/reset-subscription-diagnostics"
TASK_CREATION_MESSAGE_PREFIX = "wire-create"
TASK_CREATION_WARMUP_PREFIX = "wire-warmup-create"


def load_runner_module():
    spec = importlib.util.spec_from_file_location("performance_runner", RUNNER_MODULE)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


class PerformanceRunnerTest(unittest.TestCase):
    def test_postgres_write_reports_single_scenario_driver_resources(self):
        runner = load_runner_module()
        with mock.patch.dict(os.environ, {}, clear=True):
            config = runner.parse_args(["--profile", "postgres-write"])
        result = self.make_result("postgres", 4, "in_process", "grpc", 16, 10, 2)

        def run_command(*args, resources, **kwargs):
            resources.update(client_cpu_seconds=2.5, client_peak_threads=17, resource_window_seconds=3.0)
            return [result]

        with mock.patch.object(runner, "ensure_driver", return_value=Path("driver")), \
             mock.patch.object(runner, "run_command_json", side_effect=run_command):
            rows = runner.run_driver(config, "grpc", "postgres", 16, 4, ("PushConfig_Create",))
        self.assertEqual(2.5, rows[0]["driver_cpu_seconds"])
        self.assertEqual(17, rows[0]["driver_peak_threads"])
        self.assertEqual(3.0, rows[0]["driver_resource_window_seconds"])
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "results.csv"
            runner.write_csv(rows, path)
            with path.open(newline="") as report:
                row = next(csv.DictReader(report))
        self.assertEqual("2.5", row["driver_cpu_seconds"])
        self.assertEqual("", row["driver_peak_rss_kib"])

    def test_ci_profile_combines_workloads_and_scalability_levels_in_one_report(self):
        runner = load_runner_module()
        legacy = self.make_result("inmemory", None, "wire_grpc", "grpc", 1, 10, 2)
        legacy.update(scenario="GetTask_ExistingTask", client_execution_mode="sync", configured_requests=10,
                      configured_duration_seconds=0)
        pair = [dict(legacy, server_execution_mode=mode) for mode in COMPARISON_MODES]

        def scalability_results(config, _wire):
            return [dict(row, scenario=scenario, concurrency=concurrency, client_execution_mode="async",
                         scalability_status="incomplete",
                         scalability_signals=["concurrency_shortfall"], repetition=1, completed_in_window=5)
                    for concurrency in config.concurrency_levels for scenario in config.scenarios for row in pair]

        with tempfile.TemporaryDirectory() as directory, mock.patch.dict(os.environ, {}, clear=True), \
             mock.patch.object(runner, "prepare_comparison_executables", return_value=Path("driver")) as prepare, \
             mock.patch.object(runner, "collect_normal_results", return_value=(pair, None)) as normal, \
             mock.patch.object(runner, "validate_normal_results"), \
             mock.patch.object(runner, "collect_scalability_results", side_effect=scalability_results):
            self.assertEqual(0, runner.main(["--profile", "ci", "--transports", "grpc", "--report-dir", directory]))
            prepare.assert_called_once()
            self.assertEqual([(1, 16, 64, 256), (1, 64), (1, 64)],
                             [call.args[0].concurrency_levels for call in normal.call_args_list])
            report_dir = Path(directory)
            self.assertEqual({"results.json", "results.csv", "summary.md"}, {p.name for p in report_dir.iterdir()})
            result = json.loads((report_dir / "results.json").read_text())
            summary = (report_dir / "summary.md").read_text()
            with (report_dir / "results.csv").open() as csv_file:
                csv_workloads = {row["workload"] for row in csv.DictReader(csv_file)}

        self.assertEqual({"baseline", "sustained", "task-creation", "scalability"}, csv_workloads)
        self.assertEqual(22, len(result["results"]))
        self.assertEqual(9, len(result["sync_async_comparisons"]))
        self.assertEqual(1, summary.count("# A2A performance test summary"))
        self.assertEqual(1, summary.count("## Sync / async server comparison"))
        self.assertRegex(summary, r"\| scalability \| C1024, C2048 \| 16 \| \d+ \| \d+ \| 0 \| 16 \|")
        for concurrency in (1024, 2048):
            self.assertIn(f"| scalability | GetTask_ExistingTask | grpc | inmemory | {concurrency} | async | n/a | n/a | n/a |",
                          summary)

    def test_ci_profile_requires_a_complete_set_of_scalability_coordinates(self):
        runner = load_runner_module()
        config = runner.parse_args(["--profile", "ci", "--transports", "grpc"])
        scalability = dict(runner.ci_workloads(config))[runner.SCALABILITY_PROFILE]
        self.assertEqual(scalability.concurrency_levels, (1024, 2048))
        self.assertEqual(scalability.scalability.dispatcher_admission_limit, 4096)
        self.assertEqual(scalability.scalability.dispatcher_pending_limit, 8192)
        rows = [dict(transport="grpc", scenario=scenario, server_execution_mode=mode, concurrency=concurrency)
                for concurrency in (1024, 2048) for scenario in scalability.scenarios for mode in COMPARISON_MODES]
        with self.assertRaisesRegex(ValueError, "every coordinate exactly once at C1024, C2048"):
            runner.validate_ci_scalability_results(scalability, rows[:-1] + rows[:1])
        with self.assertRaisesRegex(ValueError, "no successful operation completions at C1024, C2048"):
            runner.validate_ci_scalability_results(scalability, rows)
        for row in rows:
            row["completed_in_window"] = int(row["concurrency"] == 1024)
        with self.assertRaisesRegex(ValueError, "no successful operation completions at C2048"):
            runner.validate_ci_scalability_results(scalability, rows)
        rows[-1]["completed_in_window"] = 1
        runner.validate_ci_scalability_results(scalability, rows)

    def test_scalability_preserves_ninety_percent_concurrency_threshold(self):
        runner = load_runner_module()
        for concurrency in (1024, 2048):
            with self.subTest(concurrency=concurrency):
                row = dict(scenario="GetTask_ExistingTask", concurrency=concurrency, operations=concurrency,
                           completed_in_window=concurrency, mean_outstanding_requests=concurrency * 0.9)
                self.assertEqual([], runner.scalability_signals(row, False))
                row["mean_outstanding_requests"] -= 0.01
                self.assertEqual(["concurrency_shortfall"], runner.scalability_signals(row, False))

    def test_scalability_profile_uses_duration_and_capacity_headroom(self):
        runner = load_runner_module()
        with mock.patch.dict(os.environ, {}, clear=True):
            config = runner.parse_args(["--profile", "scalability"])
            self.assertEqual(config.concurrency_levels, (256, 512, 1024, 2048, 4096, 8192))
            self.assertEqual(config.server_modes, ("sync", "async"))
            self.assertEqual(config.client_modes, ("async",))
            self.assertEqual(config.requests, 0)
            self.assertEqual(config.scalability.http_connection_limit, 16384)
            self.assertEqual(config.scalability.dispatcher_pending_limit, 32768)
            self.assertEqual(config.scalability.coordinators_for(runner.SCALABILITY_FINITE_STREAM, "http_json", 2048), 2)
            self.assertEqual(config.scalability.coordinators_for(runner.SCALABILITY_FINITE_STREAM, "grpc", 2048), 1)
            self.assertEqual(config.scalability.coordinators_for(runner.SCALABILITY_SUBSCRIPTIONS, "http_json", 2048), 1)
            self.assertEqual(config.scalability.coordinators_for(runner.SCALABILITY_GET_TASK, "grpc", 512), 1)
            self.assertEqual(config.scalability.coordinators_for(runner.SCALABILITY_GET_TASK, "grpc", 1024), 2)
            self.assertEqual(config.scalability.coordinators_for(runner.SCALABILITY_GET_TASK, "grpc", 2048), 2)
            self.assertEqual(config.scalability.coordinators_for(runner.SCALABILITY_SUSPENDED, "grpc", 2048), 1)
            self.assertEqual(config.scalability.coordinators_for(runner.SCALABILITY_GET_TASK, "http_json", 2048), 1)
            self.assertGreater(config.duration_seconds, 0)
            with self.assertRaisesRegex(ValueError, "at least the largest concurrency"):
                runner.parse_args(["--profile", "scalability", "--requests", "1000"])

    def test_scalability_explicit_coordinators_override_the_default(self):
        runner = load_runner_module()
        config = runner.parse_args(["--profile", "scalability", "--client-coordinators", "1"])
        self.assertEqual(config.scalability.coordinators_for(runner.SCALABILITY_GET_TASK, "grpc", 2048), 1)

    def test_scalability_preserves_failed_coordinate(self):
        runner = load_runner_module()
        config = runner.parse_args(["--profile", "scalability", "--concurrency", "256"])
        with mock.patch.object(runner, "fd_capacity", return_value=(512, 640)), \
             mock.patch.object(runner, "SutProcess") as sut:
            row = runner.run_scalability_coordinate(config, Path("driver"), "http_json", 256,
                                                    runner.SCALABILITY_SUSPENDED, 1)
        sut.assert_not_called()
        self.assertEqual(row["scalability_status"], "incomplete")
        self.assertIn("resource_exhaustion", row["scalability_signals"])
        self.assertIn("file descriptor limit", row["failure"])
        self.assertEqual(row["operations"], 0)
        self.assertFalse(runner.valid_comparison_result(row))

    @unittest.skipUnless(os.name == "posix", "requires POSIX descriptor limits")
    def test_scalability_raises_descriptor_limit_for_http(self):
        runner = load_runner_module()
        with mock.patch.object(runner.resource, "getrlimit", side_effect=[(1024, 16384), (8320, 16384)]), \
             mock.patch.object(runner.resource, "setrlimit") as raise_limit:
            self.assertEqual(runner.fd_capacity(4096, "http_json", 64), (8320, 4224))
        raise_limit.assert_called_once_with(runner.resource.RLIMIT_NOFILE, (8320, 16384))

    @unittest.skipUnless(os.name == "posix", "requires POSIX descriptor limits")
    def test_scalability_uses_available_headroom_at_c8192(self):
        runner = load_runner_module()
        with mock.patch.object(runner.resource, "getrlimit", side_effect=[(1024, 16384), (16384, 16384)]), \
             mock.patch.object(runner.resource, "setrlimit") as raise_limit:
            self.assertEqual(runner.fd_capacity(8192, "http_json", 64), (16384, 8320))
        raise_limit.assert_called_once_with(runner.resource.RLIMIT_NOFILE, (16384, 16384))

    def test_scalability_server_exhaustion_and_overload_are_distinct(self):
        runner = load_runner_module()
        row = dict(scenario=runner.SCALABILITY_SUSPENDED, concurrency=4, operations=4, completed_in_window=2,
                   mean_outstanding_requests=4.0, server_resource_errors=1)
        self.assertIn("server_resource_exhaustion", runner.scalability_signals(row, False))
        self.assertNotIn("graceful_overload", runner.scalability_signals(row, False))
        row.update(server_resource_errors=0, overload_errors=1)
        self.assertIn("graceful_overload", runner.scalability_signals(row, False))
        self.assertNotIn("resource_exhaustion", runner.scalability_signals(row, False))

    def test_scalability_attributes_plateau_and_client_shortfall(self):
        runner = load_runner_module()
        config = runner.parse_args(["--profile", "scalability"])
        coordinate = {"scenario": runner.SCALABILITY_SUSPENDED, "transport": "grpc", "server_execution_mode": "sync",
                      "repetition": 1, "scalability_status": "ok", "resource_window_seconds": 10.0}
        rows = [
            dict(coordinate, concurrency=256, throughput_ops_per_sec=100, latency_ms={"p95": 10},
                 server_cpu_seconds=5, client_cpu_seconds=4, scalability_signals=[]),
            dict(coordinate, concurrency=512, throughput_ops_per_sec=104, latency_ms={"p95": 20},
                 server_cpu_seconds=10, client_cpu_seconds=4, scalability_signals=[]),
            dict(coordinate, concurrency=1024, throughput_ops_per_sec=106, latency_ms={"p95": 28},
                 server_cpu_seconds=10, client_cpu_seconds=10, scalability_status="incomplete",
                 scalability_signals=["concurrency_shortfall"]),
        ]
        with mock.patch.object(runner, "cpu_assignment", return_value=(0,)), \
             mock.patch.object(runner, "cpu_quota", return_value="max 100000"):
            runner.mark_scalability_bottlenecks(config, rows)
        self.assertEqual(rows[1]["scalability_signals"], ["server_saturation"])
        self.assertEqual(rows[2]["scalability_signals"],
                         ["concurrency_shortfall", "client_bottleneck", "server_saturation"])

    def test_scalability_continues_after_server_startup_failure(self):
        runner = load_runner_module()
        config = runner.parse_args(["--profile", "scalability", "--transports", "grpc", "--concurrency", "256",
                                    "--scenarios", runner.SCALABILITY_SUSPENDED])
        with mock.patch.object(runner, "fd_capacity", return_value=(4096, 640)), \
             mock.patch.object(runner, "SutProcess", side_effect=ValueError("server startup failed")), \
             mock.patch.object(runner, "ensure_executable", return_value=Path("driver")), \
             mock.patch.object(runner, "write_reports") as reports:
            status = runner.run_scalability_profile(config)
        self.assertEqual(status, 2)
        rows = reports.call_args.args[0]
        self.assertEqual([row["server_execution_mode"] for row in rows], ["sync", "async"])
        self.assertTrue(all("coordinate_failed" in row["scalability_signals"] for row in rows))

    @unittest.skipUnless(os.environ.get("A2A_PERF_TEST_ASIO") == "1", "requires Asio performance build")
    def test_scalability_wire_holds_subscriptions_and_reports_capacity(self):
        runner = load_runner_module()
        scenarios = (runner.SCALABILITY_SUSPENDED, runner.SCALABILITY_SUBSCRIPTIONS)
        with tempfile.TemporaryDirectory() as directory:
            subprocess.run([str(RUNNER), "--profile", "scalability", "--transports", "http_json",
                            "--scenarios", ",".join(scenarios), "--concurrency", "4", "--duration-seconds", "0.8",
                            "--warmup-seconds", "0.1", "--stream-hold-ms", "100", "--client-coordinators", "2",
                            "--report-dir", directory],
                           cwd=ROOT, check=True, capture_output=True, text=True)
            results = json.loads((Path(directory) / "results.json").read_text())["results"]
            with (Path(directory) / "results.csv").open() as csv_file:
                csv_rows = list(csv.DictReader(csv_file))
            self.assertEqual(len(csv_rows), 4)
        self.assertEqual({(row["scenario"], row["server_execution_mode"]) for row in results},
                         {(scenario, mode) for scenario in scenarios for mode in COMPARISON_MODES})
        for row in results:
            self.assertEqual(row["client_execution_mode"], "async")
            self.assertEqual(row["client_coordinators"], 2)
            self.assertEqual(row["peak_outstanding_requests"], 4)
            self.assertGreater(row["mean_outstanding_requests"], 3.6)
            self.assertGreater(row["completed_in_window"], 0)
            self.assertEqual(row["server_admitted_requests"], row["operations"])
            self.assertEqual(row["server_admitted_warmup_requests"], row["warmup_operations"])
            if row["scenario"] == runner.SCALABILITY_SUBSCRIPTIONS:
                self.assertEqual(row["operations"], 4)
                self.assertEqual(row["peak_established_subscriptions"], 4)
                self.assertEqual(row["warmup_scenario"], "GetTask_ExistingTask")
                self.assertGreater(row["mean_established_subscriptions"], 3.6)
                self.assertGreaterEqual(row["latency_ms"]["p50"], 100)
                self.assertGreater(row["first_event_latency_ms"]["p99"], 0)

    @unittest.skipUnless(os.environ.get("A2A_PERF_TEST_ASIO") == "1", "requires Asio performance build")
    def test_scalability_wire_counts_finite_stream_completions_in_window(self):
        with tempfile.TemporaryDirectory() as directory:
            run = subprocess.run([str(RUNNER), "--profile", "scalability", "--transports", "grpc",
                                  "--scenarios", "SendStreamingMessage_FiniteStream", "--concurrency", "4",
                                  "--client-coordinators", "2", "--duration-seconds", "0.3", "--warmup-seconds", "0",
                                  "--report-dir", directory],
                                 cwd=ROOT, capture_output=True, text=True)
            self.assertIn(run.returncode, (0, 2), run.stderr)
            results = json.loads((Path(directory) / "results.json").read_text())["results"]
        self.assertEqual({row["server_execution_mode"] for row in results}, set(COMPARISON_MODES))
        for row in results:
            self.assertEqual(row["operations"], row["success"])
            self.assertEqual(row["client_coordinators"], 2)
            self.assertEqual(row["server_admitted_requests"], row["operations"])
            self.assertGreater(row["completed_in_window"], 0)
            self.assertAlmostEqual(row["throughput_ops_per_sec"], row["completed_in_window"] / 0.3)
            self.assertGreater(row["stream_completion_latency_ms"]["p99"], 0)

    @unittest.skipUnless(os.environ.get("A2A_PERF_TEST_ASIO") == "1", "requires Asio performance build")
    def test_scalability_wire_keeps_overload_errors_for_both_modes(self):
        runner = load_runner_module()
        with tempfile.TemporaryDirectory() as directory:
            run = subprocess.run([str(RUNNER), "--profile", "scalability", "--transports", "http_json",
                                  "--scenarios", runner.SCALABILITY_SUSPENDED, "--concurrency", "4",
                                  "--http-pending-limit", "1", "--duration-seconds", "0.5", "--warmup-seconds", "0.2",
                                  "--report-dir", directory], cwd=ROOT, capture_output=True, text=True)
            self.assertEqual(run.returncode, 2, run.stderr)
            results = json.loads((Path(directory) / "results.json").read_text())["results"]
        self.assertEqual({row["server_execution_mode"] for row in results}, set(COMPARISON_MODES))
        for row in results:
            self.assertGreater(row["overload_errors"], 0)
            self.assertEqual(row["operations"], row["success"] + row["errors"])
            self.assertIn("graceful_overload", row["scalability_signals"])
            self.assertEqual(row["overload_errors"], row["operations"] - row["server_admitted_requests"])
            warmup = row["warmup_error_breakdown"]["overload_errors"]
            self.assertEqual(warmup["count"], row["warmup_errors"])
            self.assertGreater(warmup["count"], 0)
            self.assertEqual(warmup["samples"][0]["http_status"], 503)
            self.assertEqual(warmup["count"], sum(sample["count"] for sample in warmup["samples"]))

    @unittest.skipUnless(os.environ.get("A2A_PERF_TEST_ASIO") == "1", "requires Asio performance build")
    def test_scalability_keeps_grpc_pending_limit_warmup_status(self):
        runner = load_runner_module()
        with tempfile.TemporaryDirectory() as directory:
            run = subprocess.run([str(RUNNER), "--profile", "scalability", "--transports", "grpc",
                                  "--scenarios", runner.SCALABILITY_SUSPENDED, "--concurrency", "8",
                                  "--dispatcher-pending-limit", "1", "--duration-seconds", "0.2",
                                  "--warmup-seconds", "0.2", "--report-dir", directory],
                                 cwd=ROOT, capture_output=True, text=True)
            self.assertEqual(run.returncode, 2, run.stderr)
            results = json.loads((Path(directory) / "results.json").read_text())["results"]
        sync, asynchronous = sorted(results, key=lambda row: row["server_execution_mode"], reverse=True)
        self.assertEqual(sync["warmup_errors"], 0)
        warmup = asynchronous["warmup_error_breakdown"]["overload_errors"]
        self.assertGreater(warmup["count"], 0)
        self.assertEqual(warmup["count"], asynchronous["warmup_errors"])
        self.assertEqual(warmup["count"] + asynchronous["server_admitted_warmup_requests"],
                         asynchronous["warmup_operations"])
        self.assertEqual(warmup["samples"][0]["protocol_code"], "14")
        self.assertEqual(warmup["samples"][0]["message"], "Async dispatcher coroutine capacity exceeded")
        self.assertIn("graceful_overload", asynchronous["scalability_signals"])
        self.assertNotIn("server_resource_exhaustion", asynchronous["scalability_signals"])

    @unittest.skipUnless(os.environ.get("A2A_PERF_TEST_ASIO") == "1", "requires Asio performance SUT")
    def test_four_client_server_combinations_with_warmup(self):
        runner = load_runner_module()
        scenarios = (*runner.ASYNC_CLIENT_SCENARIOS, *runner.WIRE_OBSERVER_SCENARIOS)
        with tempfile.TemporaryDirectory() as directory:
            subprocess.run([str(RUNNER), "--server-modes", "sync,async", "--client-modes", "sync,async",
                            "--repetitions", "1", "--transports", "grpc,http_json,jsonrpc",
                            "--store-backends", "inmemory", "--scenarios", ",".join(scenarios),
                            "--requests", str(COMPARISON_REQUESTS), "--concurrency", "4", "--warmup-seconds", "0.01",
                            "--report-dir", directory], cwd=ROOT, check=True, capture_output=True, text=True)
            report = json.loads((Path(directory) / "results.json").read_text())
            wire = [row for row in report["results"] if row["transport_path"] != "in_process"]
            expected = {
                (scenario, transport, client, server)
                for transport in runner.TRANSPORTS
                for scenario in runner.wire_scenarios_for_transport(transport, scenarios)
                for client in (COMPARISON_MODES if scenario in runner.ASYNC_CLIENT_SCENARIOS else ("observer",))
                for server in COMPARISON_MODES
            }
            self.assertEqual(len(expected), len(wire))
            self.assertEqual(expected, {(row["scenario"], row["transport"], row["client_execution_mode"],
                                         row["server_execution_mode"]) for row in wire})
            self.assertTrue(any(row["scenario"] == TASK_CREATION_SCENARIO for row in wire))
            self.assertTrue(all(row["operations"] == row["success"] == COMPARISON_REQUESTS and row["errors"] == 0
                                for row in wire))
            comparisons = report["sync_async_comparisons"]
            expected_pairs = {(scenario, transport, client) for scenario, transport, client, _ in expected}
            self.assertEqual(len(expected_pairs), len(comparisons))
            self.assertEqual(expected_pairs, {(row["scenario"], row["transport"], row["client_execution_mode"])
                                              for row in comparisons})
            for row in comparisons:
                self.assertIsNotNone(row["throughput_ratio"])
                self.assertEqual(set(COMPARISON_MODES), set(row["modes"]))
                self.assertTrue(all(mode["valid"] for mode in row["modes"].values()))
            with (Path(directory) / "results.csv").open() as csv_file:
                csv_rows = list(csv.DictReader(csv_file))
            self.assertEqual(expected, {(row["scenario"], row["transport"], row["client_execution_mode"],
                                         row["server_execution_mode"]) for row in csv_rows
                                        if row["transport_path"] != "in_process"})
            summary = (Path(directory) / "summary.md").read_text()
            self.assertIn("| Client | Sync server ops/s |", summary)
            self.assertIn("Ops/s range sync / async", summary)
            for scenario, transport, client in expected_pairs:
                self.assertIn(f"| {scenario} | {transport} | inmemory | 4 | {client} |", summary)

    @unittest.skipUnless(os.environ.get("A2A_PERF_TEST_ASIO") == "1", "requires Asio performance build")
    def test_task_creation_checks_task_id_and_keeps_warmup_out_of_measurement(self):
        for mode in COMPARISON_MODES:
            with self.subTest(mode=mode, phase="warmup"):
                message_ids, result = self.run_task_creation_with_missing_id(mode, TASK_CREATION_WARMUP_PREFIX)
                self.assertCountEqual(self.task_creation_ids(TASK_CREATION_WARMUP_PREFIX, 2), message_ids)
                self.assertEqual((0, 0, 1), (result["operations"], result["success"], result["errors"]))
            with self.subTest(mode=mode, phase="measurement"):
                message_ids, result = self.run_task_creation_with_missing_id(mode, TASK_CREATION_MESSAGE_PREFIX)
                self.assertCountEqual(self.task_creation_ids(TASK_CREATION_WARMUP_PREFIX, 2), message_ids[:2])
                self.assertCountEqual(self.task_creation_ids(TASK_CREATION_MESSAGE_PREFIX, 3), message_ids[2:])
                self.assertEqual((3, 2, 1), (result["operations"], result["success"], result["errors"]))

    @staticmethod
    def task_creation_ids(prefix, count):
        return [f"{prefix}-{index}" for index in range(count)]

    def run_task_creation_with_missing_id(self, mode, failure_prefix):
        message_ids = []
        failed_message_id, = self.task_creation_ids(failure_prefix, 1)

        class TaskCreationHandler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def do_POST(self):
                if self.path == DIAGNOSTICS_RESET_PATH:
                    self.send_response(HTTPStatus.NO_CONTENT)
                    self.end_headers()
                    return
                if self.path != TASK_CREATION_SEND_PATH:
                    self.send_error(HTTPStatus.NOT_FOUND)
                    return
                request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                message_id = request["message"]["messageId"]
                message_ids.append(message_id)
                response = json.dumps({"task": {} if message_id == failed_message_id else {"id": message_id}}).encode()
                self.send_response(HTTPStatus.OK)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(response)))
                self.end_headers()
                self.wfile.write(response)

            def log_message(self, *_args):
                pass

        with ThreadingHTTPServer(("127.0.0.1", 0), TaskCreationHandler) as server:
            serving = threading.Thread(target=server.serve_forever)
            serving.start()
            try:
                completed = subprocess.run([
                    os.environ["A2A_PERF_WIRE_DRIVER"], "--port", str(server.server_port),
                    "--transport", "http_json", "--client-mode", mode, "--scenarios", TASK_CREATION_SCENARIO,
                    "--requests", "3", "--concurrency", "2", "--warmup-seconds", "0.01",
                ], check=True, capture_output=True, text=True, timeout=10)
            finally:
                server.shutdown()
                serving.join()
        result, = json.loads(completed.stdout)
        return message_ids, result

    def test_client_modes_preserve_streaming_and_postgres_coverage(self):
        runner = load_runner_module()
        with mock.patch.dict(os.environ, {}, clear=True):
            config = runner.parse_args(["--server-modes", "sync,async", "--client-modes", "sync,async"])
            self.assertEqual(("sync", "async"), runner.wire_client_modes(config, "GetTask_ExistingTask", "inmemory"))
            self.assertEqual(("sync",), runner.wire_client_modes(config, "GetTask_ExistingTask", "postgres"))
            self.assertEqual(("sync",), runner.wire_client_modes(config, "SendStreamingMessage_FiniteStream", "inmemory"))
            for args in (["--client-modes", "async"], ["--client-modes", "sync,async"],
                         ["--client-modes", "sync,sync"]):
                with self.subTest(args=args), self.assertRaises(ValueError):
                    runner.parse_args(args)

    @unittest.skipUnless(os.environ.get("A2A_PERF_TEST_ASIO") == "1", "requires Asio performance SUT")
    def test_held_subscriptions_keep_cancellation_latency_separate(self):
        with tempfile.TemporaryDirectory() as directory:
            subprocess.run([str(RUNNER), "--server-modes", "sync,async", "--repetitions", "1",
                            "--transports", "grpc,http_json,jsonrpc", "--store-backends", "inmemory",
                            "--scenarios", "IdleStream_ClientCancellationLatency", "--requests", "2",
                            "--concurrency", "2", "--stream-hold-ms", "20", "--report-dir", directory],
                           cwd=ROOT, check=True, capture_output=True, text=True)
            report = json.loads((Path(directory) / "results.json").read_text())
            self.assertEqual(6, len(report["results"]))
            self.assertTrue(all(row["errors"] == 0 and row["success"] == 2 and row["stream_hold_ms"] == 20
                                and row["measured_duration_seconds"] >= 0.02 for row in report["results"]))
            self.assertEqual(20, report["metadata"]["stream_hold_ms"])

    def test_comparison_summary_pairs_modes_without_duplicate_raw_rows(self):
        runner = load_runner_module()
        rows = []
        for mode, throughput, threads in (("sync", 100, 10), ("async", 200, 5)):
            row = self.make_result("inmemory", None, "wire_grpc", "grpc", 4, throughput, 2)
            row.update(server_execution_mode=mode, client_execution_mode="sync", configured_requests=10,
                       configured_duration_seconds=0, repetition=1, server_peak_threads=threads,
                       executor_mode="native_coroutine" if mode == "async" else "synchronous",
                       first_event_latency_ms={"p50": 0.5, "p95": 1})
            rows.append(row)
        metadata = {"sdk_commit_sha": "test", "host": {"os": "test", "cpu": "test"},
                    "server_modes": ("sync", "async"), "repetitions": 1}
        summary = runner.render_markdown_summary(rows, metadata)
        self.assertIn("100.00 | 200.00 | 2.00×", summary)
        self.assertIn("Single measurement per mode; no variation estimate", summary)
        self.assertNotIn("100–100", summary)
        self.assertIn("10 / 5", summary)
        self.assertIn("0.5000 / 0.5000", summary)
        self.assertNotIn("## Detailed matrix results", summary)
        self.assertNotIn("## Wire results", summary)
        self.assertEqual(3, summary.count("| scenario | grpc | inmemory | 4 |"))
        postgres = {**rows[0], "store_backend": "postgres", "postgres_pool_size": 4}
        summary = runner.render_markdown_summary([*rows, postgres], metadata)
        self.assertIn("PostgreSQL async is n/a (not measured)", summary)
        self.assertIn("## Wire results — PostgreSQL", summary)
        self.assertNotIn("| scenario | grpc | postgres |", summary)
        scaling = [{**row, "concurrency": concurrency} for row in rows for concurrency in (16, 1, 4)]
        self.assertEqual([1, 4, 16], [row["concurrency"] for row in runner.sync_async_comparisons(scaling, 1)])

    def test_sync_async_medians_include_regressions_and_reject_invalid_pairs(self):
        runner = load_runner_module()
        rows = []
        for mode, throughputs in (("sync", (10, 100, 20)), ("async", (12, 8, 10))):
            for repetition, throughput in enumerate(throughputs, 1):
                row = self.make_result("inmemory", None, "wire_grpc", "grpc", 4, throughput, 2)
                row.update(server_execution_mode=mode, client_execution_mode="sync",
                           configured_requests=10, configured_duration_seconds=0, repetition=repetition)
                rows.append(row)
        comparison = runner.sync_async_comparisons(rows, 3)[0]
        self.assertEqual(0.5, comparison["throughput_ratio"])
        self.assertEqual(20, comparison["modes"]["sync"]["throughput_ops_per_sec"])
        self.assertEqual(10, comparison["modes"]["sync"]["throughput_min"])
        self.assertEqual(100, comparison["modes"]["sync"]["throughput_max"])
        self.assertIsNone(comparison["modes"]["async"]["server_peak_threads"])
        self.assertTrue(all(row["async_vs_sync_throughput_ratio"] == 0.5 for row in rows))
        for change in ({"errors": 1}, {"success": 9}, {"operations": 9, "success": 9},
                       {"repetition": 2}, {"throughput_ops_per_sec": float("nan")}):
            with self.subTest(change=change):
                modified = [dict(row) for row in rows]
                modified[-1].update(change)
                self.assertIsNone(runner.sync_async_comparisons(modified, 3)[0]["throughput_ratio"])
        self.assertIsNone(runner.sync_async_comparisons(rows[:-1], 3)[0]["throughput_ratio"])
        self.assertIsNone(runner.sync_async_comparisons(rows[:3], 3)[0]["throughput_ratio"])
        unmatched = [dict(row) for row in rows]
        for row in unmatched[3:]:
            row["client_execution_mode"] = "async"
        self.assertTrue(all(row["throughput_ratio"] is None for row in runner.sync_async_comparisons(unmatched, 3)))

    def test_comparison_configuration_and_cpu_budget(self):
        runner = load_runner_module()
        with mock.patch.dict(os.environ, {}, clear=True):
            config = runner.parse_args(["--server-modes", "sync,async"])
            self.assertEqual(1, config.repetitions)
            self.assertEqual(3, runner.parse_args(["--server-modes", "sync,async", "--repetitions", "3"]).repetitions)
            with self.assertRaisesRegex(ValueError, "no async wire scenario"):
                runner.validate_runnable_plan(runner.parse_args([
                    "--server-modes", "async", "--store-backends", "postgres"]))
            for args in (["--repetitions", "0"], ["--server-modes", "sync,sync"],
                         ["--profile", "postgres-tail", "--server-modes", "sync,async"]):
                with self.subTest(args=args), self.assertRaises(ValueError):
                    runner.parse_args(args)
        if hasattr(os, "sched_getaffinity"):
            with mock.patch.object(os, "sched_getaffinity", return_value={2, 3, 4}), \
                 mock.patch.object(runner, "cpu_quota", return_value="200000 100000"):
                self.assertEqual((2,), runner.cpu_assignment(config, "client"))
                self.assertEqual((3,), runner.cpu_assignment(config, "server"))

    def test_main_fails_for_incomplete_operations_or_missing_planned_modes(self):
        runner = load_runner_module()
        for failure in ("incomplete", "missing_sync", "missing_async", "operation_error"):
            def wire_results(config, *_args):
                mode = config.server_mode
                if failure == f"missing_{mode}":
                    return []
                row = self.make_result("inmemory", None, "wire_grpc", "grpc", 1, 10, 2)
                row.update(scenario=runner.ASYNC_SCENARIOS[0], server_execution_mode=mode,
                           client_execution_mode="sync", configured_requests=10, configured_duration_seconds=0)
                if failure == "incomplete" and mode == "async":
                    row.update(success=9, operations=9)
                if failure == "operation_error" and mode == "async":
                    row.update(success=9, errors=1)
                return [row]
            with self.subTest(failure=failure), \
                 mock.patch.object(runner, "ensure_executable"), \
                 mock.patch.object(runner, "run_driver", return_value=[]), \
                 mock.patch.object(runner, "run_wire_driver", side_effect=wire_results), \
                 mock.patch.object(runner, "write_reports"), \
                 mock.patch.object(runner, "find_available_sut_port", return_value=1234), \
                 mock.patch("sys.stderr", io.StringIO()) as stderr:
                self.assertEqual(2, runner.main(["--server-modes", "sync,async", "--repetitions", "1",
                    "--transports", "grpc", "--store-backends", "inmemory", "--concurrency", "1",
                    "--requests", "10", "--scenarios", runner.ASYNC_SCENARIOS[0]]))
                if failure == "operation_error":
                    self.assertIn("1 operation errors", stderr.getvalue())
                    self.assertIn(f"scenario={runner.ASYNC_SCENARIOS[0]}", stderr.getvalue())

    @unittest.skipUnless(os.environ.get("A2A_PERF_TEST_ASIO") == "1", "requires Asio performance SUT")
    def test_sync_async_wire_reports(self):
        with tempfile.TemporaryDirectory() as directory:
            subprocess.run([str(RUNNER), "--server-modes", "sync,async", "--repetitions", "2",
                            "--transports", "grpc,http_json,jsonrpc", "--store-backends", "inmemory",
                            "--scenarios", ",".join(load_runner_module().WIRE_SCENARIOS),
                            "--requests", "2", "--concurrency", "1", "--warmup-seconds", "0.001",
                            "--report-dir", directory], cwd=ROOT, check=True, capture_output=True, text=True)
            report = json.loads((Path(directory) / "results.json").read_text())
            wire = [row for row in report["results"] if row["transport_path"] != "in_process"]
            self.assertEqual(196, len(wire))
            self.assertTrue(all(row["success"] == 2 and row["errors"] == 0 for row in wire))
            self.assertEqual({"sync", "async"}, {row["server_execution_mode"] for row in wire})
            self.assertEqual({"native_coroutine"}, {row["executor_mode"] for row in wire
                                                     if row["server_execution_mode"] == "async"})
            self.assertEqual(49, len(report["sync_async_comparisons"]))
            self.assertTrue(all(row["throughput_ratio"] is not None for row in report["sync_async_comparisons"]))
            with (Path(directory) / "results.csv").open() as csv_file:
                csv_rows = list(csv.DictReader(csv_file))
            self.assertTrue(all(row["async_vs_sync_throughput_ratio"] for row in csv_rows
                                if row["server_execution_mode"] == "async"))
            summary = (Path(directory) / "summary.md").read_text()
            self.assertIn("## Sync / async server comparison", summary)
            self.assertIn("Server RSS KiB", summary)

    def test_diagnostics_and_normal_runs_use_separate_matching_builds(self):
        runner = load_runner_module()
        config = SimpleNamespace(store_backends=("inmemory",))
        with tempfile.TemporaryDirectory() as temp_dir:
            normal_build = Path(temp_dir) / "performance"
            diagnostics_build = normal_build.with_name(
                f"{normal_build.name}{runner.SUBSCRIPTION_DIAGNOSTICS_BUILD_SUFFIX}"
            )
            normal_executable = normal_build / "tests" / runner.WIRE_DRIVER_NAME
            diagnostics_executable = diagnostics_build / "tests" / runner.WIRE_DRIVER_NAME
            normal_executable.parent.mkdir(parents=True)
            diagnostics_executable.parent.mkdir(parents=True)
            normal_executable.touch()
            diagnostics_executable.touch()
            (normal_build / "CMakeCache.txt").write_text(
                f"{runner.SUBSCRIPTION_DIAGNOSTICS_CMAKE_CACHE_PREFIX}OFF\n", encoding="utf-8"
            )
            (diagnostics_build / "CMakeCache.txt").write_text(
                f"{runner.SUBSCRIPTION_DIAGNOSTICS_CMAKE_CACHE_PREFIX}ON\n", encoding="utf-8"
            )

            with mock.patch.dict(
                os.environ,
                {"A2A_PERF_BUILD_DIR": str(normal_build), "A2A_SUBSCRIPTION_DIAGNOSTICS": "1"},
                clear=True,
            ):
                selected_diagnostics = runner.ensure_wire_driver(config)
            with mock.patch.dict(os.environ, {"A2A_PERF_BUILD_DIR": str(normal_build)}, clear=True):
                selected_normal = runner.ensure_wire_driver(config)

        self.assertEqual(diagnostics_executable, selected_diagnostics)
        self.assertEqual(normal_executable, selected_normal)
        self.assertNotEqual(selected_diagnostics, selected_normal)

    def test_normal_run_reconfigures_stale_diagnostics_build(self):
        runner = load_runner_module()
        config = SimpleNamespace(store_backends=("inmemory",))
        with tempfile.TemporaryDirectory() as temp_dir:
            build_dir = Path(temp_dir) / "performance"
            executable = build_dir / "tests" / runner.WIRE_DRIVER_NAME
            executable.parent.mkdir(parents=True)
            executable.touch()
            (build_dir / "CMakeCache.txt").write_text(
                f"{runner.SUBSCRIPTION_DIAGNOSTICS_CMAKE_CACHE_PREFIX}ON\n", encoding="utf-8"
            )
            with mock.patch.dict(os.environ, {"A2A_PERF_BUILD_DIR": str(build_dir)}, clear=True), \
                 mock.patch.object(runner.subprocess, "run") as subprocess_run:
                selected = runner.ensure_wire_driver(config)

        self.assertEqual(executable, selected)
        self.assertEqual(2, subprocess_run.call_count)
        configure_command = subprocess_run.call_args_list[0].args[0]
        self.assertIn("-DA2A_ENABLE_SUBSCRIPTION_DIAGNOSTICS=OFF", configure_command)

    def test_reads_stable_server_subscription_diagnostics(self):
        runner = load_runner_module()
        fields = []
        for index, phase in enumerate(runner.SUBSCRIPTION_DIAGNOSTIC_PHASES, start=1):
            fields.extend((f"{phase}_count={index}", f"{phase}_total_ns={index * 10}",
                           f"{phase}_max_ns={index * 2}"))
        diagnostics_line = f"{runner.SUBSCRIPTION_DIAGNOSTICS_PREFIX} {' '.join(fields)}\n"
        with tempfile.TemporaryDirectory() as temp_dir:
            diagnostics_path = Path(temp_dir) / "sut.log"
            diagnostics_path.write_text(diagnostics_line, encoding="utf-8")
            diagnostics = runner.read_subscription_diagnostics(diagnostics_path)

        self.assertEqual(set(runner.SUBSCRIPTION_DIAGNOSTIC_PHASES), set(diagnostics))
        self.assertEqual(1, diagnostics["server_cancel_task_total"]["count"])
        self.assertEqual(18, diagnostics["client_completion_callback"]["max_ns"])

    def test_wire_results_keep_server_and_client_diagnostics_separate(self):
        runner = load_runner_module()
        client_diagnostics = {"client_completion_callback": {"count": 1, "total_ns": 10, "max_ns": 10}}
        server_diagnostics = {"server_cancel_task_total": {"count": 1, "total_ns": 20, "max_ns": 20}}
        payload = [{"scenario": "SubscribeToTask_FirstEventLatency",
                    "driver_type": "wire_tck_sut", "transport_path": "wire_http_json",
                    "client_subscription_diagnostics": client_diagnostics}]
        sut = SimpleNamespace(host="127.0.0.1", port=1234, log_path=Path("sut.log"))
        sut_context = mock.MagicMock()
        sut_context.__enter__.return_value = sut
        config = SimpleNamespace(scenarios=("SubscribeToTask_FirstEventLatency",), requests=1,
                                 warmup_seconds=0, duration_seconds=0, wire_driver_timeout_seconds=1,
                                 report_dir=Path("."), server_mode="sync", client_modes=("sync",))
        with mock.patch.dict(os.environ, {"A2A_SUBSCRIPTION_DIAGNOSTICS": "1"}), \
             mock.patch.object(runner, "ensure_wire_driver", return_value=Path("wire-driver")), \
             mock.patch.object(runner, "SutProcess", return_value=sut_context), \
             mock.patch.object(runner, "run_command_json", return_value=payload), \
             mock.patch.object(runner, "read_http_diagnostics", return_value={"http_completed_finite_streams": 1}), \
             mock.patch.object(runner, "read_subscription_diagnostics", return_value=server_diagnostics):
            results = runner.run_wire_driver(config, "http_json", "inmemory", 1, 1, 1234)

        self.assertEqual(server_diagnostics, results[0]["server_subscription_diagnostics"])
        self.assertEqual(client_diagnostics, results[0]["client_subscription_diagnostics"])

    def test_subscription_diagnostics_isolate_each_wire_scenario(self):
        runner = load_runner_module()
        scenarios = ("SendStreamingMessage_FiniteStream", "SubscribeToTask_FirstEventLatency")
        client_diagnostics = {
            scenario: {"client_completion_callback": {"count": index}}
            for index, scenario in enumerate(scenarios, start=1)
        }
        server_diagnostics = {
            Path(f"{scenario}.log"): {"server_cancel_task_total": {"count": index}}
            for index, scenario in enumerate(scenarios, start=1)
        }
        contexts = []
        for index, scenario in enumerate(scenarios):
            sut = SimpleNamespace(host="127.0.0.1", port=1234 + index,
                                  log_path=Path(f"{scenario}.log"))
            context = mock.MagicMock()
            context.__enter__.return_value = sut
            contexts.append(context)
        config = SimpleNamespace(scenarios=scenarios, requests=1, warmup_seconds=0,
                                 duration_seconds=0, wire_driver_timeout_seconds=1,
                                 report_dir=Path("."), server_mode="sync", client_modes=("sync",))

        def driver_result(command, *_args, **_kwargs):
            scenario = command[command.index("--scenarios") + 1]
            return [{"scenario": scenario, "driver_type": "wire_tck_sut",
                     "transport_path": "wire_grpc",
                     "client_subscription_diagnostics": client_diagnostics[scenario]}]

        with mock.patch.dict(os.environ, {"A2A_SUBSCRIPTION_DIAGNOSTICS": "1"}), \
             mock.patch.object(runner, "ensure_wire_driver", return_value=Path("wire-driver")), \
             mock.patch.object(runner, "SutProcess", side_effect=contexts) as sut_process, \
             mock.patch.object(runner, "find_available_sut_port", return_value=1235), \
             mock.patch.object(runner, "run_command_json", side_effect=driver_result), \
             mock.patch.object(runner, "read_subscription_diagnostics",
                               side_effect=lambda path: server_diagnostics[path]):
            results = runner.run_wire_driver(config, "grpc", "inmemory", 1, 1, 1234)

        self.assertEqual(2, sut_process.call_count)
        self.assertEqual(scenarios, tuple(result["scenario"] for result in results))
        for result in results:
            scenario = result["scenario"]
            self.assertEqual(client_diagnostics[scenario], result["client_subscription_diagnostics"])
            self.assertEqual(server_diagnostics[Path(f"{scenario}.log")],
                             result["server_subscription_diagnostics"])
        self.assertNotEqual(results[0]["server_subscription_diagnostics"],
                            results[1]["server_subscription_diagnostics"])

    def test_task_creation_gets_fresh_sut_while_read_scenarios_share_one(self):
        runner = load_runner_module()
        scenarios = (TASK_CREATION_SCENARIO, "GetTask_ExistingTask", "ListTasks_NoPagination")
        sut = SimpleNamespace(host="127.0.0.1", port=1234, log_path=Path("sut.log"))
        context = mock.MagicMock()
        context.__enter__.return_value = sut
        config = SimpleNamespace(scenarios=scenarios, requests=1, warmup_seconds=0,
                                 duration_seconds=0, wire_driver_timeout_seconds=1,
                                 report_dir=Path("."), server_mode="sync", client_modes=("sync",))

        def driver_result(command, *_args, **_kwargs):
            scenario = command[command.index("--scenarios") + 1]
            return [{"scenario": scenario, "driver_type": "wire_tck_sut", "transport_path": "wire_grpc"}]

        with mock.patch.dict(os.environ, {}, clear=True), \
             mock.patch.object(runner, "ensure_wire_driver", return_value=Path("wire-driver")), \
             mock.patch.object(runner, "find_available_sut_port", return_value=2345), \
             mock.patch.object(runner, "SutProcess", return_value=context) as sut_process, \
             mock.patch.object(runner, "run_command_json", side_effect=driver_result) as run_command:
            results = runner.run_wire_driver(config, "grpc", "inmemory", 1, 1, 1234)

        self.assertEqual(scenarios, tuple(result["scenario"] for result in results))
        self.assertTrue(all(result["driver_type"] == "wire_tck_sut" for result in results))
        self.assertEqual([1234, 2345], [call.args[2] for call in sut_process.call_args_list])
        self.assertEqual(len(scenarios), run_command.call_count)

    def test_wire_scenarios_reject_rows_for_another_selected_scenario(self):
        runner = load_runner_module()
        scenarios = ("SendMessage_CreateTask", "GetTask_ExistingTask")
        sut = SimpleNamespace(host="127.0.0.1", port=1234, log_path=Path("sut.log"))
        context = mock.MagicMock()
        context.__enter__.return_value = sut
        config = SimpleNamespace(scenarios=scenarios, requests=1, warmup_seconds=0,
                                 duration_seconds=0, wire_driver_timeout_seconds=1,
                                 report_dir=Path("."), server_mode="sync", client_modes=("sync",))
        for returned_scenario in (scenarios[1], "unknown", None):
            with self.subTest(returned_scenario=returned_scenario), \
                 mock.patch.dict(os.environ, {}, clear=True), \
                 mock.patch.object(runner, "SutProcess", return_value=context), \
                 mock.patch.object(runner, "run_command_json", return_value=[{
                     "scenario": returned_scenario, "driver_type": "wire_tck_sut",
                     "transport_path": "wire_grpc",
                 }]) as run_command, \
                 self.assertRaisesRegex(ValueError, "unrequested scenario"):
                runner.run_wire_scenarios(config, Path("wire-driver"), "grpc", "inmemory", 1, 1, 1234, scenarios)
            run_command.assert_called_once()

    def test_wire_scenarios_require_exactly_one_row_per_invocation(self):
        runner = load_runner_module()
        scenario = "SendMessage_CreateTask"
        row = {"scenario": scenario, "driver_type": "wire_tck_sut", "transport_path": "wire_grpc"}
        sut = SimpleNamespace(host="127.0.0.1", port=1234, log_path=Path("sut.log"))
        context = mock.MagicMock()
        context.__enter__.return_value = sut
        config = SimpleNamespace(requests=1, warmup_seconds=0, duration_seconds=0,
                                 wire_driver_timeout_seconds=1)
        for payload in ([], [row, row], [row, row, row]):
            with self.subTest(row_count=len(payload)), \
                 mock.patch.dict(os.environ, {}, clear=True), \
                 mock.patch.object(runner, "SutProcess", return_value=context), \
                 mock.patch.object(runner, "run_command_json", return_value=payload) as run_command, \
                 self.assertRaisesRegex(ValueError, "must return exactly one result") as raised:
                runner.run_wire_scenarios(
                    config, Path("wire-driver"), "grpc", "inmemory", 1, 1, 1234,
                    (scenario, "GetTask_ExistingTask"),
                )
            self.assertIn(f"scenario={scenario}", str(raised.exception))
            self.assertIn(f"received {len(payload)}", str(raised.exception))
            run_command.assert_called_once()

    def test_main_skips_in_process_driver_for_wire_only_selection(self):
        runner = load_runner_module()
        scenario = "IdleStream_ClientCancellationLatency"
        wire_result = {"scenario": scenario, "store_backend": "inmemory",
                       "driver_type": "wire_tck_sut", "transport_path": "wire_grpc",
                       "transport": "grpc", "concurrency": 1, "errors": 0}
        with mock.patch.object(runner, "run_driver") as run_driver, \
             mock.patch.object(runner, "run_wire_driver", return_value=[wire_result]) as run_wire, \
             mock.patch.object(runner, "find_available_sut_port", return_value=1234), \
             mock.patch.object(runner, "write_reports") as write_reports:
            status = runner.main([
                "--transports", "grpc", "--store-backends", "inmemory",
                "--concurrency", "1", "--requests", "1", "--warmup-seconds", "0",
                "--scenarios", scenario,
            ])

        self.assertEqual(0, status)
        run_driver.assert_not_called()
        run_wire.assert_called_once()
        self.assertEqual([wire_result], write_reports.call_args.args[0])

    def test_main_rejects_grpc_shared_client_only_selection(self):
        runner = load_runner_module()
        scenario = "SendStreamingMessage_FiniteStream_SharedClient"
        stderr = io.StringIO()
        with mock.patch.object(runner, "run_driver") as run_driver, \
             mock.patch.object(runner, "run_wire_driver") as run_wire:
            with mock.patch("sys.stderr", stderr):
                status = runner.main([
                    "--transports", "grpc", "--store-backends", "inmemory",
                    "--concurrency", "1", "--requests", "1", "--warmup-seconds", "0",
                    "--scenarios", scenario,
                ])

        self.assertEqual(2, status)
        self.assertIn("transport/scenario combination has no runnable scenario", stderr.getvalue())
        run_driver.assert_not_called()
        run_wire.assert_not_called()

    def test_runnable_plan_accepts_supported_and_mixed_shared_client_selections(self):
        runner = load_runner_module()
        scenario = "SendStreamingMessage_FiniteStream_SharedClient"
        for transports in (("http_json",), ("grpc", "http_json")):
            with self.subTest(transports=transports):
                config = SimpleNamespace(
                    profile="standard", scenarios=(scenario,), transports=transports
                )
                runner.validate_runnable_plan(config)

    def test_runnable_plan_accepts_wire_only_selection(self):
        runner = load_runner_module()
        config = SimpleNamespace(
            profile="standard", scenarios=("IdleStream_ClientCancellationLatency",),
            transports=("grpc",)
        )
        runner.validate_runnable_plan(config)

    def test_runnable_plan_accepts_in_process_only_selection(self):
        runner = load_runner_module()
        scenario = next(
            scenario for scenario in runner.IN_PROCESS_SCENARIOS
            if scenario not in runner.WIRE_SCENARIOS
        )
        config = SimpleNamespace(
            profile=None, scenarios=(scenario,), transports=("grpc",)
        )
        runner.validate_runnable_plan(config)

    def test_reads_finite_stream_connection_diagnostics(self):
        runner = load_runner_module()
        diagnostics_line = (
            "A2A_HTTP_DIAGNOSTICS accepted_connections=3 completed_unary_operations=8 "
            "operations_per_connection=2.66667 finite_stream_connections=2 "
            "completed_finite_streams=5 finite_streams_per_connection=2.5 "
            "connections_reused_after_finite_stream=4\n"
        )
        with tempfile.TemporaryDirectory() as temp_dir:
            diagnostics_path = Path(temp_dir) / "sut.log"
            diagnostics_path.write_text(diagnostics_line, encoding="utf-8")
            diagnostics = runner.read_http_diagnostics(diagnostics_path)

        self.assertEqual(2, diagnostics["http_finite_stream_connections"])
        self.assertEqual(5, diagnostics["http_completed_finite_streams"])
        self.assertEqual(2.5, diagnostics["http_finite_streams_per_connection"])
        self.assertEqual(4, diagnostics["http_connections_reused_after_finite_stream"])

    def test_writes_reports_for_selected_matrix(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            completed = subprocess.run([
                str(RUNNER),
                "--transports", "grpc",
                "--store-backends", "inmemory",
                "--requests", "3",
                "--concurrency", "1",
                "--warmup-seconds", "0",
                "--report-dir", temp_dir,
            ], cwd=ROOT, text=True, capture_output=True, check=True)
            report_dir = Path(temp_dir)
            payload = json.loads((report_dir / "results.json").read_text(encoding="utf-8"))
            self.assertEqual(37, len(payload["results"]))
            self.assertEqual({"cpp_sdk_in_process", "wire_tck_sut"}, {result["driver_type"] for result in payload["results"]})
            wire_rows = [result for result in payload["results"] if result["driver_type"] == "wire_tck_sut"]
            self.assertEqual(15, len(wire_rows))
            self.assertEqual({"wire_grpc"}, {result["transport_path"] for result in wire_rows})
            self.assertTrue(all("http_coordinate_accepted_connections" not in result for result in wire_rows))
            self.assertTrue(all("http_coordinate_completed_unary_operations" not in result for result in wire_rows))
            self.assertTrue(all("http_coordinate_operations_per_connection" not in result for result in wire_rows))
            self.assertEqual({"in_process"}, {result["transport_path"] for result in payload["results"] if result["driver_type"] == "cpp_sdk_in_process"})
            ordered = sorted(payload["results"], key=lambda result: (result["scenario"], result["store_backend"], result["driver_type"], result["transport_path"], result["transport"], result["concurrency"]))
            self.assertEqual(ordered, payload["results"])
            self.assertIn("configured_duration_seconds", payload["results"][0])
            follow_up_rows = [
                result for result in payload["results"]
                if result["scenario"] == "SendMessage_FollowUpExistingTask"
            ]
            self.assertEqual(2, len(follow_up_rows))
            self.assertEqual({1}, {result["history_depth"] for result in follow_up_rows})
            deep_follow_up_rows = [
                result for result in payload["results"]
                if result["scenario"] == "SendMessage_FollowUpAtHistoryDepth/8"
            ]
            self.assertEqual(2, len(deep_follow_up_rows))
            self.assertEqual({8}, {result["history_depth"] for result in deep_follow_up_rows})
            callback_rows = [
                result for result in payload["results"]
                if result["driver_type"] == "cpp_sdk_in_process"
                and result["scenario"] == "PushDelivery_CallbackFanout"
            ]
            self.assertEqual(1, len(callback_rows))
            self.assertEqual(3, callback_rows[0]["success"])
            self.assertEqual(24, callback_rows[0]["successful_deliveries"])
            self.assertEqual(0, callback_rows[0]["failed_deliveries"])
            self.assertEqual(24, callback_rows[0]["callback_count"])
            self.assertEqual(8, callback_rows[0]["fanout_per_operation"])
            self.assertEqual(24, callback_rows[0]["total_fanout_count"])
            self.assertEqual(24, callback_rows[0]["fanout_count"])
            list_many_rows = [
                result for result in payload["results"]
                if result["driver_type"] == "cpp_sdk_in_process"
                and result["scenario"] == "PushConfig_ListManyConfigs"
            ]
            self.assertEqual(1, len(list_many_rows))
            self.assertEqual(8, list_many_rows[0]["fanout_per_operation"])
            self.assertEqual(24, list_many_rows[0]["total_fanout_count"])
            self.assertEqual(24, list_many_rows[0]["fanout_count"])
            self.assertIn("measured_duration_seconds", payload["results"][0])
            streaming_rows = [
                result for result in wire_rows
                if result["scenario"] in {"SendStreamingMessage_FiniteStream", "SubscribeToTask_FirstEventLatency"}
            ]
            self.assertEqual(2, len(streaming_rows))
            self.assertTrue(all(result["event_count"] > 0 for result in streaming_rows))
            self.assertTrue(all("first_event_latency_ms" in result for result in streaming_rows))
            self.assertTrue(all("stream_completion_latency_ms" in result for result in streaming_rows))
            self.assertTrue((report_dir / "results.csv").exists())
            csv_header = (report_dir / "results.csv").read_text(encoding="utf-8").splitlines()[0]
            self.assertIn("first_event_p50_ms", csv_header)
            self.assertIn("fanout_per_operation", csv_header)
            self.assertIn("total_fanout_count", csv_header)
            self.assertIn("fanout_count", csv_header)
            self.assertIn("history_depth", csv_header)
            self.assertIn("stream_completion_p50_ms", csv_header)
            self.assertTrue(any(report_dir.glob("performance_sut_inmemory_*.log")))
            self.assertIn("[perf] estimated_rows=", completed.stdout)
            self.assertIn("[perf] start in-process transport=grpc store=inmemory concurrency=1 requests=3", completed.stdout)
            self.assertIn("[perf] done  wire transport=grpc store=inmemory concurrency=1", completed.stdout)
            summary = (report_dir / "summary.md").read_text(encoding="utf-8")
            self.assertIn("A2A performance test summary", summary)
            self.assertIn("| Store | Path | Rows | Operations | Success | Errors |", summary)
            self.assertIn("## In-process results — In-memory", summary)
            self.assertIn("## Wire results — In-memory — gRPC", summary)
            self.assertNotIn("Repetition", summary)
            self.assertIn("<summary>Show all raw result rows</summary>", summary)

    def test_report_groups_coordinates_and_calculates_cross_backend_scaling(self):
        runner = load_runner_module()
        rows = []
        for store, pool, multiplier in (("inmemory", None, 1.0), ("postgres", 4, 2.0),
                                        ("postgres", 16, 3.0)):
            for path, transport in (("in_process", "grpc"), ("wire_grpc", "grpc"),
                                    ("wire_http_json", "http_json")):
                for concurrency in (2, 8):
                    rows.append(self.make_result(store, pool, path, transport, concurrency,
                                                 multiplier * concurrency,
                                                 multiplier * concurrency))
        metadata = {"sdk_commit_sha": "test", "host": {"os": "test", "cpu": "test"}}
        summary = runner.render_markdown_summary(rows, metadata)
        self.assertIn("## In-process results — PostgreSQL — pool 4", summary)
        self.assertIn("## In-process results — PostgreSQL — pool 16", summary)
        self.assertIn("## Wire results — In-memory — HTTP+JSON", summary)
        self.assertIn("<summary>Show In-process results — In-memory</summary>", summary)
        self.assertIn("<summary>Show Wire results — PostgreSQL — gRPC — pool 4</summary>", summary)
        self.assertIn("<summary>Show cross-backend scaling signals</summary>", summary)
        self.assertIn("| Scenario | c2 ops/s | c2 p95 ms | c8 ops/s | c8 p95 ms |", summary)
        self.assertIn("| scenario | In-process | — | 4 | c2–c8 | 4.00× | 4.00× | 4.00× | 4.00× |", summary)
        self.assertNotIn("| in_process | grpc |", summary)
        self.assertEqual(4, len(runner.execution_rollups(rows)))

    def test_cross_backend_scaling_excludes_unmatched_and_handles_zero(self):
        runner = load_runner_module()
        rows = [
            self.make_result("inmemory", None, "wire_grpc", "grpc", 1, 0.0, 0.0),
            self.make_result("inmemory", None, "wire_grpc", "grpc", 4, 4.0, 4.0),
            self.make_result("postgres", 4, "wire_grpc", "grpc", 1, 0.0, 0.0),
            self.make_result("postgres", 4, "wire_grpc", "grpc", 4, 8.0, 8.0),
            self.make_result("postgres", 4, "wire_jsonrpc", "jsonrpc", 4, 8.0, 8.0),
        ]
        signals = runner.cross_backend_scaling(rows)
        self.assertEqual(1, len(signals))
        self.assertIsNone(signals[0]["memory_p95_growth"])
        self.assertIsNone(signals[0]["postgres_throughput_scaling"])

    def test_cross_backend_scaling_requires_two_shared_concurrency_levels(self):
        runner = load_runner_module()
        rows = [
            self.make_result("inmemory", None, "wire_grpc", "grpc", 1, 10.0, 1.0),
            self.make_result("postgres", 4, "wire_grpc", "grpc", 1, 5.0, 2.0),
        ]

        self.assertEqual([], runner.cross_backend_scaling(rows))
        metadata = {"sdk_commit_sha": "test", "host": {"os": "test", "cpu": "test"}}
        summary = runner.render_markdown_summary(rows, metadata)
        self.assertIn("| _No comparable coordinates_ |", summary)
        self.assertNotIn("c1–c1", summary)

    def test_detailed_matrix_conditionally_includes_repetition(self):
        runner = load_runner_module()
        row = self.make_result("inmemory", None, "in_process", "grpc", 1, 1.0, 1.0)
        lines = []
        runner.append_detailed_matrix(lines, [row])
        self.assertNotIn("Repetition", "\n".join(lines))
        row["repetition"] = 1
        lines = []
        runner.append_detailed_matrix(lines, [row])
        self.assertIn("Repetition", "\n".join(lines))
        self.assertIn("| — | In-memory |", "\n".join(lines))

    def test_markdown_distinguishes_streaming_latency_dimensions(self):
        runner = load_runner_module()
        unary = self.make_result("inmemory", None, "wire_grpc", "grpc", 1, 10.0, 50.0)
        streaming = self.make_result("inmemory", None, "wire_grpc", "grpc", 1, 10.0, 55.0)
        streaming["scenario"] = "SubscribeToTask_FirstEventLatency"
        streaming[runner.FIRST_EVENT_LATENCY_FIELD] = {"p50": 0.4, "p95": 0.7}
        streaming[runner.STREAM_COMPLETION_LATENCY_FIELD] = {"p50": 51.0, "p95": 54.0}
        metadata = {"sdk_commit_sha": "test", "host": {"os": "test", "cpu": "test"}}

        summary = runner.render_markdown_summary([unary, streaming], metadata)

        self.assertIn("## Streaming latency rollup", summary)
        self.assertIn("Total operation latency, time to first event, and stream completion", summary)
        self.assertIn(
            "| SubscribeToTask_FirstEventLatency | Wire | gRPC | In-memory | 1 | "
            "55.0000 | 0.4000 | 0.7000 | 51.0000 | 54.0000 |",
            summary,
        )
        unary_detail = next(
            line for line in summary.splitlines()
            if line.startswith("| scenario | wire_tck_sut |")
        )
        self.assertTrue(unary_detail.endswith("| n/a | n/a | n/a | n/a |"))
        self.assertNotIn("| 0.0000 | 0.0000 | 0.0000 | 0.0000 |", unary_detail)

    def test_markdown_handles_independently_present_streaming_fields(self):
        runner = load_runner_module()
        finite_stream = self.make_result("inmemory", None, "wire_http_json", "http_json", 2,
                                         8.0, 12.0)
        finite_stream["scenario"] = "SendStreamingMessage_FiniteStream"
        finite_stream[runner.STREAM_COMPLETION_LATENCY_FIELD] = {"p50": 9.0, "p95": 11.0}
        lines = []

        runner.append_streaming_latency_rollup(lines, [finite_stream])

        rollup = "\n".join(lines)
        self.assertIn(
            "| SendStreamingMessage_FiniteStream | Wire | HTTP+JSON | In-memory | 2 | "
            "12.0000 | n/a | n/a | 9.0000 | 11.0000 |",
            rollup,
        )

    def test_postgres_tail_large_tables_are_collapsible(self):
        runner = load_runner_module()
        rows = self.make_postgres_tail_rows(runner)
        aggregates = runner.median_aggregates(rows, runner.POSTGRES_TAIL_REPETITIONS)
        metadata = {"sdk_commit_sha": "test", "host": {"os": "test", "cpu": "test"}}
        summary = runner.render_markdown_summary(rows, metadata, aggregates)
        self.assertIn("<summary>Show PostgreSQL phase diagnostics</summary>", summary)
        self.assertIn("<summary>Show median aggregates</summary>", summary)
        self.assertIn("<summary>Show median PostgreSQL phases</summary>", summary)

    def test_postgres_diagnostic_phases_distinguish_history_snapshot_from_lock_read(self):
        runner = load_runner_module()

        self.assertIn("task_history_snapshot", runner.POSTGRES_DIAGNOSTIC_PHASES)
        self.assertIn("task_history_lock_read", runner.POSTGRES_DIAGNOSTIC_PHASES)
        self.assertLess(runner.POSTGRES_DIAGNOSTIC_PHASES.index("task_history_snapshot"),
                        runner.POSTGRES_DIAGNOSTIC_PHASES.index("task_history_lock_read"))

    @staticmethod
    def make_result(store, pool, path, transport, concurrency, throughput, p95):
        return {
            "scenario": "scenario", "transport": transport, "store_backend": store,
            "driver_type": "cpp_sdk_in_process" if path == "in_process" else "wire_tck_sut",
            "transport_path": path, "concurrency": concurrency, "postgres_pool_size": pool,
            "operations": 10, "success": 10, "errors": 0,
            "throughput_ops_per_sec": throughput,
            "latency_ms": {"p50": p95 / 2, "p90": p95, "p95": p95,
                           "p99": p95, "max": p95},
        }

    def test_wire_scenarios_preserve_historical_and_add_http_shared_client_variants(self):
        runner = load_runner_module()
        grpc_scenarios = runner.wire_scenarios_for_transport("grpc")
        jsonrpc_scenarios = runner.wire_scenarios_for_transport("jsonrpc")
        http_json_scenarios = runner.wire_scenarios_for_transport("http_json")

        for scenario in ("SendStreamingMessage_FiniteStream", "SubscribeToTask_FirstEventLatency"):
            self.assertIn(scenario, grpc_scenarios)
            self.assertIn(scenario, jsonrpc_scenarios)
            self.assertIn(scenario, http_json_scenarios)
        for scenario in runner.SHARED_CLIENT_WIRE_SCENARIOS:
            self.assertNotIn(scenario, grpc_scenarios)
            self.assertIn(scenario, jsonrpc_scenarios)
            self.assertIn(scenario, http_json_scenarios)
            self.assertNotIn(scenario, runner.in_process_scenarios())

        selected = runner.wire_scenarios_for_transport(
            "grpc", (runner.SHARED_CLIENT_WIRE_SCENARIOS[0], "SendStreamingMessage_FiniteStream")
        )
        self.assertEqual(("SendStreamingMessage_FiniteStream",), selected)
        self.assertIn("PushConfig_Create", jsonrpc_scenarios)
        self.assertIn("PushConfig_Delete", http_json_scenarios)

    def test_run_wire_driver_skips_selection_without_wire_scenarios(self):
        runner = load_runner_module()
        config = mock.Mock(server_modes=("sync",), server_mode="sync", client_modes=("sync",))
        config.scenarios = ("PushNotify_EndToEndManyConfigs",)

        with mock.patch.object(runner, "ensure_wire_driver") as ensure_wire_driver:
            results = runner.run_wire_driver(
                config, "http_json", "inmemory", 1, runner.DEFAULT_POSTGRES_POOL_SIZE, runner.SUT_PORT_RANGE_START
            )

        self.assertEqual([], results)
        ensure_wire_driver.assert_not_called()

    def test_run_wire_driver_requires_http_reuse_diagnostics(self):
        runner = load_runner_module()
        config = mock.Mock(server_modes=("sync",), server_mode="sync", client_modes=("sync",))
        config.scenarios = ("GetTask_ExistingTask",)
        config.requests = 1
        config.warmup_seconds = 0.0
        config.duration_seconds = 0.0
        config.wire_driver_timeout_seconds = 1.0

        sut = mock.Mock()
        sut.host = "127.0.0.1"
        sut.port = runner.SUT_PORT_RANGE_START
        sut.log_path = Path("missing-http-diagnostics.log")
        sut_context = mock.MagicMock()
        sut_context.__enter__.return_value = sut

        with (
            mock.patch.object(runner, "ensure_wire_driver", return_value=Path("wire-driver")),
            mock.patch.object(runner, "SutProcess", return_value=sut_context),
            mock.patch.object(runner, "run_command_json", return_value=[{
                "scenario": config.scenarios[0], "driver_type": "wire_tck_sut",
                "transport_path": "wire_http_json",
            }]),
            mock.patch.object(runner, "read_http_diagnostics", return_value={}),
            self.assertRaisesRegex(ValueError, "did not emit HTTP reuse diagnostics"),
        ):
            runner.run_wire_driver(
                config, "http_json", "inmemory", 1,
                runner.DEFAULT_POSTGRES_POOL_SIZE, runner.SUT_PORT_RANGE_START
            )

    def test_sut_shutdown_timeout_reports_coordinate_and_log_tail(self):
        runner = load_runner_module()
        with tempfile.TemporaryDirectory() as temp_dir:
            log_path = Path(temp_dir) / "sut.log"
            log_path.write_text("stuck joining HTTP connection threads\n", encoding="utf-8")
            sut = runner.SutProcess.__new__(runner.SutProcess)
            sut.process = mock.Mock()
            sut.process.poll.return_value = None
            sut.process.wait.side_effect = [subprocess.TimeoutExpired("performance_sut", 10.0), 0]
            sut.log_path = log_path
            sut.transport = "http_json"
            sut.store_backend = "inmemory"
            sut.concurrency = 1

            with self.assertRaisesRegex(
                ValueError, "failed to terminate gracefully for http_json/inmemory/c1"
            ) as raised:
                sut.__exit__(None, None, None)

            self.assertIn("stuck joining HTTP connection threads", str(raised.exception))
            sut.process.kill.assert_called_once_with()

    def test_sut_unexpected_signal_reports_scenario_coordinate_and_log_tail(self):
        runner = load_runner_module()
        with tempfile.TemporaryDirectory() as temp_dir:
            log_path = Path(temp_dir) / "sut.log"
            log_path.write_text("fatal cancellation failure\n", encoding="utf-8")
            sut = runner.SutProcess.__new__(runner.SutProcess)
            sut.process = mock.Mock()
            sut.process.poll.return_value = -signal.SIGABRT
            sut.log_path = log_path
            sut.transport = "grpc"
            sut.store_backend = "inmemory"
            sut.concurrency = 16

            with self.assertRaisesRegex(
                ValueError,
                "grpc/inmemory/c16 while running scenario=IdleStream_ClientCancellationLatency",
            ) as raised:
                sut.check_running("IdleStream_ClientCancellationLatency")

            message = str(raised.exception)
            self.assertIn(f"signal {signal.SIGABRT} (SIGABRT); exit code {-signal.SIGABRT}", message)
            self.assertIn("fatal cancellation failure", message)

    def test_run_command_stops_driver_when_health_check_fails(self):
        runner = load_runner_module()
        health_error = ValueError("performance_sut exited unexpectedly")
        process = mock.Mock()
        process.communicate.return_value = ("", "")

        with mock.patch.object(runner.subprocess, "Popen", return_value=process), \
             self.assertRaisesRegex(ValueError, "performance_sut exited unexpectedly"):
            runner.run_command_json(
                ["wire-driver"], 1.0, "wire driver",
                health_check=mock.Mock(side_effect=health_error),
            )

        process.terminate.assert_called_once_with()
        process.communicate.assert_called_once_with(timeout=5)

    def test_rejects_unknown_transport(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            completed = subprocess.run([
                str(RUNNER),
                "--transports", "websocket",
                "--report-dir", temp_dir,
            ], cwd=ROOT, text=True, capture_output=True, check=False)
            self.assertNotEqual(0, completed.returncode)
            self.assertIn("unsupported selection", completed.stderr)

    def test_rejects_driver_timeout_clearly(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            sleeper = Path(temp_dir) / "sleepy_driver.py"
            sleeper.write_text("#!/usr/bin/env python3\nimport time\ntime.sleep(10)\n", encoding="utf-8")
            sleeper.chmod(0o755)
            env = os.environ.copy()
            env["A2A_PERF_DRIVER"] = str(sleeper)
            completed = subprocess.run([
                str(RUNNER),
                "--transports", "grpc",
                "--store-backends", "inmemory",
                "--requests", "1",
                "--concurrency", "1",
                "--warmup-seconds", "0",
                "--driver-timeout-seconds", "0.1",
                "--report-dir", temp_dir,
            ], cwd=ROOT, env=env, text=True, capture_output=True, check=False)
            self.assertNotEqual(0, completed.returncode)
            self.assertIn("timed out", completed.stderr)

    def test_formats_operation_error_summary(self):
        runner = load_runner_module()
        summary = runner.format_error_summary([
            {
                "scenario": "SendMessage_CreateTask",
                "driver_type": "wire_tck_sut",
                "transport_path": "wire_jsonrpc",
                "transport": "jsonrpc",
                "store_backend": "inmemory",
                "concurrency": 4,
                "success": 3,
                "errors": 2,
            }
        ])
        self.assertIn("2 operation errors", summary)
        self.assertIn("scenario=SendMessage_CreateTask", summary)
        self.assertIn("transport_path=wire_jsonrpc", summary)
        self.assertIn("concurrency=4", summary)

    def test_find_available_sut_port_returns_adjacent_bindable_ports(self):
        runner = load_runner_module()
        port = runner.find_available_sut_port()
        self.assertGreaterEqual(port, runner.SUT_PORT_RANGE_START)
        self.assertLess(port + 1, runner.SUT_PORT_RANGE_END)
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as http_probe:
            http_probe.bind(("127.0.0.1", port))
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as grpc_probe:
            grpc_probe.bind(("127.0.0.1", port + 1))

    def test_find_available_sut_port_randomizes_starting_pair(self):
        runner = load_runner_module()
        with mock.patch.object(runner.secrets, "randbelow",
                               wraps=runner.secrets.randbelow) as random_start:
            runner.find_available_sut_port()

        random_start.assert_called_once_with(runner.SUT_PORT_PAIR_COUNT)

    def test_find_available_sut_port_skips_occupied_pair(self):
        runner = load_runner_module()
        occupied_port = runner.find_available_sut_port()
        with (socket.socket(socket.AF_INET, socket.SOCK_STREAM) as http_probe,
              socket.socket(socket.AF_INET, socket.SOCK_STREAM) as grpc_probe):
            http_probe.bind(("127.0.0.1", occupied_port))
            grpc_probe.bind(("127.0.0.1", occupied_port + 1))
            selected_port = runner.find_available_sut_port()
        self.assertNotEqual(occupied_port, selected_port)

    def test_postgres_schema_name_is_matrix_scoped(self):
        runner = load_runner_module()
        self.assertEqual("a2a_perf_http_json_4_51081", runner.postgres_schema_name("http_json", 4, 51081))

    def test_postgres_tail_profile_has_larger_default_validation_matrix(self):
        runner = load_runner_module()
        with mock.patch.dict(os.environ, {}, clear=True):
            config = runner.parse_args(["--profile", "postgres-tail"])
        self.assertEqual(("grpc",), config.transports)
        self.assertEqual(("postgres",), config.store_backends)
        self.assertEqual(2_000, config.requests)
        self.assertEqual((4, 16, 64), config.concurrency_levels)
        self.assertEqual((4, 16, 64), config.postgres_pool_sizes)
        self.assertEqual(5, config.repetitions)
        self.assertEqual(1.0, config.warmup_seconds)
        self.assertEqual(runner.POSTGRES_TAIL_SCENARIOS, config.scenarios)
        self.assertEqual(225, runner.postgres_tail_expected_rows(config))

    def test_postgres_tail_c1_profile_is_focused(self):
        runner = load_runner_module()
        with mock.patch.dict(os.environ, {}, clear=True):
            config = runner.parse_args(["--profile", "postgres-tail-c1"])
        self.assertEqual(("grpc",), config.transports)
        self.assertEqual(("postgres",), config.store_backends)
        self.assertEqual(2_000, config.requests)
        self.assertEqual((1,), config.concurrency_levels)
        self.assertEqual((64,), config.postgres_pool_sizes)
        self.assertEqual(5, config.repetitions)
        self.assertEqual(runner.DEFAULT_PUSH_CONFIG_FANOUT, config.push_config_fanout)
        self.assertEqual(runner.POSTGRES_TAIL_C1_SCENARIOS, config.scenarios)
        self.assertEqual(5, runner.postgres_tail_expected_rows(config))

    def test_postgres_write_profile_is_fixed_and_focused(self):
        runner = load_runner_module()
        with mock.patch.dict(os.environ, {}, clear=True):
            config = runner.parse_args(["--profile", "postgres-write"])
        self.assertEqual(("grpc",), config.transports)
        self.assertEqual(("postgres",), config.store_backends)
        self.assertEqual((1, 4, 16, 64), config.concurrency_levels)
        self.assertEqual((64,), config.postgres_pool_sizes)
        self.assertEqual(5, config.repetitions)
        self.assertEqual(runner.POSTGRES_WRITE_SCENARIOS, config.scenarios)
        self.assertEqual(80, runner.postgres_tail_expected_rows(config))

    def test_postgres_profiles_allow_explicit_ci_concurrency(self):
        runner = load_runner_module()
        environment = {"A2A_PERF_CONCURRENCY": "16,64,256"}
        with mock.patch.dict(os.environ, environment, clear=True):
            tail = runner.parse_args(["--profile", "postgres-tail"])
            write = runner.parse_args(["--profile", "postgres-write", "--concurrency", "1,16,64,256"])
        self.assertEqual((16, 64, 256), tail.concurrency_levels)
        self.assertEqual((1, 16, 64, 256), write.concurrency_levels)
        self.assertEqual(225, runner.postgres_tail_expected_rows(tail))
        self.assertEqual(80, runner.postgres_tail_expected_rows(write))

    def test_push_config_fanout_can_be_overridden_for_list_scaling(self):
        runner = load_runner_module()
        with mock.patch.dict(os.environ, {"A2A_PERF_PUSH_CONFIG_FANOUT": "100"}, clear=True):
            config = runner.parse_args(["--profile", "postgres-tail-c1"])
            cli_config = runner.parse_args([
                "--profile", "postgres-tail-c1", "--push-config-fanout", "1000",
            ])
        self.assertEqual(100, config.push_config_fanout)
        self.assertEqual(1000, cli_config.push_config_fanout)
        with self.assertRaisesRegex(ValueError, "push-config fanout must be positive"):
            runner.parse_args(["--push-config-fanout", "0"])

    def test_postgres_counter_delta_preserves_groups(self):
        runner = load_runner_module()
        before = {
            "database": {"xact_commit": 10, "blks_hit": 100},
            "wal": {"wal_bytes": 1000, "wal_sync": 20},
            "slru": {"MultiXactMember": {"blks_hit": 40, "blks_written": 2}},
        }
        after = {
            "database": {"xact_commit": 14, "blks_hit": 125},
            "wal": {"wal_bytes": 1256, "wal_sync": 23},
            "slru": {"MultiXactMember": {"blks_hit": 52, "blks_written": 3}},
        }
        self.assertEqual(
            {
                "database": {"xact_commit": 4.0, "blks_hit": 25.0},
                "wal": {"wal_bytes": 256.0, "wal_sync": 3.0},
                "slru": {"MultiXactMember": {"blks_hit": 12.0, "blks_written": 1.0}},
            },
            runner.subtract_postgres_counters(before, after),
        )

    def test_postgres_tail_profile_allows_pool_size_override(self):
        runner = load_runner_module()
        with mock.patch.dict(os.environ, {"A2A_PERF_POSTGRES_POOL_SIZES": "8,32"}, clear=True):
            config = runner.parse_args(["--profile", "postgres-tail"])
            cli_config = runner.parse_args([
                "--profile", "postgres-tail", "--postgres-pool-sizes", "16,64",
            ])
        self.assertEqual((8, 32), config.postgres_pool_sizes)
        self.assertEqual((16, 64), cli_config.postgres_pool_sizes)
        self.assertEqual(150, runner.postgres_tail_expected_rows(config))
        self.assertEqual(150, runner.postgres_tail_expected_rows(cli_config))

    def test_rejects_duplicate_postgres_pool_sizes(self):
        runner = load_runner_module()
        with mock.patch.dict(os.environ, {}, clear=True):
            with self.assertRaisesRegex(ValueError, "PostgreSQL pool sizes must not contain duplicates"):
                runner.parse_args(["--postgres-pool-sizes", "4,4"])

    def test_normal_workload_estimate_counts_postgres_pool_sizes(self):
        runner = load_runner_module()
        with mock.patch.dict(os.environ, {}, clear=True):
            config = runner.parse_args([
                "--transports", "grpc",
                "--store-backends", "inmemory,postgres",
                "--requests", "10",
                "--concurrency", "1,4",
                "--postgres-pool-sizes", "4,16,64",
            ])

        non_postgres_stores = [
            store_backend for store_backend in config.store_backends
            if store_backend != "postgres"
        ]
        store_pool_count = len(config.postgres_pool_sizes) + len(non_postgres_stores)
        matrix_entries = store_pool_count * len(config.concurrency_levels)
        expected_rows = matrix_entries * (
            len(runner.IN_PROCESS_SCENARIOS) + len(runner.wire_scenarios_for_transport("grpc"))
        )
        expected_message = (
            f"estimated_rows={expected_rows} "
            f"estimated_operations={expected_rows * config.requests} "
            "transports=1 stores=2 concurrency_levels=2 requests=10"
        )

        with mock.patch.object(runner, "log_progress") as log_progress:
            runner.log_workload_estimate(config)

        log_progress.assert_called_once_with(expected_message)

    def test_idle_cancellation_is_wire_only(self):
        runner = load_runner_module()
        scenario = "IdleStream_ClientCancellationLatency"

        self.assertIn(scenario, runner.wire_scenarios_for_transport("http_json"))
        self.assertIn(scenario, runner.wire_scenarios_for_transport("jsonrpc"))
        self.assertNotIn(scenario, runner.in_process_scenarios())

    def test_normal_workload_estimate_honors_scenario_filter(self):
        runner = load_runner_module()
        with mock.patch.dict(os.environ, {}, clear=True):
            config = runner.parse_args([
                "--transports", "grpc",
                "--store-backends", "inmemory",
                "--requests", "10",
                "--concurrency", "1",
                "--scenarios", "PushNotify_EndToEndManyConfigs",
            ])

        with mock.patch.object(runner, "log_progress") as log_progress:
            runner.log_workload_estimate(config)

        log_progress.assert_called_once_with(
            "estimated_rows=1 estimated_operations=10 "
            "transports=1 stores=1 concurrency_levels=1 requests=10"
        )

    def test_postgres_tail_aggregates_and_reports(self):
        runner = load_runner_module()
        rows = self.make_postgres_tail_rows(runner)
        aggregates = runner.median_aggregates(rows, runner.POSTGRES_TAIL_REPETITIONS)
        self.assertEqual((4, 16, 64), runner.POSTGRES_TAIL_CONCURRENCY)
        self.assertEqual(45, len(aggregates))
        self.assertEqual(5, aggregates[0]["repetitions"])
        self.assertEqual(103.0, aggregates[0]["throughput_ops_per_sec"])
        self.assertEqual(3.0, aggregates[0]["p95_ms"])
        phase = runner.POSTGRES_DIAGNOSTIC_PHASES[0]
        self.assertEqual(4.0, aggregates[0]["postgres_phase_latency_ms"][phase]["p99"])
        config = runner.parse_args(["--profile", "postgres-tail"])
        with tempfile.TemporaryDirectory() as directory:
            config = runner.RunnerConfig(**{**config.__dict__, "report_dir": Path(directory)})
            runner.write_reports(rows, config, aggregates, "Index Scan using a2a_tasks_pkey")
            payload = json.loads((Path(directory) / "results.json").read_text(encoding="utf-8"))
            summary = (Path(directory) / "summary.md").read_text(encoding="utf-8")
            aggregate_csv = (Path(directory) / "median-aggregates.csv").read_text(encoding="utf-8")
        self.assertEqual(225, len(payload["results"]))
        self.assertEqual(45, len(payload["median_aggregates"]))
        self.assertIn("Median PostgreSQL phases", summary)
        self.assertIn("Query-plan review", summary)
        self.assertIn("connection_acquire_wait_p99_ms", aggregate_csv)
        self.assertNotIn("executor_lock_wait", aggregate_csv)

    def test_postgres_tail_rejects_incomplete_aggregate(self):
        runner = load_runner_module()
        with self.assertRaisesRegex(ValueError, "4/5 repetitions"):
            runner.median_aggregates(self.make_postgres_tail_rows(runner)[:-1], 5)

    def test_query_plan_captures_sort_without_ordering_index(self):
        runner = load_runner_module()
        valid_stdout = (
            f"{runner.POSTGRES_COMBINED_PLAN_START}\n"
            "Bitmap Heap Scan on a2a_push_notification_configs\n"
            "Sort Key: a2a_push_notification_configs.created_sequence\n"
            "Sort Method: quicksort  Memory: 25kB\n"
            f"{runner.POSTGRES_COMBINED_PLAN_END}\n"
        )
        completed = subprocess.CompletedProcess(
            args=[], returncode=0,
            stdout=valid_stdout,
            stderr="",
        )
        with mock.patch.object(runner.subprocess, "run", return_value=completed) as run:
            plans = runner.explain_postgres_queries("postgresql://test", "schema")
        self.assertIn("Sort Key", plans)
        self.assertNotIn(runner.POSTGRES_PUSH_ORDER_INDEX, plans)
        command = run.call_args.args[0]
        sql = command[-1]
        self.assertIn("BEGIN;", sql)
        self.assertIn("INSERT INTO a2a_tasks", sql)
        self.assertIn("INSERT INTO a2a_push_notification_configs", sql)
        self.assertIn(f"'{runner.POSTGRES_QUERY_PLAN_CONFIG_ID}-insert'", sql)
        self.assertIn(f"generate_series(1, {runner.DEFAULT_PUSH_CONFIG_FANOUT - 1})", sql)
        self.assertIn(f"SELECT '{runner.POSTGRES_COMBINED_PLAN_START}'", sql)
        self.assertIn(f"SELECT '{runner.POSTGRES_COMBINED_PLAN_END}'", sql)
        self.assertIn("WITH task AS MATERIALIZED", sql)
        self.assertIn("config_count AS MATERIALIZED", sql)
        self.assertIn("LEFT JOIN LATERAL", sql)
        self.assertIn("AND 0 <= config_count.total", sql)
        self.assertIn("ORDER BY created_sequence ASC LIMIT ALL OFFSET 0", sql)
        self.assertIn(
            f"WHERE task_id = '{runner.POSTGRES_QUERY_PLAN_TASK_ID}'",
            sql,
        )
        self.assertNotIn("SET enable_seqscan = off", sql)
        self.assertNotIn("SET enable_sort = off", sql)
        self.assertNotIn("SELECT task_id FROM", sql)
        self.assertNotIn("WHERE task_id = ''", sql)
        self.assertIn("ROLLBACK;", sql)

        completed.stdout = valid_stdout.replace(
            "Sort Key: a2a_push_notification_configs.created_sequence\n", ""
        ).replace("Sort Method: quicksort  Memory: 25kB\n", "")
        with mock.patch.object(runner.subprocess, "run", return_value=completed):
            with self.assertRaisesRegex(ValueError, "created_sequence sort"):
                runner.explain_postgres_queries("postgresql://test", "schema")

        completed.stdout = valid_stdout.replace(
            "Bitmap Heap Scan on a2a_push_notification_configs\n",
            f"Index Scan using {runner.POSTGRES_PUSH_ORDER_INDEX}\n",
        )
        with mock.patch.object(runner.subprocess, "run", return_value=completed):
            with self.assertRaisesRegex(ValueError, "removed push ordering index"):
                runner.explain_postgres_queries("postgresql://test", "schema")

        completed.stdout = "standalone plans only"
        with mock.patch.object(runner.subprocess, "run", return_value=completed):
            with self.assertRaisesRegex(ValueError, "combined query plan"):
                runner.explain_postgres_queries("postgresql://test", "schema")

    @staticmethod
    def make_postgres_tail_rows(runner):
        rows = []
        for pool_size in runner.POSTGRES_TAIL_POOL_SIZES:
            for concurrency in runner.POSTGRES_TAIL_CONCURRENCY:
                for scenario in runner.POSTGRES_TAIL_SCENARIOS:
                    for repetition in range(1, runner.POSTGRES_TAIL_REPETITIONS + 1):
                        phases = {
                            phase: {"p95": float(repetition), "p99": float(repetition + 1),
                                    "max": float(repetition + 2)}
                            for phase in runner.POSTGRES_DIAGNOSTIC_PHASES
                        }
                        rows.append({
                            "repetition": repetition, "scenario": scenario, "transport": "grpc",
                            "store_backend": "postgres", "driver_type": "cpp_sdk_in_process",
                            "transport_path": "in_process", "concurrency": concurrency,
                            "postgres_pool_size": pool_size,
                            "operations": runner.DEFAULT_REQUESTS, "success": runner.DEFAULT_REQUESTS,
                            "errors": 0, "throughput_ops_per_sec": float(100 + repetition),
                            "latency_ms": {"p50": 1.0, "p90": 2.0, "p95": float(repetition),
                                           "p99": float(repetition + 1), "max": float(repetition + 2)},
                            "postgres_phase_latency_ms": phases,
                        })
        return rows


if __name__ == "__main__":
    unittest.main()
