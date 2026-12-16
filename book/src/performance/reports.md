# Benchmark reports and trends

## SDK sync/async performance matrix

The `performance matrix` CI job runs both server modes and publishes one set of
results in `perf-artifacts-normal`. The job summary opens with concurrency
coverage and row status for each workload. The raw JSON and CSV include a
`workload` field.
Use the [performance runner command](driver.md#compare-synchronous-and-async-servers)
locally. `results.json` contains raw repetitions and `sync_async_comparisons`;
`results.csv` adds client/server execution modes, executor model, resource
counters, and `async_vs_sync_throughput_ratio`. Raw streaming latency fields
remain available in both formats.

Adjacent sync/async columns show throughput and per-run p50/p95/p99
latency, with one row per workload, transport, store, concurrency, and client mode. Resource and
streaming latency tables also pair modes in each cell as `sync / async`.
Paired in-memory wire comparisons appear first. PostgreSQL wire results remain
sync-only in separate tables. Raw repetitions are kept in JSON/CSV instead of
repeated in the CI summary.

The client column shows `sync` for synchronous unary calls, `async` for
callback-driven unary calls, and `observer` for wire streams and subscriptions.
With `--client-modes sync,async`, supported unary workloads run all four
client/server combinations. Read across one client row to compare server modes
with the client held fixed. Read down one server column to compare client modes
at the same workload, transport, store, and concurrency. Streaming uses one
observer measurement per server mode. The default and CI run each mode once,
so these are single-run observations and throughput ranges are `n/a`. With explicit local repetitions,
ranges show the minimum and maximum; overlapping ranges warrant caution about
small median differences.

CI labels its short coverage runs `baseline`. The `sustained` rows use at least
250 ms of warmup, three-second measurements, and concurrency 1 and 64. The
`task-creation` workload covers 24 wire configurations with 2,000 measured
requests per configuration. It uses both client APIs and server modes on all
three transports at concurrency 1 and 64. The `scalability` rows cover C1024 and C2048
with the bounded async client. Their detailed table includes incomplete
measurements, client-side outstanding requests, server admissions, and failure
signals. Long-lived subscriptions use mean and peak established streams,
first-event p50/p95/p99, and process resources in this table.

The throughput ratio is **async divided by sync**: above 1 is a gain,
below 1 a regression, near 1 parity. With explicit local repetitions, latency
summaries use medians of run percentiles rather than pooled percentiles.
Unmatched cases show `n/a`. Errors, incomplete operation counts, missing
repetitions, and duplicate repetitions invalidate comparisons. CI fails for
invalid legacy comparisons, missing scalability coordinates, or a scalability
level with zero successful in-window completions. Incomplete scalability
coordinates are retained as report-only measurements.
Ratios are report-only while CI variance is assessed. Existing Google Benchmark
thresholds and PostgreSQL diagnostic profiles retain their behavior.

Resource tables show server and client CPU seconds, sampled peak thread counts,
and process high-water RSS in KiB, where available. Counters cover the entire
driver invocation, including fixture setup and warmup; throughput/latencies
retain the driver's measured-only scope. Linux sampling runs every 100 ms and
can miss short-lived threads. A SUT starts fresh per scenario; the baseline RSS
and resources from its fixture setup are included. Unsupported counters are
`n/a`, not zero. Compare repeated substantial workloads and CPU-placement
metadata before drawing conclusions from small differences.

## v0.6.0 sync and async server measurements

### December 13, 2026 release CI

The in-memory scalability matrix for SDK commit `f7558df` used two CPUs each
for the client and server. Of the 48 measurements, 42 met the mean-concurrency
criterion. All 48 recorded zero warmup and measured request errors.

At C2048, gRPC GetTask completed 20.4k ops/s on the synchronous server and
15.7k ops/s on the coroutine server, with completion p99 of 523 ms and 279 ms.
For long-lived gRPC subscriptions, peak server threads were 2,057 and 20, server
CPU time was 13.81 and 2.43 seconds, and first-event p99 was 116.5 and 60.1 ms,
respectively. [Release CI report](https://github.com/MisterVVP/a2a-cpp/actions/runs/49123692480/artifacts/16681742145)

### December 16, 2026 Ryzen 9 5900X run

The local in-memory matrix used a GCC 13 Release build of `f7558df` with six
physical cores each for the client and server. All 632 rows recorded zero
warmup or measured request errors. Thirty-seven of 48 scalability rows met
the 90% mean-concurrency threshold. The C2048 measurements used a 15-second
window. All rows below met the comparison criteria for both modes.

| Transport and workload | Offered concurrency | Successful ops/s, sync / async | Completion p99, sync / async |
|---|---:|---:|---:|
| gRPC finite stream | 64 | 35,203 / 46,875 | 3.65 / 2.46 ms |
| HTTP+JSON GetTask, four client coordinators | 2,048 | 77,145 / 85,674 | 37.9 / 36.2 ms |
| JSON-RPC GetTask | 2,048 | 43,509 / 41,929 | 265 / 60.3 ms |
| HTTP+JSON finite stream | 2,048 | 56,220 / 48,643 | 124 / 80.1 ms |
| JSON-RPC finite stream | 2,048 | 60,479 / 47,618 | 146 / 71.7 ms |

Both server modes averaged about 2,042 established gRPC subscriptions at
C2048. The coroutine server used 31 peak threads and 4.35 CPU seconds. The
synchronous server used 2,068 peak threads and 10.90 CPU seconds. First-event
p99 was 5.17 ms with the synchronous server and 0.86 ms with coroutines.

For gRPC GetTask at C2048, async throughput was 23.3k ops/s with two physical
cores per side and 47.3k with six. Synchronous measurements fell below the
mean-concurrency threshold at both CPU allocations and in the four-coordinator
follow-up. The local C2048 gRPC GetTask results therefore leave the sync/async
throughput comparison unresolved. Each result describes an individual run
with the benchmark capacity settings on its host.
[Local run summary](https://github.com/MisterVVP/a2a-cpp/pull/322#issuecomment-7774621543)

### Earlier #351 CI matrix

The following in-memory measurements come from the final #351 CI matrix on a
single Linux x86-64 runner, using a Release build and two CPUs each for the
server and client. Each row uses the same client mode on both servers. The C1
rows use the three-second sustained workload. The C2048 rows use a 15-second
window. All 24 C2048 rows recorded zero warmup and measured request errors.
These are individual measurements on the CI host.
[Raw matrix report](https://github.com/MisterVVP/a2a-cpp/actions/runs/47093805045/artifacts/15715025909)

| Transport and workload | Offered concurrency | Successful ops/s, sync / async | Completion p99, sync / async |
|---|---:|---:|---:|
| gRPC GetTask | 1 | 7,036 / 6,234 | 0.187 / 0.217 ms |
| HTTP+JSON finite stream | 1 | 5,547 / 3,122 | 0.256 / 0.412 ms |
| gRPC GetTask | 2,048 | 17,853 / 23,197 | 439 / 180 ms |
| gRPC suspended GetTask | 2,048 | 14,134 / 21,248 | 332 / 135 ms |
| HTTP+JSON GetTask | 2,048 | 14,375 / 13,505 | 1,420 / 183 ms |
| HTTP+JSON finite stream | 2,048 | 14,313 / 11,718 | 577 / 217 ms |

Both server modes received the same 50 ms application delay for suspended
GetTask. The coroutine executor awaited a timer, and the synchronous executor
slept on its request thread. The short C1 runs favored synchronous completion.
The C2048 HTTP+JSON rows show lower coroutine p99 with lower throughput for
the selected workloads.

For C2048 gRPC subscriptions, the sync and async servers averaged 2,034 and
2,040 established streams, respectively. Their first-event p99 was 157 ms and
56 ms. Server CPU was 16.38 and 2.62 seconds, peak RSS was 169 and 125 MiB, and
peak thread counts were 2,066 and 31. Both clients peaked at 24 threads. At
C2048 on HTTP+JSON, both modes averaged approximately 2,034 established
streams. Server peaks were 2,058 and 23 threads, with RSS of 102 and 104 MiB.

The event HTTP listener defaults to 1,024 connections and 128 pending
requests, including streams. The async dispatcher defaults to 1,024 active
requests and 1,024 pending coroutines. The blocking adapter has two backend
workers and 1,024 pending operations by default. The callback client runtime
allows 4,096 outstanding operations per process through callback return, with
a second slot for the raw operation behind a default HTTP unary call. Each
HTTP client also allows 4,096 native async transfers until reactor cleanup.

For C2048, the benchmark sets the HTTP connection, HTTP pending request, and
dispatcher admission limits to 4,096 each, and dispatcher pending capacity to
8,192. It also raises the test driver's process-wide client capacity to 8,192
and uses two measurement coordinators for finite HTTP streams. These settings
allow the benchmark to offer C2048 without reaching the production defaults
first. Server dispatch admission counts and client outstanding requests appear
separately in the raw rows. [Scalability settings](workloads.md#optional-server-scalability-profile)

A later CI run recorded 1,619 mean outstanding async gRPC GetTask requests at
C2048 with a peak of 2,048 and zero request errors. The 79% mean fell below the
90% validity threshold. The server and client used 32.01 and 31.11 CPU seconds over 16.22
seconds on two CPUs each. The single measurement coordinator used 13.31 CPU
seconds during the 15-second measurement and drain. With the same allocation,
the suspended GetTask case averaged 2,008 outstanding requests.
[Raw matrix report](https://github.com/MisterVVP/a2a-cpp/actions/runs/47438522363/artifacts/15897872823)

A separate #351 local run used the optional profile with eight-second windows
on a two-CPU Linux host. At C8192, gRPC subscriptions averaged 2,903 established
streams on the synchronous server and 7,807 on the coroutine server. The
synchronous row recorded 1,798 deadline errors and required forced shutdown.

## Google Benchmark trends

The CI benchmark job keeps the existing hard threshold check and records
`benchmark-trend.json` and `benchmark-trend-summary.md` in its `benchmark-results`
artifact, alongside the raw results and threshold summary. Artifacts are retained
for 90 days, giving each commit a compact history point without publishing Pages
or writing to a branch. Download these JSON files for longer-term analysis before
the artifacts expire.

From the repository root, compare local Google Benchmark outputs:

```bash
go run ./tools/bench_runner/cmd/a2a-bench-trend \
  --results benchmark-results.json \
  --baseline-results previous-main/benchmark-results.json \
  --output benchmark-trend.json \
  --summary benchmark-trend-summary.md \
  --commit "$(git rev-parse HEAD)" \
  --environment 'ubuntu-24.04; Release -O3; threads=4; repetitions=5'
```

The compact schema contains `schema_version` (currently 1), commit SHA, CI run
URL, UTC recording time, measured field, environment description, and sorted
benchmark rows with `name`, `mean_ns`, and `median_ns`. Missing aggregates are
omitted; zero timings are retained. Raw repetitions are averaged and sorted to
compute a median if explicit Google Benchmark aggregates are absent. Values
retain fractional nanoseconds. Standard deviation and coefficient of variation
rows are excluded.

`bash tools/bench_runner/scripts/compare-main.sh` accepts the same command flags
and finds the previous successful **push** run of `ci.yml` on `main`, created
before the current CI run. It requires `GITHUB_REPOSITORY`, the `gh` CLI, and an
Actions-read token in `GH_TOKEN`. The creation-time filter is applied by GitHub
before the fetch limit, so newer runs cannot hide an older rerun's baseline.
It excludes the current run on reruns and never uses PR artifacts as baselines.
It downloads the raw JSON, so runs predating the
trend schema also work. If no baseline exists, the artifact has expired, or the
API is unavailable (including limited fork permissions), it records the current
snapshot and reports the absent baseline. Invalid downloaded JSON fails clearly.
If the current run's creation time cannot be retrieved, baseline lookup is skipped
so a rerun cannot accidentally compare against a newer run.

PR benchmark job summaries show signed mean and median percentage changes for
all benchmarks, including the key benchmarks covered by thresholds. Positive
means slower; negative means faster. Added and missing benchmarks are identified;
missing aggregates and zero denominators show `n/a`. Comparisons use `real_time`
by default; `--time-field cpu_time` selects CPU timings in both input files.
For local comparisons, use results from the same machine and build configuration.
Hosted CI hardware can vary even with an identical runner label.

Signals use the median when both runs provide it, falling back to mean otherwise.
`--noise-percent` defaults to 5: changes within ±5% are marked as noise. The CI
benchmark job uses five repetitions. Trend changes are advisory and never fail a
run; confirm a pattern over multiple runs before using it for roadmap decisions.
The threshold runner and its exit codes are unchanged.

Validate both commands with `gofmt`, `go vet ./...`, `go test -race ./...`, and
`go build ./cmd/...` from `tools/bench_runner`. The tests include compiled CLI and
mocked GitHub artifact retrieval coverage and do not require network access.
