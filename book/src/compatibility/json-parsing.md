# JSON parsing

The SDK uses simdjson 3.0+ for JSON syntax, UTF-8 validation, SDK message decoding,
and transport envelopes. This is a required core dependency even with
`A2A_ENABLE_SIGNING=OFF`. OpenSSL remains optional. No public SDK signature exposes
simdjson types. Protobuf continues to serialize messages.

## Parsing inventory

| Entry point | Implementation and remaining conversions |
| --- | --- |
| `core::JsonToMessage` | Shared simdjson validation followed by reflection-based decoding of ordinary SDK fields. Both protobuf and JSON field names work. Unknown-field and strict-null/duplicate options are preserved. |
| Agent Card discovery (including discovery for gRPC) | Shared decoder; the verifier still receives the original, complete JSON before typed decoding, preserving unknown signed fields. Native gRPC messages use protobuf wire decoding. |
| HTTP+JSON requests, responses and errors | Existing binding validation and error tagging call the shared decoder; `google.rpc.Status` and metadata remain protobuf messages. |
| JSON-RPC client unary results, errors and SSE | Shared envelope parser; the original result JSON is decoded directly. Removed intermediate protobuf `Struct`/`Value`, result replacement, and separate ListTasks/SSE scanners. |
| JSON-RPC server requests and push configurations | Shared envelope parser; original `params` JSON reaches the shared decoder. Removed the transport's flat-message reflection parser. IDs retain their existing protobuf `Value` representation for outgoing envelope serialization. |
| JSON-RPC ListTasks binding parameters | Shared simdjson-to-`Struct` conversion followed by the existing binding-specific filters and validation. This `Struct` remains to preserve binding errors and legacy parameter semantics. |
| HTTP+JSON and JSON-RPC SSE event bodies | Shared message decoder. SSE framing remains in `SseParser`, which parses event framing rather than JSON. |
| Push-notification configuration payloads | Shared decoder through each binding; delivery serializes task payloads and does not parse callback bodies. |
| `Struct`, `Value`, `ListValue` | simdjson-to-protobuf conversion; these objects are the actual application data model, rather than an intermediate representation of a typed message. Numbers retain protobuf `Value`'s binary64 semantics. |
| Bytes, uncommon numeric scalar types, non-string map keys and well-known messages | Protobuf's semantic decoder on original JSON tokens. This deliberately retains base64 variants, exact int64/range rules, timestamps, durations, wrappers, `Any` and FieldMask behavior without reimplementing those codecs. Bytes use the protobuf wrapper decoder only for that field; uncommon numeric types and non-string maps use the fallback for their message subtree. Quoted/exponent int32 tokens use the protobuf wrapper decoder. Null-bearing typed messages retain protobuf decoding because supported protobuf versions differ on null container entries; strict SDK validation runs first. |
| Outgoing JSON-RPC serialization | Existing protobuf `Value` bridges remain where envelope writers require them; parsing these generated payloads uses the shared implementation. Serialization redesign is outside this migration. |
| Signed Agent Cards | The existing signing parser and dedicated RFC 8785 serializer remain. simdjson does not implement JCS; general parsing never reconstructs the input used for signature verification. |

The former public structural range helper `a2a/core/json_value.h` was removed with
its custom grammar, tests and scanner-only benchmarks. SDK transports no longer
need it.

## Ownership and input policy

Each internal document exclusively leases a DOM parser from a thread-local cache.
Nested/reentrant parses acquire separate parsers; there is no process-wide lock.
The on-demand cursor owns padded input and its own parser. DOM storage and cursor
views never escape into SDK results or application callbacks. Returned protobuf
messages and envelope JSON strings own their data.
Each cache retains at most one parser with input capacity up to 1 MiB. Larger
documents remain supported, but their DOM and on-demand parsers are released
after use instead of retaining their large buffers on worker threads.

The complete input is validated before decoding or skipping unknown fields. A
second on-demand pass reads original tokens for typed payloads and subtree
fallbacks, avoiding binary64 rounding of decimal integers during extraction.
JSON-RPC envelopes must be objects and reject duplicate decoded member names,
including escaped spellings. Typed strict parsing also rejects duplicate known
fields/aliases in nested messages. Ordinary typed decoding keeps the last
occurrence of repeated and message fields, replacing earlier arrays or objects
even when the last occurrence is empty. Ordinary message fallbacks reject
duplicate known fields instead of depending on version-specific merging.
Protobuf data maps retain their normal map semantics. Binding-specific null restrictions remain in place; ordinary protobuf
nulls leave fields unset.

Inputs are limited to 64 MiB and nesting depth 128. Malformed JSON, trailing data,
invalid UTF-8 and numbers outside simdjson's supported numeric range return
`Error::Serialization`; transports retain their HTTP status, transport tag and
binding-specific error mapping. Protobuf numeric fallback receives original tokens,
so rounding cannot make an invalid integer acceptable. Signing retains its own
stricter JCS number policy and existing limits.

## Validation and benchmarks

The shared golden/parity fixtures exercise aliases, enums, int32/exponent limits,
int64 precision, bytes, timestamps, metadata, nulls and oneofs. Existing transport,
streaming, discovery and signing suites exercise the migrated entry points.
Cross-binding scenarios include binary parts and null/list metadata.

The parsing benchmarks include small messages, Agent Cards, task lists, SSE event
messages, and a task with 256 additional history messages and a 16 KiB binary artifact. Client and
server benchmarks measure binding processing separately from parser-only timing.
