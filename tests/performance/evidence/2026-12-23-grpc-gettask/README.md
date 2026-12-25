# Regular gRPC GetTask at C1024 and C2048

At C2048, opt-in batching reached **0.803× sync throughput** across five matched repetitions (0.720–0.831×). Batching improved throughput over async batching-off in four of five repetitions. Median completion p99 was 304 ms with batching and 600 ms with sync. All 30 baseline rows met the concurrency and error criteria. The 0.90× investigation target remains open on this host.

## Matched repetitions

Each value is the median (minimum–maximum) across the same five repetitions. Throughput counts successful completions inside the 15-second window. The p99 column summarizes the five per-run completion p99s. Threads are sampled process peaks across all threads, including gRPC and HTTP workers.

| Concurrency | Server | Ops/s | Completion p99, ms | Mean outstanding | Client peak threads | Server peak threads |
|---:|---|---:|---:|---:|---:|---:|
| 1024 | Sync | 12,384 (11,219–14,160) | 253.4 (245.8–288.8) | 999.3 (984.3–1,002.7) | 18 (16–19) | 803 (661–905) |
| 1024 | Async off | 8,543 (8,267–9,953) | 265.1 (213.8–285.1) | 1,017.2 (1,013.9–1,018.3) | 16 (15–18) | 25 (22–28) |
| 1024 | Async on | 10,291 (9,285–11,209) | 224.2 (195.9–231.9) | 1,011.1 (1,008.6–1,012.6) | 18 (16–19) | 26 (25–28) |
| 2048 | Sync | 12,504 (12,181–13,361) | 600.2 (535.4–695.6) | 2,014.4 (2,000.1–2,022.5) | 18 (17–19) | 1,240 (1,034–1,436) |
| 2048 | Async off | 8,957 (7,540–9,280) | 400.1 (302.7–537.2) | 2,037.3 (2,032.8–2,038.7) | 16 (15–17) | 27 (25–27) |
| 2048 | Async on | 9,786 (9,076–10,756) | 304.3 (265.6–354.9) | 2,026.8 (2,018.7–2,030.4) | 18 (17–19) | 27 (25–28) |

Ratios below are calculated **within each repetition** before taking the median and range.

| Concurrency | Batching on / sync | Batching off / sync | Batching on / off |
|---:|---:|---:|---:|
| 1024 | 0.811 (0.791–0.831) | 0.703 (0.671–0.741) | 1.126 (1.066–1.208) |
| 2048 | 0.803 (0.720–0.831) | 0.684 (0.564–0.742) | 1.183 (0.978–1.275) |

## Where the CPU time went

Two additional batching-on C2048 runs sustained 2,031.7 and 2,033.1 outstanding requests with zero request and warmup errors. Both processes were sampled simultaneously for eight seconds starting four seconds after the driver appeared. Linux `perf record` used `cpu-clock:u` at 149 Hz with 8 KiB DWARF stacks. Percentages use samples from the named process as their denominator. A leaf identifies the instruction sampled. An inclusive count identifies any matching frame and can overlap other rows.

| Share of user-space CPU samples | Batching-on profile 1 | Batching-on profile 2 |
|---|---:|---:|
| Client samples | 675 | 696 |
| Client leaf in gRPC libraries | 55.7% | 58.3% |
| Client stack includes `Measurement::Start` (refill) | 41.3% | 40.5% |
| Client stack includes both refill and a gRPC library | 30.5% | 32.5% |
| Server samples | 686 | 686 |
| Server leaf in gRPC libraries | 43.9% | 48.1% |
| Server stack includes a gRPC library | 69.8% | 74.2% |
| Server stack includes `AsyncDispatcher::State::DrainWork` | 47.1% | 48.1% |
| Server leaf in gRPC beneath a `DrainWork` frame | 19.7% | 20.8% |
| Server leaf with `DrainWork` in its symbol name | 0 samples | 1 sample |

