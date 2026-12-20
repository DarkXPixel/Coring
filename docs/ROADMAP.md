# Roadmap

## 1. Definition of "production-ready"

| Tier | Qualification outcome | Gate |
| --- | --- | --- |
| T1 Usable | TCP relay, HTTP/1.1, static files, downstream and upstream TLS, graceful drain and component reload | M6 |
| T2 Hardened | Bounded resources, strict HTTP translation, defensive tests, observable pressure and a scoped seven-day soak | M7 |
| T3 Full release | TCP and UDP relay plus HTTP/1.1, H2 and H3 in both directions. Mixed traffic, nine HTTP pairings and an integrated seven-day soak | M10 |

Approve numerical targets against deployment hardware before qualification. Historical comparison targets were at least nginx's requests/core for small keep-alive requests on equal cores, comparable p99.9 at 60% saturation, zero failed requests during reload and under 10 KB per idle connection. These targets remain unqualified until the profile, threshold and measurement have been recorded. [Performance contract](PERFORMANCE.md)

## 2. Where we are

| Milestone | Current state and evidence boundary |
| --- | --- |
| M0–M2 | Closed at recorded scope. Layering, CI, the real/FakeRing seam, worker lifecycle, daemon, Unix CLI, access logs and NUMA tooling exist. |
| M3 | TCP relay implementation closed. Loopback and churn evidence is available. Physical-link acceptance and optional splice remain deferred. |
| M4 | HTTP/1.1 closed at recorded scope. The current-harness one-hour fuzz refresh is deferred. |
| **M5** | **Open.** Inbound HTTP/1 TLS 1.3, prepared certificates, counted transport and rotating tickets exist. M5.03 is complete. Listener capacity, scaling, integrated deployment qualification and upstream TLS are open. |
| M6–M7 | Partial foundations exist for config reload and hardening. Transaction, pressure and general Exchange gates are open. |
| M8–M10 | Mandatory release work. H2/H3 placeholders, UDP relay and multiprotocol qualification are outside the verified implementation. |

