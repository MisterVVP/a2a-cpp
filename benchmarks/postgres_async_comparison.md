# PostgreSQL non-blocking I/O comparison

The third research checkpoint compares the blocking libpq calls used by the
SDK stores with the coroutine session from checkpoint 2.
[#181](https://github.com/MisterVVP/a2a-cpp/issues/181) ·
[#377](https://github.com/MisterVVP/a2a-cpp/pull/377)

## Reproduce the comparison

Use a POSIX host, C++20, CMake 3.25 or newer, the repository-pinned Boost headers,
libpq development files, Python 3.11 or newer and a disposable PostgreSQL database. The test
role needs permission to create schemas and observe and cancel its own backends.
Keep the client and database placement, server settings and available CPU fixed
across a run. Use a quiet host and run the matrix separately from builds and
other tests.

```sh
cmake -S tests/postgres_async -B build-comparison -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH=/path/to/boost-prefix
cmake --build build-comparison --parallel 2
export A2A_TEST_POSTGRES_DSN=postgresql://a2a@127.0.0.1:5432/a2a
export PGOPTIONS='-c track_io_timing=on'
ctest --test-dir build-comparison --output-on-failure
python3 scripts/run_postgres_async_comparison.py \
  --binary build-comparison/postgres_async_comparison --out postgres-comparison
```

In the SDK build, enable `A2A_ENABLE_TESTING`, `A2A_ENABLE_ASIO` and
`A2A_ENABLE_POSTGRES_STORE`. The comparison binary then lives under
`build/tests/postgres_async/`. The standalone build is sufficient for the
comparison and its 12 smoke cases. A missing DSN makes CTest skip those cases and
makes the matrix runner fail.

The runner writes `results.jsonl`, `metadata.json` and `summary.md` to a new
output directory. GitHub Actions uploads the same files as
`postgres-async-comparison`. Defaults are five repetitions, five cancellation
trials per mode, 200 warmup operations, and 2,000 measured operations per row
(400 for slow lookups). Default pool/concurrency pairs are 1/1, 4/16 and 16/32.
For a quick local check, pass `--case 2:4 --requests 24 --slow-requests 12
--warmup 4 --repetitions 1 --cancel-repetitions 1`.

## Measurement design

Each process starts with a fresh schema and identical seeded 1 KiB rows. Both
modes use the same libpq build, connection count, admission queue, statement
parameters, transaction boundaries and warmup and measurement counts. They run
serially and alternate which mode runs first. The blocking reference uses
`PQexecParams` with one worker per active pool slot. The prototype uses one
Asio executor thread for all slots. A load generator keeps the specified number
of requests outstanding until it runs out of work.

The five workloads are a point lookup, a single UPDATE returning the row, an
UPDATE followed by a read in one transaction on distinct rows, the same
transaction on one shared row, and a point lookup with a server-side 5 ms sleep.
The benchmark checks the returned rows. The shared-row workload isolates
database lock contention and the slow lookup isolates progress during a
deliberate server wait. The workloads use the prototype's small schema and run
at the libpq boundary. The production SDK stores, transport, serialization and
connection establishment are outside the measured path.

Throughput counts measured operations per elapsed second. Request latency
includes queueing for a pool slot. The report shows nearest-rank p50, p95, p99
and max per run, alongside queue p99. Pool utilization is the fraction of total
available slot time assigned to work. CPU is driver process CPU, including the
observer, normalized by the number of operations. The exact I/O worker count
is derived from the driver configuration. Both modes also run a sampler thread
and the blocking driver runs a controller. PostgreSQL CPU is outside that
counter. The sampler reads active backends' wait types from `pg_stat_activity`
roughly every 10 ms. Running observations indicate an active backend without a
reported wait. Short waits can escape sampling.

For cancellation, both modes update a row inside a transaction, then start a
two-second server sleep. The controller confirms that PostgreSQL is in
`PgSleep` before it signals cancellation. It issues `pg_cancel_backend` for the
blocking reference and requests the prototype's stop token for the async case.
The blocking path receives SQLSTATE `57014`, rolls back and retains an idle
connection. The prototype completes the caller and retires the connection.
The runner measures caller completion and observes backend cleanup on its
control connection. Cleanup means the backend is idle outside any transaction
for the blocking path, or gone for the async path. The driver also reads the
original row to verify rollback. Polling and the observer query add to the
observed cleanup time.

## Cloud VM results

The Release build used GCC 15.3, the repository-pinned Boost 1.92.0, and
PostgreSQL and libpq 16.15 over loopback TCP. The Debian 13 x86-64 VM exposed
three logical CPUs with a two-CPU quota. PostgreSQL used 128 MB shared buffers,
128 max connections, and enabled fsync, synchronous commit and I/O timing.
The matrix completed 252,000 measured operations and 10 cancellation trials
with zero unexpected errors.

Pool 16, concurrency 32. Cells show the blocking reference followed by the
coroutine prototype. Values are medians of five runs.

| Workload | Ops/s | p50 ms | p95 ms | p99 ms | Max ms | CPU ms per 1,000 ops |
|---|---:|---:|---:|---:|---:|---:|
| Lookup | 31,000 / 31,000 | 0.96 / 0.98 | 1.61 / 1.45 | 2.06 / 4.13 | 4.00 / 7.14 | 14.0 / 17.3 |
| Write | 11,400 / 10,300 | 2.64 / 2.84 | 4.25 / 4.82 | 5.16 / 9.59 | 8.03 / 11.5 | 24.0 / 36.6 |
| Transaction | 5,680 / 5,070 | 4.74 / 5.64 | 10.2 / 9.89 | 28.1 / 18.7 | 31.0 / 23.7 | 69.0 / 98.6 |
| Shared-row transaction | 1,460 / 1,460 | 17.8 / 18.0 | 44.2 / 44.1 | 66.5 / 62.9 | 109 / 106 | 75.8 / 123 |
| Slow lookup | 2,920 / 2,970 | 10.5 / 10.6 | 11.1 / 11.1 | 12.7 / 12.6 | 13.9 / 12.7 | 26.7 / 38.4 |

Both modes reached all 16 leases, with median utilization between 98% and
100% across the saturated rows. The coroutine used one I/O worker where the
blocking path used 16. At pool 4 and concurrency 16, lookup throughput was
30,200 versus 25,700 ops/s and queue p99 was 0.69 versus 0.77 ms. Slow lookups
were similarly pool-bound in both modes. The observer saw primarily PostgreSQL
`Timeout` waits during slow lookups, `IO` and `LWLock` waits during writes, and
`Lock` waits concentrated in the shared-row transaction.

The single-write result at pool 16 varied across runs. Its median paired
throughput ratio was 0.92 (range 0.43–0.96), compared with 1.06 (range
0.68–1.33) in an earlier run on the same VM. The saturated slow lookup had a
median paired throughput ratio of 1.00 and a driver CPU ratio of 1.44. Ratios
divide coroutine measurements by blocking measurements within each pair.

| Cancellation milestone | Median ms, blocking / coroutine | Maximum ms, blocking / coroutine |
|---|---:|---:|
| Caller completion | 0.296 / 0.075 | 0.619 / 0.094 |
| Observed backend cleanup | 0.806 / 2,000 | 1.24 / 2,000 |

The backend cleanup result reflects the prototype's disconnect behavior and
the blocking reference's explicit server cancellation. It shows that the
prototype can free a caller while the database still holds transaction resources.

## Recommendation for #266

**No-go for production in v0.7.0. Keep the synchronous PostgreSQL stores.**
The one-thread prototype reduces worker occupancy at equal connection counts,
with similar throughput for slow lookups. The fast-path and contended results
vary by workload, and the median paired driver CPU per operation was higher in
every workload and load combination. The explicit cancellation comparison also
exposes a large gap in database cleanup.

Keep #266 blocked. Revisit the implementation decision if a deployment
demonstrates thread saturation after pool sizing and the store path can
reproduce the relevant benefit with production SQL and transport. A candidate
would need to bound backend cleanup
after cancellation, preserve exclusive ownership through rollback or discard,
and report ambiguous commits. Compare both caller and backend cancellation,
and confirm source compatibility and the synchronous performance baseline.
[#266](https://github.com/MisterVVP/a2a-cpp/issues/266)

A separate async store implementation preserves the synchronous API and adds
SQL and transaction behavior that can drift. Parallel async interfaces also
require dispatcher and cancellation integration. A wrapper that waits on an
async implementation keeps the caller thread occupied. A production path
would additionally need portable readiness handling, connection replacement
and shutdown across a shared pool. The POSIX session establishes enough of
the lifecycle to run this experiment.