The client spends CPU on refill, much of it submitting calls through gRPC. Across the unprofiled C2048 batching-on runs, the two coordinators consumed a combined median 6.23 CPU seconds (6.16–6.30) during measurement and drain. The busiest used 3.12 seconds (3.08–3.21). Mean outstanding exceeded 98.5% in every such run. A single saturated refill coordinator does not explain the gap under this placement.

The async server spends time in gRPC call processing on both transport threads and dispatcher workers. Samples under `DrainWork` include the work it starts, including response completion in gRPC. Leaves whose symbol starts with `a2a::server::engine::AsyncDispatcher::` accounted for 0.7% and 1.7% of server samples. gRPC, libc allocation/free, protobuf and application work appear across distinct stacks. These data did not isolate a repeatable, narrow SDK scheduling operation that justified a server change. The profiles cover user CPU only. Kernel execution, time blocked or throttled, inlined code and unresolved symbols limit attribution. In particular, 20.3% and 18.4% of server leaf symbols were unresolved.

A third, sync profile also passed (1,859.2 mean outstanding, zero errors). It yielded 554 client and 206 server samples. Three transient thread IDs could not be attached during sync worker churn. Profiled rates and thread counts are retained in the raw rows and excluded from every baseline comparison.

## Setup and validity

- Source was the tip of `release/v0.6.1` after #365, `aa161471cc9ed106ea9d46538bf3a8bafd71dc19`. Both binaries came from one CMake Release build with GCC 14.2.0, `-O3 -DNDEBUG -fno-omit-frame-pointer`, Asio enabled, gRPC 1.86.0, protobuf 7.35.1, Boost 1.92.0 and simdjson 4.6.11. The report adds no SDK, benchmark or dependency changes. [Host and binary fingerprints](host.txt)
- One Debian 13 KVM guest on an AMD EPYC 9V74 exposed vCPUs 0–2, one thread per visible core. The client used CPUs 0 and 2 and the server used CPU 1. Both shared a `200000/100000` CPU quota and an 8 GiB memory limit. Median C2048 batching-on CPU time per wall second was 1.096 client CPUs (1.090–1.109) and 0.893 server CPUs (0.872–0.899). The cgroup throttled in 157–162 periods per run. These figures characterize this constrained placement. The earlier three-client/two-server study used a different allocation.
- The release runner's `run_scalability_coordinate` started a fresh SUT and wire client for each coordinate. Both used loopback gRPC, the in-memory store, the `GetTask_ExistingTask` seeded fixture, the bounded async SDK client, two coordinators and 64 lanes per independent channel (16 channels at C1024, 32 at C2048). Warmup was 1 second, measurement 15 seconds, requests duration-only, per-call timeout 30 seconds, GetTask delay zero. HTTP connection/pending and dispatcher admission limits were 4,096. Dispatcher pending was 8,192. Async dispatcher workers were fixed at two and ingress was shared. Admission observation was enabled for every mode. Only async-on set `A2A_PERF_BATCH_GET_TASK=1`.
- Each repetition contained both levels, reversing level order on even repetitions. Within C1024 the five mode orders were `sync/on/off`, `on/off/sync`, `off/sync/on`, `off/on/sync`, `sync/off/on`. C2048 used the same sequence rotated forward two positions. Client API, binaries, limits and CPU placement stayed fixed. All baseline rows reached at least 96.1% mean outstanding and had zero request and warmup errors. Server admissions matched measured and warmup operations separately in every row.
- One exploratory C2048 async-on run used client CPU 0 and server CPU 1. It reached 1,752.7/2,048 outstanding (85.6%), at 11,939 ops/s with zero errors. The profiler failed to discover its targets on this first attempt. That row remains visible as `preflight/one-client-core` and contributes to no comparison. Profiles and baselines used the subsequent fixed placement. Valid comparisons require all three modes in the same level/repetition to pass the runner's checks, at least 90% mean outstanding, and zero request and warmup errors.

[Raw results CSV](results.csv) · [Full runner rows, including CPU, RSS, admissions, errors and cgroup counters](rows.json) · [Server logs](server-logs.json) · [Symbolized samples and capture metadata](profiles/README.md)