**Implemented** identifies code reachable from its supported entry point. **Verified** requires named passing checks and their scope. **Qualified** requires all mandatory functional, safety, resource, security and performance gates on the approved profile. **Released** requires supported binaries, configuration, operating procedures and a release record. [Audit and historical evidence](../TODO.md#m0m5-technical-audit)

The historical security and performance evidence has the following scope. New deployment gates apply to future changes through their named backlog owners.

| Foundation | Security or correctness evidence | Performance or resource evidence |
| --- | --- | --- |
| M0 | Compile and link isolation, warnings and CI guard the module boundaries. | The skeleton has no standalone traffic qualification. Use the first safe runnable profile for comparisons. |
| M1 | Seeded completion ordering and handle reuse cover normal closure. Forced-stop kernel ownership belongs to M5.03. | Count outstanding operations, slots and provided buffers. Compare loop service under CQ backlog in M5.07. |
| M2 | Authentication and bounded control clients, signal drain and listener ownership have recorded tests. | Preserve the echo scaling results. Reload responsiveness with a stalled worker belongs to M6.03. |
| M3 | Preserve integrity, half-close and bounded slow-reader coverage. | Keep the reported churn and loopback results. M7.02 owns physical-link evidence. |
| M4 | Preserve strict framing, static path and trailer regression results. | Keep the historical HTTP/1 comparison and fuzz harness versions. M5.05 and M7.02 own fresh density and hardening profiles. |

## 3. Milestones

Time estimates in historical headings are retained for reference. Each future milestone needs its own security and performance evidence. M0–M4 keep their historical closeouts. M5 owns the runtime defects found in those foundations. [Dependencies and acceptance owners](../TODO.md#active-development-backlog)

### M0 — Triage ✔

New tree `coring5/` with per-module libraries, warnings-as-errors, sanitizer
presets, CI, layering check. The known Coring4 defects were fixed _by
construction_ in the new code rather than patched (list in MIGRATION.md).
Legacy targets remain separately buildable. Their relocation is deferred.

### M1 — I/O core (finish)

Production and FakeRing share the compile-time worker seam. Seeded schedules verify final-CQE reaping, pool and buffer recovery, zero stale own events and zero in-flight work at normal closure. M5.03 extends this proof to forced shutdown. [Lifecycle evidence](../TODO.md#m0m4-closeout)

### M2 — Runtime (finish)

The worker group, per-worker listeners, mailbox, signalfd, control server with bounded nonblocking clients, log writer and topology helper are implemented. Graceful signal drain and echo scaling were measured. The control callback can still wait for reload ACK. M6.03 owns responsive transaction status under a stalled worker. [M2 evidence](../TODO.md#milestone-status)

### M3 — L4 TCP proxy (2 wk)

Non-blocking connect with `LINK_TIMEOUT`; `UpstreamPool` (numeric endpoints from
the snapshot; round-robin, then least-connections; passive health ejection);
`ChunkQueue` (was `RelayQueue`) with watermarks and half-close; idle timeouts; optional splice
strategy. Config: `protocol = "l4"`, `upstream = "<name>"`.
Acceptance: slow-reader test keeps RSS bounded; 1M-connection churn leaks no fds
or slots; iperf3 through the proxy is limited by the NIC/loopback.

**Status:** implemented (`L4Conn`, `ChunkQueue`, `ChunkPool`, `UpstreamPool`,
`net/UpstreamDialer`, `[[upstream]]` config; ADR 0009, which is scoped to L4
only). Covered by `tests/coring5/integration/l4_test.cpp`
(relay integrity, 8 MiB with tiny watermarks, half-close, upstream close,
refuse/retry/ejection/panic, connect timeout, reset, churn, slow reader bounded
by chunk high-water mark, idle timeout, drain, reload) and `unit/relay_test.cpp`.
One-million-connection churn and loopback iperf3 measurements are recorded in
the [closeout record](../TODO.md#audit-verification-2026-11-23). Physical-link
acceptance and optional `splice` are deferred.

### M4 — HTTP/1.1 (5–6 wk)
[ADR 0010](adr/0010-m4-exchange-layer-sessions-tls-static.md) was accepted.
[EXCHANGE.md](EXCHANGE.md) specifies the Exchange state machine, BodyStream
credit rules and trailers. The design model is `tools/exchange_model.py`.

Body framing (Content-Length, chunked decoder as a state machine, trailers),
response serializer, server session (pipelining policy, keep-alive,
`Expect: 100-continue`), router integration through `config/Routes` and
`ConfigSnapshot`, handlers: `Respond`/`Redirect`/`StaticFile`/
`ReverseProxy` (hop-by-hop stripping, `X-Forwarded-*`, chunked, Upgrade/WebSocket,
upstream keep-alive reuse with liveness probe, retries only for idempotent
methods **and** only before any byte was sent). Static files use per-open
`statx`, bounded reads, `Range`, `ETag`/`If-Modified-Since`, and path-escape
tests.
Acceptance: parser fuzz clean for 1 h; the request-smuggling corpus is rejected;
first benchmark vs nginx recorded.

<a id="m5--tls-3-wk"></a>

### M5 — TLS and runtime safety

Keep the implemented TLS 1.3 ingress and inline transport. **M5.03 is the first runtime implementation.** M5.15 captures original baselines alongside A and C where safe. An unsafe or unsupported scenario is recorded and first measured on the earliest safe revision. Safety fixes proceed immediately.

| Phase | Dependencies and intermediate exit |
| --- | --- |
| M5-A — Runtime safety and correctness | Complete. M5.03 quiescence, M5.04 listener reservation, [M5.09 limits](../TODO.md#m5-09) and [M5.14 generation retirement](../TODO.md#m5-14) are independently accepted. |
| M5-B — Memory architecture and resource scaling | [M5.01](../TODO.md#m5-01) remains open. M5.03 and M5.14 satisfy its dependencies. [Early Batch II-A](../TODO.md#m5-01-batch-ii-a) is independently accepted as a library. TOML V1–V6 qualification is the next required gate. Production integration will reconcile local generation reservations in one process ledger. M5.02 requires the I/O proof, ledger, limit contract and baseline disposition. M5.05 moves responder storage out of idle HTTP/1 slots. |
| M5-C — Cryptographic backend research | Start M5.10 on the existing runtime alongside A and B. Attribute shared synchronization, actual waits, allocator ownership and retained mappings. Establish feasibility before backend-specific scaling work. |
| M5-D — Scalable and bounded TLS runtime | M5.06 proves application-data exchange at 63, 64, 65 and 1,024 simultaneously established sessions on one worker, including admission, idle progress, reuse and bounded work. M5.07 budgets all worker classes and measures indivisible calls. M5.08 protects admitted work. Repeat M5.10 on the integrated runtime. |
| M5-E — Complete upstream TLS | M5.11 verifies trust and peer identity. M5.12 pools complete sessions, fences incompatible idle sessions on worker apply and preserves active operations. M5.14 supplies retirement within M5. |
| M5-F — Production qualification | M5.13 exercises both TLS hops on the sole [approved physical CachyOS host](OPERATIONS.md#approved-deployment-profile). Require policy, interoperability, shutdown, overload, rotation, resource and latency gates. |

[M5.15](../TODO.md#m5-15) has no prerequisite and can proceed with M5.01. The [M5.10 early research checkpoint](../TODO.md#tls-research-checkpoint) can also proceed independently. The final M5.10 qualification still follows M5.06–M5.08.

A kept-listener rotation must sustain valid handshakes. Include forced allocation failure, secure verification failure, full/resumed throughput, record throughput and worker tails. Deployment backend and numerical thresholds remain open. Keep kTLS optional and measure inline handshake cost before considering offload. [M5 tasks](../TODO.md#m5-03) · [Backend gates](ARCHITECTURE.md#tls-backend-qualification)

### M6 — Config manager (finish) (3 wk)

M6.01 diffs effective listeners, routes, upstreams and TLS material. M6.02 generalizes retirement, M6.03 exposes transactions through the existing daemon/CLI, and M6.04 qualifies graceful reload at 70% of saturation. Require zero failed valid requests and resets on kept listeners, bounded retention and approved latency. Serialized prepare → commit → acknowledge → retire provides per-worker application until full ACK. Timeout returns PENDING and DEGRADED with worker progress. Status and shutdown stay available. Removed listeners stop accepting and drain admitted work to its configured deadline.

M6.05 qualifies legacy ticket invalidation on every accepted reload (all) and explicit policy-scoped invalidation (affected), independent key rotation and authenticated global/selective revocation. Existing configurations use all. Recommend affected for new profiles after qualification. Separate config generation, effective TLS policy generation and key epoch. [Reload contract and migration](CONFIG_AND_RELOAD.md#ticket-invalidation-and-migration)

### M7 — Hardening (3 wk) → T2

M7.01 gives Exchange independent endpoints, owned metadata, distinct stream budgets and shared HTTP semantics. M7.02 qualifies TCP/HTTP/1 limits, slow peers, parser fuzzing, static paths, per-peer admission and service sandboxing. Include chunk decoding, static-path normalization, config and TLS/SNI input in the fuzz corpus. Retain the scoped seven-day hardening soak with fault injection, physical NIC and updated fuzz evidence. Compare density, stalls and reload latency against the approved profile. [Exchange](EXCHANGE.md#protocol-independent-exchange) · [Security gates](SECURITY.md)

<a id="m8--http2-optional-45-wk"></a>

### M8 — HTTP/2

M8.01 delivers ingress and M8.02 multiplexed upstream sessions with nghttp2. Require conformance, interoperability, consumption-based flow control, stream isolation, GOAWAY draining and trust-scoped reuse. Exercise Rapid Reset, control-frame load and HPACK/header limits against worker CPU, memory and tail budgets.

<a id="m9--udp-relay-optional-2-wk"></a>

### M9 — UDP relay

M9.01 owns counted `recvmsg`/`sendmsg`, including multishot receive when supported and a single-shot fallback. M9.02 owns the upstream socket and return endpoint per flow, response routing and aggregate amplification accounting. Verify echo and DNS-style asymmetric-service profiles, datagram boundaries, classified drops, per-source and per-listener caps across workers, slow peers and TCP/TLS/HTTP progress under UDP pressure. Record packet rate and per-flow fairness.

<a id="m10--http3-optional-8-wk-largest-risk"></a>

### M10 — QUIC, HTTP/3 and release

M10.01 qualifies ngtcp2, the full crypto adapter, CID ownership, migration, path validation and bounded loss recovery. Exercise worker-routable CIDs with Linux reuseport eBPF steering, the contracted QUIC interop-runner cases and UDP GSO/GRO with measured capability fallbacks. M10.02 and M10.03 deliver H3 ingress and egress with nghttp3. Require independent peers, address-validation, replay, QPACK and stream-pressure gates. M10.04 requires every pairing below.

| Downstream / upstream | HTTP/1.1 | HTTP/2 | HTTP/3 |
| --- | --- | --- | --- |
| HTTP/1.1 | Required | Required | Required |
| HTTP/2 | Required | Required | Required |
| HTTP/3 | Required | Required | Required |

Exercise streaming, heads, trailers, cancellation, pressure, reuse/multiplexing, upstream failures, timeouts, reload, trust changes, malformed traffic and recovery for each applicable pairing. Run TCP relay, UDP relay and all three HTTP versions together for the integrated seven-day soak. Require the approved workload, stable resources, classified failures and bounded tails. [Release qualification](PERFORMANCE.md#release-and-soak)

## 4. What the skeleton already covers vs. the original plan

| Original plan item                                       | State                                                                                     |
| -------------------------------------------------------- | ----------------------------------------------------------------------------------------- |
| Split CMake into module libraries; sanitizer presets; CI | done (`src/coring5/CMakeLists.txt`, `CMakePresets.json`, `.github/workflows/coring5.yml`) |
| Fix `SessionStorage` free-list bug                       | fixed in `HandlePool`; regression test `EveryIndexIsHandedOutExactlyOnce`                 |
| Fix provided-buffer `len` argument                       | fixed in `BufferRing::recycle`                                                            |
| Ring destructor / SQ-full handling                       | `Ring::~Ring` calls `io_uring_queue_exit`; prep functions return `bool`                   |
| Fix `Worker::on_io` fall-through                         | new `Worker::dispatch` switch; one handler per `OpKind`                                   |
| Fix `Listener2`                                          | split into `ListenerSpec` (config) + `create_tcp_listener` (socket); no UB path           |
| Layering enforced                                        | `tools/check_layering.py` + CI job                                                        |

## 5. Risks

| Risk | Evidence or gate |
| --- | --- |
| Kernel-visible storage outlives a connection, early fd reuse or missed CQE | M5.03 owner matrix and FakeRing plus real io_uring on minimum and deployment kernels. Restricted-host skips remain blockers. |
| Allocator fragmentation, retired generations or indivisible library work stall a worker | M5.01, M5.07, M5.10 and M5.14 charge transitive ownership and measure per-call cost and wait duration. |
| A removed reuseport member loses its accept queue | Preserve kept sockets and drain removed listeners. Prepare resources before publication. |
| UDP or multiplexed streams consume shared progress resources | Independent admission, finite aggregate quotas and co-load qualification in M8–M10. |
| A crypto dependency or adapter update invalidates prior measurements | Pin supported builds and rerun ownership, security, interoperability and latency gates on updates. |

## 6. Known gaps in the current skeleton (be honest)

The [source audit](../TODO.md#m0m5-technical-audit) records implementation gaps and their acceptance owners. Accept errors such as EMFILE currently retry on a tick. An unrecoverable ring-enter error delegates recovery to the supervisor. Production SLOs and representative physical-link results are outstanding. The engineering records in TODO include local successes and failed backend experiments.
