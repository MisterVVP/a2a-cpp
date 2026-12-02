#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import time


CTEST_CASE = "AllUnaryOperations/AsyncGrpcUnaryTest.EveryUnaryOperationCompletesWithActivatedExtensions/5"
GTEST_PASSED = "[  PASSED  ] 1 test."
CONTROL_PASSED = "Bare gRPC fixture destroyed successfully"
STACK_CAPTURE_TIMEOUT = 30


def find_test(ctest: list[str]) -> dict:
    inventory = subprocess.check_output([*ctest, "--show-only=json-v1"], text=True)
    tests = json.loads(inventory)["tests"]
    if len(tests) != 1 or tests[0]["name"] != CTEST_CASE:
        raise ValueError(f"CTest did not discover exactly one {CTEST_CASE} case")
    return tests[0]


def windows_stack_command(pid: int, executable: Path) -> list[str]:
    debugger = shutil.which("cdb.exe")
    if not debugger and (program_files := os.environ.get("ProgramFiles(x86)")):
        candidate = Path(program_files) / "Windows Kits/10/Debuggers/x64/cdb.exe"
        if candidate.is_file():
            debugger = str(candidate)
    if debugger:
        return [debugger, "-pv", "-p", str(pid), "-y", str(executable.parent), "-c", "~* kb; lm; qd"]
    return ["pwsh", "-NoProfile", "-Command", f"(Get-Process -Id {pid}).Threads | "
            "Format-Table Id, ThreadState, WaitReason, StartAddress -AutoSize"]


def capture_threads(pid: int, executable: Path, destination: Path) -> None:
    if os.name != "nt":
        return
    command = windows_stack_command(pid, executable)
    with destination.open("w", encoding="utf-8") as output:
        output.write(f"Capture via {Path(command[0]).name} for PID {pid}\n")
        output.flush()
        try:
            subprocess.run(command, cwd=executable.parent, stdout=output, stderr=subprocess.STDOUT,
                           timeout=STACK_CAPTURE_TIMEOUT, check=True)
        except (OSError, subprocess.SubprocessError) as error:
            output.write(f"Thread capture failed: {error}\n")


def run_direct(test: dict, attempts: int, report_dir: Path, *,
               name: str = "direct", pass_marker: str = GTEST_PASSED) -> dict:
    properties = {entry["name"]: entry["value"] for entry in test["properties"]}
    timeout = float(properties["TIMEOUT"])
    log = report_dir / f"{name}.log"
    longest = 0.0
    for trial in range(1, attempts + 1):
        started = time.monotonic()
        with log.open("w", encoding="utf-8") as output:
            process = subprocess.Popen(test["command"], cwd=properties.get("WORKING_DIRECTORY"),
                                       stdout=output, stderr=subprocess.STDOUT)
            try:
                exit_code = process.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                passed = pass_marker in log.read_text(encoding="utf-8", errors="replace")
                try:
                    capture_threads(process.pid, Path(test["command"][0]), report_dir / f"{name}-threads.log")
                finally:
                    process.kill()
                    process.wait()
                return {"attempts": trial, "pid": process.pid, "status": "timeout", "fixture_passed": passed,
                        "timeout_seconds": timeout}
        longest = max(longest, time.monotonic() - started)
        if exit_code or pass_marker not in log.read_text(encoding="utf-8", errors="replace"):
            return {"attempts": trial, "pid": process.pid, "status": "failed", "exit_code": exit_code}
    return {"attempts": attempts, "status": "passed", "longest_seconds": longest}


def main() -> int:
    parser = argparse.ArgumentParser(description="Compare direct and CTest gRPC test process exits")
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--config")
    parser.add_argument("--grpc-only-executable", type=Path, required=True)
    parser.add_argument("--attempts", type=int, required=True)
    parser.add_argument("--report-dir", type=Path, required=True)
    options = parser.parse_args()
    if options.attempts <= 0:
        parser.error("--attempts must be positive")

    options.report_dir.mkdir(parents=True, exist_ok=True)
    ctest = ["ctest", "--test-dir", str(options.build_dir), "-R", f"^{re.escape(CTEST_CASE)}$"]
    if options.config:
        ctest.extend(("-C", options.config))
    test = find_test(ctest)
    report = {"test": test, "ctest_version": subprocess.check_output(["ctest", "--version"], text=True).strip(),
              "direct": run_direct(test, options.attempts, options.report_dir)}
    with (options.report_dir / "ctest.log").open("w", encoding="utf-8") as output:
        repeated = subprocess.run([*ctest, "--repeat", f"until-fail:{options.attempts}", "--output-on-failure",
                                   "--no-tests=error"], stdout=output, stderr=subprocess.STDOUT, check=False)
    report["ctest_exit_code"] = repeated.returncode
    control = {"command": [str(options.grpc_only_executable.resolve())], "properties": test["properties"]}
    report["grpc_only"] = run_direct(control, options.attempts, options.report_dir,
                                     name="grpc-only", pass_marker=CONTROL_PASSED)
    encoded = json.dumps(report, indent=2)
    (options.report_dir / "summary.json").write_text(encoded + "\n", encoding="utf-8")
    print(encoded)
    return int(repeated.returncode != 0 or any(report[key]["status"] != "passed" for key in ("direct", "grpc_only")))


if __name__ == "__main__":
    raise SystemExit(main())
