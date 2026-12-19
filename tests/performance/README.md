# A2A performance driver

See the [mdBook guide](https://mistervvp.github.io/a2a-cpp/performance/driver.html).

Documentation source: [book/src/performance/driver.md](../../book/src/performance/driver.md).

## Event HTTP runtime comparison

Build `tck_sut` and `tck_async_sut` in the same optimized Asio-enabled build,
then run the Linux process-level comparison:

```sh
python3 tests/performance/event_http_evidence.py \
  --baseline build/tests/tck_sut --event build/tests/tck_async_sut \
  --requests 4096 --output work/http-evidence/results.json
```

Both fixtures use the shared application, in-memory stores, protocol serializers,
request headers, persistent connections and equal request counts. The event
fixture uses the installed SDK listener. Each c1/c16/c64 case starts a fresh
process; clients connect before a barrier releases their workload. The report
includes throughput, completion and first-event p95/p99, protocol/network errors,
process CPU, resident memory and thread counts. A separate 64-idle-client case
measures resource use without application work. Results are local workload
evidence; account for client and host CPU limits when interpreting throughput.

## Reproduce the C1024/C2048 GetTask investigation

At C2048 the release candidate recorded 20,401 sync and 15,659 async gRPC
GetTask ops/s, with completion p99 of 523 and 279 ms. An earlier CI run
recorded 17,853 sync and 23,197 async ops/s, with p99 of 439 and 180 ms.
The throughput ordering changed across runs, so a controlled comparison is
still needed to attribute the difference.
[Release candidate](https://github.com/MisterVVP/a2a-cpp/issues/360)
· [Earlier CI measurements](../../book/src/performance/reports.md#earlier-351-ci-matrix)

The Cloud host used for the follow-up exposed three vCPUs on an AMD EPYC
9V74, with 8 GiB of cgroup memory and a shared two-CPU quota
(`cpu.max = 200000 100000`). Five interleaved two-second CPU-only probes
confirmed that adding a runnable worker on the third vCPU took CPU time away
from the side whose affinity stayed fixed.

| Client + server CPUs | Client CPU s, median [min–max] | Server CPU s, median [min–max] | Throttled periods, median [min–max] |
| --- | ---: | ---: | ---: |
| 1 + 1 | 1.99 [1.98–2.00] | 1.99 [1.98–1.99] | 2 [1–5] |
| 2 + 1 | 2.72 [2.69–2.76] | 1.37 [1.33–1.39] | 20 [19–20] |
| 1 + 2 | 1.38 [1.30–1.41] | 2.71 [2.67–2.72] | 19 [19–21] |

This establishes the host's CPU ceiling. C1024/C2048 GetTask throughput on
independently allocated cores remains to be measured with the procedure below.

Use an otherwise idle Linux host. The example sweep uses six physical CPU cores.
Use `lscpu -e=CPU,CORE,SOCKET` and `taskset -pc $$` to choose
distinct physical cores allowed by the current affinity mask. Record `lscpu`,
`c++ --version`, and the SDK revision alongside the reports. Size the effective
cgroup CPU quota to cover the CPU sets before comparing independent allocations.

From the repository root with the pinned build dependencies available, run:

```bash
cmake -S . -B build/get-task -DCMAKE_BUILD_TYPE=Release -DA2A_ENABLE_ASIO=ON
cmake --build build/get-task --parallel --target a2a_wire_performance_driver performance_sut
export PERF_BIN_DIR="$PWD/build/get-task/tests"

pin() {
  printf '#!/usr/bin/env bash\nexec taskset --cpu-list %q %q "$@"\n' "$2" "$3" > "$1"
  chmod +x "$1"
}

cpu_stats() {
  local group="/sys/fs/cgroup$(awk -F: '$1 == "0" {print $3}' /proc/self/cgroup)"
  group=${group%/}
  while [[ $group == /sys/fs/cgroup* ]]; do
    for metric in cpu.max cpu.stat; do
      if [[ -r "$group/$metric" ]]; then
        printf '%s\n' "$group/$metric"
        cat "$group/$metric"
      fi
    done
    group=${group%/*}
  done
}

run_get_task() (
  report="$PWD/perf-artifacts/get-task-$1"
  mkdir -p "$report"
  pin "$report/wire-driver" "$2" "$PERF_BIN_DIR/a2a_wire_performance_driver"
  pin "$report/sut" "$3" "$PERF_BIN_DIR/performance_sut"
  {
    printf 'Client CPUs %s\nServer CPUs %s\n' "$2" "$3"
    git rev-parse HEAD
    c++ --version
    lscpu
  } > "$report/host.txt"
  cpu_stats > "$report/cgroup-before.txt"
  status=0
  A2A_PERF_WIRE_DRIVER="$report/wire-driver" \
  A2A_PERF_SUT="$report/sut" \
  ./scripts/run_performance_tests.sh --profile scalability --cpu-placement shared \
    --transports grpc,http_json --scenarios GetTask_ExistingTask,GetTask_Suspended \
    --concurrency 1024,2048 --duration-seconds 15 --warmup-seconds 1 --repetitions 5 --wire-driver-timeout-seconds 90 \
    --client-shard-size 64 --suspended-ms 50 --http-connection-limit 4096 \
    --http-pending-limit 4096 --dispatcher-admission-limit 4096 --dispatcher-pending-limit 8192 \
    --report-dir "$report" "${@:4}" || status=$?
  cpu_stats > "$report/cgroup-after.txt"
  exit "$status"
)

run_get_task baseline 2,3 0,1
run_get_task more-client 2,3,4,5 0,1
run_get_task more-server 2,3 0,1,4,5
```

Replace the example CPU IDs with the IDs selected for your host. Each run uses a
single Release build, the same async client API, and a fresh server for each
coordinate. The runner alternates sync and async order within each coordinate.
Use the masks in `host.txt` for CPU attribution because the launchers apply
affinity after the runner starts each process.
Use a separate report directory for each run. Exit status 2 can indicate an
incomplete measurement. Check `summary.md`, `results.json`, and the SUT logs
before interpreting throughput. A coordinate requires at least 90% mean
outstanding concurrency and zero request and warmup errors. The summary includes
median and range by mode for valid comparisons. To report a matched ratio
distribution, divide async by sync throughput for each repetition in a valid
comparison and report the median and min–max of those ratios. Use 0.90× at
C2048 as the investigation target for gRPC GetTask alongside p99 and thread
usage.

Check the tightest `cpu.max` ratio and the change in `nr_throttled` across the
cgroup snapshots before attributing a change to either side. Throttling counters
cover the entire cgroup. Compare client mean outstanding with server admissions,
process CPU seconds, and the busiest coordinator's CPU seconds. If coordinator
CPU approaches one core for the measurement and drain, repeat on the same cores
with `run_get_task more-coordinators 2,3 0,1 --client-coordinators 4`.
Use completion p99, peak RSS, and sampled thread counts alongside throughput.

To investigate a stable difference, repeat the affected coordinate separately and
sample both processes during the measurement window, for example with
`perf record -e cycles:u --call-graph dwarf -p CLIENT_PID,SERVER_PID -- sleep 5` and
`perf report --stdio --sort comm,dso,symbol`. Use the unprofiled runs for the
throughput comparison. To collect a release baseline, build
`a2a_wire_performance_driver` and `performance_sut` in a separate `v0.6.0` Release
worktree with `A2A_ENABLE_ASIO=ON`. Set `PERF_BIN_DIR` to that build's absolute
`tests` path and use a distinct report name. Record the binary revision alongside
the report.
