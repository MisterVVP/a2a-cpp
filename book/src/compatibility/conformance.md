# Conformance and validation

The SDK implements A2A protocol `1.0` across HTTP+JSON, JSON-RPC and gRPC.
[Binding compatibility](bindings.md), [version negotiation](protocol-versions.md)
and [security integration](../auth/security.md) describe the public contracts.

HTTP+JSON servers accept `application/a2a+json` and legacy `application/json`
request envelopes, and use `application/a2a+json` in responses. Domain errors
follow the A2A 1.0.1 HTTP and gRPC error bindings.

## SDK v0.6.1

The v0.6.1 patch uses the same protocol and transport coverage as v0.6.0.
The [release PR checks](https://github.com/MisterVVP/a2a-cpp/pull/364/checks)
record the TCK runs for its release candidate across synchronous and
coroutine servers with both stores.

## Release validation snapshot

For v0.5.2 release preparation, unmodified upstream TCK
`5daf0144b4a4adbdefb62180739b13c5bd7d8196` ran on all three transports with each store:

| Evidence | In-memory | PostgreSQL |
|---|---|---|
| Executed upstream tests | 249 passed, 16 conditional skips | 249 passed, 16 conditional skips |
| Mandatory requirement coverage | 80.9% | 80.9% |
| Overall requirement coverage | 80.0% | 80.0% |

Registered requirements without executable upstream fixtures remain `NOT TESTED`.
Independent SDK C++ tests verify additional binding, version and security behavior;
they do not increase upstream TCK percentages. This snapshot is not a claim of
full TCK compliance. Review reports for the specific commit you deploy.

## SDK v0.6.0

The release matrix runs HTTP+JSON, JSON-RPC and gRPC against both the synchronous
and coroutine SUTs. Each runs with in-memory and PostgreSQL stores. Coroutine
HTTP unary operations and SSE use the SDK event-driven HTTP runtime. Coroutine
gRPC uses the SDK callback service for unary and streaming calls. CI uses
separate PostgreSQL schemas for the synchronous and coroutine profiles.

The conformance fixture declares supported input media types and rejects
unsupported message parts. The separate performance fixture can accept opaque
input with `*/*`. HTTP+JSON protocol error envelopes and ordinary protocol
responses use the A2A 1.0.1 recommended `application/a2a+json` media type.

### Upstream TCK results

The local Linux runs exercised all three bindings in each profile. The release
base and candidate used upstream TCK commit
`5e6f37c2d38eb3d7684686243c34d365c83df49b` with the same bindings and SUT
settings. Each previously passing mandatory requirement still passed on the
same bindings. [Upstream TCK commit](https://github.com/a2aproject/a2a-tck/commit/5e6f37c2d38eb3d7684686243c34d365c83df49b)

| SUT | Store | Mandatory suite | Full compatibility suite | Mandatory / overall requirement score |
|---|---|---|---|---|
| Synchronous | In-memory | 216 passed, 13 upstream skips | 246 passed, 17 upstream skips | 84.6% / 84.9% |
| Synchronous | PostgreSQL | 216 passed, 13 upstream skips | 246 passed, 17 upstream skips | 84.6% / 84.9% |
| Coroutine | In-memory | 216 passed, 13 upstream skips | 246 passed, 17 upstream skips | 84.6% / 84.9% |
| Coroutine | PostgreSQL | 216 passed, 13 upstream skips | 246 passed, 17 upstream skips | 84.6% / 84.9% |

Both suites recorded zero failures. The full suite includes message and task
operations, streaming and subscriptions, webhook delivery, the unsupported
message media type, and the HTTP+JSON response media-type recommendation.

The TCK scores 88 mandatory requirements as passing. Sixteen mandatory
requirements lack executable fixtures. Seven require manual verification and
four were conditionally skipped in each profile. Scoring excludes the manual and
conditionally skipped requirements. The registry gaps include version
negotiation, binding equivalence and authorization requirements.

### Async reliability evidence

| Issue | Coverage and remaining limitations |
|---|---|
| [#169](https://github.com/MisterVVP/a2a-cpp/issues/169) | The shared publication tests cover synchronous and coroutine subscribers, ordered delivery, bounded buffering and overflow. Native gRPC tests cover both callback streams, one outstanding write, slow readers, deadlines, cancellation and shutdown. The local c64 subscription comparison completed with zero errors and two coroutine application threads. Coroutine completion p95 was 2.35 ms against the 10 ms workload target, with 4.15 ms for the synchronous baseline. [Streaming contracts and workload](../server/async-streaming.md) |
| [#232](https://github.com/MisterVVP/a2a-cpp/issues/232) | Release-base Windows CI passed the WSAPoll readiness, cancellation and shutdown tests, paired native and fallback measurements at 1/16/64/96 streams, and transport smoke. The shared-runner comparison uses CI thresholds. Strict latency and comparable startup performance on deployment hardware require a Windows measurement. [Windows reactor](../streaming/windows-reactor.md) · [Release-base Windows job](https://github.com/MisterVVP/a2a-cpp/actions/runs/47101626012/job/144236578457) |
| [#267](https://github.com/MisterVVP/a2a-cpp/issues/267) | Unit and network tests cover synchronous delivery compatibility and async result parity, cancellation/completion races, timeouts, reentrant shutdown, shared libcurl ownership and bounded admission. Coroutine service tests cover request deadline propagation and cancellation while awaiting outbound delivery. TCK webhook cases cover the conformance fixture's delivery path. [Push notifications](../server/push-notifications.md) |
| [#268](https://github.com/MisterVVP/a2a-cpp/issues/268) | Dispatcher and gRPC tests cover every unary operation, shared validation and error mapping, interceptor ordering, exactly-once completion, expired and active deadlines, admission rejection and shutdown. Blocking executors and stores run off the network runtime and must finish physical cleanup before a draining shutdown returns. [Async dispatcher](../server/async-dispatcher.md) · [Native async gRPC](../server/async-grpc.md) |
| [#269](https://github.com/MisterVVP/a2a-cpp/issues/269) | Fake transport and network tests cover the eight unary operations, both discovery paths, callback isolation, reentrant and draining shutdown, admission recovery and cancel/deadline races. HTTP+JSON and JSON-RPC share the existing libcurl runtime, and gRPC uses native callbacks. Existing measurements compare concurrency and resources with the synchronous client. [Async client](../client/async-unary.md) |
| [#270](https://github.com/MisterVVP/a2a-cpp/issues/270) | The installed consumer and native socket tests cover discovery, HTTP+JSON, JSON-RPC, finite and live SSE, pipelining, connection and request saturation, backpressure, disconnect and shutdown. The local c1/c16/c64 and idle comparison recorded zero errors across 14 workloads. At 64 idle connections the event SUT used 21 process threads versus 73 for the synchronous SUT. Short c1 finite SSE remained slower, consistent with the earlier analysis of scheduling and write acknowledgements. The listener serves HTTP/1.1 and uses a reverse proxy for HTTPS or HTTP/2. [Runtime and limits](../server/event-http.md) · [Equivalent-workload comparison](https://github.com/MisterVVP/a2a-cpp/pull/327) |

The [release-base CI run](https://github.com/MisterVVP/a2a-cpp/actions/runs/47101626012)
also passed macOS tests, sanitizers and HTTP SSE interoperability. Those results
apply to release-base commit `eb6ced0d8e59b4ecc1a90429d8ece711fa4920a2`.

The local candidate SDK suite registered 1,264 tests with 1,261 passes and
three conditional skips. Earlier release-base checks ran eleven tests covering
concurrency, cancellation, backpressure and saturation five times each.
The required gRPC and HTTP+JSON performance smoke completed 54 workload rows
with zero errors.

The SDK signing checks separately cover RFC 8785 canonicalization and verify
that invalid JSON literals in an Agent Card are rejected before key resolution.

The `v0.6.0` gRPC 1.86.0 minimum includes upstream fixes for C++ memory
exhaustion, xDS host-based routing and authorization, and Channelz v2. Channelz
exposure requires the application to activate and expose that optional service.
The SDK does not activate it. The release also updates gRPC's bundled trust roots.
[gRPC release](https://github.com/grpc/grpc/releases/tag/v1.86.0) · [C++ advisory](https://github.com/grpc/grpc/security/advisories/GHSA-hf3w-6hpw-qp67) · [xDS advisory](https://github.com/grpc/grpc/security/advisories/GHSA-v2cv-hgj4-927q) · [Channelz advisory](https://github.com/grpc/grpc/security/advisories/GHSA-mp3j-8555-cjpj)

Both Linux binding-equivalence tests reproduced `ref_counted.h:183` with gRPC
1.51.1. The independent callback reproducer traces the assertion through
`CallbackAlternativeCQ`. Upstream replaced that queue with its EventEngine-backed
callback completion queue. The dependency upgrade preserves the SDK's callback
and transport lifecycle. With gRPC 1.86.0, both binding-equivalence tests passed
100 consecutive Linux repetitions using `ctest -L binding_equivalence --repeat
until-fail:100`.
[Upstream change](https://github.com/grpc/grpc/pull/37933) · [Independent report](https://stackoverflow.com/questions/79701086/when-is-it-safe-to-drop-grpc-stub-and-channel-in-c-callback-api)

## Reproduce the upstream suite

CI checks out the upstream TCK's `main` branch, so the suite can change between
runs. The commands below also default to `main`. Set `TCK_REF` to the commit
listed above to reproduce the local validation snapshot.

That snapshot vendors A2A v1.0.1. It declares the expected
`ContentTypeNotSupportedError` for `CORE-SEND-003`, accepts both JSON media types
in the mandatory HTTP error structure check, and defaults to the v1.0.1 media
type in its recommendation check. It requires Python 3.15 or newer.

```bash
# Check out the TCK and prepare Python dependencies.
TCK_REPO=${TCK_REPO:-a2aproject/a2a-tck}
TCK_REF=${TCK_REF:-main}
git clone --filter=blob:none --no-checkout "https://github.com/${TCK_REPO}.git" tck-repo
git -C tck-repo fetch --depth 1 origin "${TCK_REF}"
git -C tck-repo checkout --detach FETCH_HEAD
python3.15 -m venv tck-repo/.venv
source tck-repo/.venv/bin/activate
python3 -m pip install --upgrade pip
python3 -m pip install -e ./tck-repo python-dotenv pyopenssl

# Run from the repository root with PostgreSQL running and pinned Boost
# available via CMAKE_PREFIX_PATH for the coroutine SUT.
export TCK_WORKDIR=tck-repo
export TCK_TRANSPORTS=grpc,jsonrpc,http_json
export A2A_TCK_TRANSPORTS="$TCK_TRANSPORTS"
export A2A_TCK_REQUIRED_EXTENSIONS=urn:a2a:tck:required-extension
export A2A_TCK_POSTGRES_DSN=postgresql://a2a:a2a@127.0.0.1:5432/a2a
export A2A_TCK_POSTGRES_SCHEMA=tck_postgres
export A2A_TCK_POSTGRES_POOL_SIZE=64
trap './scripts/stop_tck_sut.sh' EXIT
for profile in inmemory postgres async-inmemory async-postgres; do
  export SUT_TARGET=tck_sut
  if [[ "$profile" == async-* ]]; then
    export SUT_TARGET=tck_async_sut
    export A2A_TCK_POSTGRES_SCHEMA=tck_async_postgres
  fi
  export A2A_TCK_STORE_BACKEND="${profile#async-}"
  export SUT_LOG_FILE="build-tck/tck-sut-$profile.log"
  export TCK_REPORT_DIR="tck-artifacts/reports/$profile"
  export TCK_LOG_DIR="tck-artifacts/logs/$profile"
  ./scripts/run_tck_sut.sh
  ./scripts/run_tck_mandatory.sh
  ./scripts/stop_tck_sut.sh
done
trap - EXIT
```

Each profile produces `compatibility.json`, `compatibility.html` and JUnit results
under `tck-artifacts/reports`, plus SUT and TCK logs. The runner invokes upstream
`run_tck.py` for the full compatibility suite and preserves its exit status.
Upstream's `--level must` selects just the mandatory category. The existing
client shim supplies the SUT's declared required extension for ordinary requests
and leaves missing-extension probes intact. Upstream assertions, requirement
definitions and skip conditions are used as supplied.

Use `scripts/summarize_tck_report.py` to inspect failed, skipped and untested
requirements. Registered requirements without upstream fixtures remain
`NOT TESTED`. SDK CTest coverage is reported separately.

## CI evidence

The [TCK workflow](https://github.com/MisterVVP/a2a-cpp/actions/workflows/tck.yml)
prepares the pinned gRPC toolchain in a dependency job. Mandatory conformance
restores that toolchain and runs with a 30-minute timeout. The workflow uploads
separate backend reports and logs. The December 13, 2026 run for SDK commit
`f7558df54271624ff87c98b027d2d5ba6db0b8b7` used the upstream revision documented
above. Each of the four profiles recorded 246 passes, 17 skips, and zero test
failures in the full compatibility suite. The automated requirement scores
were 84.6% mandatory and 84.9% overall. The December run reproduced the earlier
release-branch results at that TCK revision.
[December 13 TCK run](https://github.com/MisterVVP/a2a-cpp/actions/runs/49123692584) ·
[Earlier release-branch report](https://github.com/MisterVVP/a2a-cpp/actions/runs/47300973394/artifacts/15824672111)

The v0.6.0 release sign-off is
tracked in [#330](https://github.com/MisterVVP/a2a-cpp/issues/330). For SDK
installation and performance evidence, see the [release notes](../releases.md).
The main [CI workflow](https://github.com/MisterVVP/a2a-cpp/actions/workflows/ci.yml)
also exercises SDK integration, interoperability, sanitizers and examples.
See [contributor validation](../contributing/validation.md) for local SDK checks.
