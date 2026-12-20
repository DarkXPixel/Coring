## Quick Reference (TL;DR)

- Linux >= 6.1, thread-per-core share-nothing; one pinned `Worker` + one `Ring` (SINGLE_ISSUER) per core.
- Layering: one lib `coring5_<module>` per module, deps downward only (`tools/check_layering.py` + CMake).
- Modules: `base`, `mem` (`HandlePool`, `Region`, `ChunkPool`, `ChunkQueue`), `config`, `obs`, `http` (`BodyStream`), `io`, `net`, `proto/{http1,l4,http1conn,http2,http3}`, `upstream`, `control`, `runtime`.
- Kernel-free modules (testable anywhere): `base`, `mem`, `config`, `http`, `proto/http1`, `upstream`.
- Threads: control thread (signalfd, ConfigManager, ControlServer) + N workers; edges: `Mailbox`, `ReloadAck`, metric shards.
- Worker: `init()` (pin, Ring, BufferRing, TimerWheel, pools, arm mailbox+tick) then a loop that selects non-waiting submission when local Exchange/TLS work is ready, reaps CQEs, advances timers, services ready work, reaps closed owners and publishes buffers.
- Dispatch: switch on `OpTag::kind()`, then `OpTag::pool()` into static `ConnPool<T>`; no virtual calls.
- `OpTag` = gen:32|index:20|kind:5|pool:4|aux:3; aux: `kAuxConnection`/`kAuxWorker`/`kAuxPeer`.
- Conn lifecycle: Active -> Draining -> Closing -> Closed -> reaped. Types embed `ConnCore core`; concept `ConnectionType` (`start`, `on_cqe`, `on_timer`, `on_drain`).
- Conn types: `EchoConn`, `L4Conn`, `Http1Conn`, `Http2Conn` and `Http3Conn` placeholders. Serving listeners currently support echo, L4 TCP and HTTP/1.
- I7 requires zero system-heap fallback while serving. Current pools are fixed at startup. M5.02 adds prepared segments under a resource ceiling. Provided-buffer leases are move-only and timers are intrusive.
- Errors: `Result<T>=std::expected<T,Error{Errc,sys}>`; cold paths use `std::string`; `terminate` only on `io_uring_enter` failure in `Worker::run`.
- Backpressure (I6): bounded queue per direction, `limits.queue_high/low_watermark`; ENOBUFS = retry/shed; half-close flush then `shutdown(SHUT_WR)`.
- HTTP/1 uses a strict sans-I/O parser. Downstream TLS uses OpenSSL with custom bounded BIOs. M8 selects nghttp2 and M10 selects ngtcp2 and nghttp3, subject to the qualification gates below.
- Metrics: `WorkerMetrics` incl. `stale_events` (must be 0), `conns_rejected`, `sq_full`, `cq_overflow`, `loop_ns`.
- Control socket: 0660, `SO_PEERCRED`.
- Sections: 2 layering, 3 threads, 4 worker loop/OpTag/lifecycle, 5 memory, 6 errors, 7 data path, 8 protocols, 9 observability, 10 security.

# Architecture

## 1. Goals and non-goals

Goals: a correct, observable, hot-reloadable proxy for HTTP/1.1, HTTP/2,
HTTP/3, and raw TCP/UDP, built on `io_uring`, one pinned thread per core, no
shared mutable state between workers on the data path.

Non-goals: Windows/macOS; kernels older than 6.1; a plugin/scripting system;
caching/WAF/rate-limit zones (revisit after Tier 2); writing our own TLS, HPACK
or QUIC; multi-process clustering (one process + systemd restart is enough).

## 2. Layering

One static library per module (`coring5_<module>`). Links go **downward only**.
`tools/check_layering.py` verifies the `#include` graph matches (CI job
`layering`); CMake verifies the link graph. An illegal dependency fails one of
the two.

```mermaid
flowchart TD
  apps["apps: coringd, coringctl"] --> runtime
  runtime --> control
  runtime --> proto_l4
  runtime --> net
  runtime --> io
  runtime --> config
  runtime --> obs
  handlers --> proto_http1
  handlers --> upstream
  proto_l4 --> io
  proto_l4 --> net
  net --> tls
  net --> io
  net --> upstream
  io --> mem
  io --> config
  io --> obs
  proto_http1 --> config
  http --> mem
  http --> config
  mem --> base
  config --> base
  obs --> base
  upstream --> base
  upstream --> config
  tls --> base
```

| Module                                          | Responsibility                                                                      | Depends on kernel `io_uring`? |
| ----------------------------------------------- | ----------------------------------------------------------------------------------- | ----------------------------- |
| `base`                                          | `Result`/`Error`, `Handle`, `Endpoint`, `ReloadAck`, time types                     | no                            |
| `mem`                                           | `HandlePool` (generation handles), `Region` (mmap slab), `ChunkPool` + `ChunkQueue` (relay/body queues) | no                |
| `config`                                        | Snapshot types, TOML loader, validator, diff                                        | **no** (testable anywhere)    |
| `obs`                                           | Per-worker metric shards, histograms, SPSC ring, access-log record                  | no                            |
| `http`                                          | Sans-I/O `Exchange`, bounded `BodyStream`s, and protocol-neutral handler logic      | **no** (testable anywhere) |
| `io`                                            | `Ring`, `BufferRing`, `OpTag`, `TimerWheel`, `ConnCore`, `ConnPool<T>`, `IoContext` | yes                           |
| `net`                                           | Listener sockets, `UpstreamDialer`, TLS TCP transport and the idle upstream cache   | transport and dialer via `io`         |
| `proto/http1`, `proto/http1session`              | Sans-I/O HTTP/1 parsing, framing, serialization and server session                 | no                            |
| `proto/l4`                                      | `EchoConn` (reference), `L4Conn` (TCP relay, M3; queues are `mem/ChunkQueue`); UDP relay (M9)     | via `io`                      |
| `proto/http1conn`, `proto/http2`, `proto/http3` | `Http1Conn` drives the HTTP/1 session and handlers. HTTP/2 and HTTP/3 are stubs.    | via `io`                      |
| `upstream`                                      | `UpstreamPool`: backend pick, passive health, reload epochs (M3)                    | no                            |
| `tls`                                           | Implemented downstream sans-I/O OpenSSL adapter, bounded BIOs and session tickets.                         | no                            |
| `handlers`                                      | Static-file root preparation and pinned-root access                                 | via `io`                      |
| `control`                                       | Unix-socket admin server                                                            | no                            |
| `runtime`                                       | `Worker`, `WorkerGroup`, `Mailbox`, `ConfigManager`, `Daemon`                       | via `io`                      |

`config`, `http`, `mem`, `proto/http1` and `proto/http1session` remain independent
of `io`. Keep the CMake link graph and include allowlist aligned.

## 3. Threads

```
main/control thread                      N worker threads (pinned, 1 ring each)
────────────────────                     ─────────────────────────────────────────
signalfd (SIGHUP/TERM/INT)               Ring (SINGLE_ISSUER, DEFER_TASKRUN if available)
ControlServer thread                     BufferRing (provided buffers, one slab)
ConfigManager: parse, validate,          HandlePool<Connection>, HandlePool<ListenerSlot>
  bind sockets, build snapshot           TimerWheel (intrusive nodes)
                                         shared_ptr<const ConfigSnapshot>
        │  Mailbox (fixed lanes+eventfd)  ▲   Reload results and ticket ACKs
        └──────────────────────────────────┘   WorkerMetrics shard (single writer)
```

- **Workers share nothing mutable.** Cross-thread edges: the mailbox
  (control→worker, cold), reload results and ticket ACKs (worker→control), and metric shards
  (single writer per shard, relaxed atomics, read by the control thread).
- **I5 requires infallible publication.** Config, socket binding, backend resolution and certificates are prepared before publish. Workers reserve concrete listener slots and control reserves delivery lanes before publication. [Reload protocol](CONFIG_AND_RELOAD.md#3-the-reload-protocol)
- **Startup is two-phase.** `WorkerGroup::start()` creates each `Worker` _on its
  own thread_ (invariant I1), waits for every `init()` result, and only then
  releases all workers to run. If any worker fails (pin, ring, buffer ring) all
  threads are joined and the first error is returned.
- **Signals** are blocked in every worker thread and handled by the main thread
  through `signalfd`.
- A helper thread for slow work (TLS handshakes, cold `open/stat`) is _not_
  added speculatively. Add it only when the loop-stall histogram
  (`coring_loop_ns_p999_upper_bound_max`) says it is needed, and document the
  exception.

## 4. The worker loop

```
init():  pin(cpu) → Ring::create → BufferRing::create → TimerWheel → pools
         → arm mailbox poll (multishot) + tick (timeout)
run():   loop:
           ready Exchange/TLS work → submit_nowait(), otherwise submit_and_wait(1)
           ctx.now = now()
           reap CQEs → dispatch (by OpTag kind)
           timers.advance(now) → Connection::handle_timer
           retry deferred cancels
           reap_closed()          // destroy Closed connection and listener slots
           buffers.publish()      // one tail store per iteration
           check shutdown progress, rearm infrastructure outside Stopping
           metrics: loop_iterations, buffers_free, sq_full, cq_overflow, loop_ns
```

Dispatch is one switch on `OpTag::kind()`; connection CQEs then switch on
`OpTag::pool()` into a statically typed `ConnPool<T>`, which does one lookup
`HandlePool::get(handle)` and calls `T::on_cqe` directly (no virtual calls).
A failed lookup increments `stale_events`, which must stay at 0 (see
INVARIANTS.md).

### Worker shutdown

A shutdown message moves the worker from Running to Draining and stops listener admission. At the drain deadline the remaining connections move to Closing. A worker that finishes its connection drain early also enters Stopping. Stopping cancels mailbox poll and tick, keeps processing CQEs and ready cleanup, and waits in bounded enter calls independent of tick. Queue saturation defers cancellation while owners stay live. Both startup rollback and ordinary shutdown use the issuing thread to drain armed requests.

After terminal completion, the worker reaps closed slots and returns attached storage and leases. It verifies empty ring queues and buffer reconciliation, unregisters the provided buffer group and then returns. Ring teardown precedes release of the provided backing slab. TLS sessions return their transport slots before the arena is retired. Reaching the recovery deadline with unresolved owners triggers process fail-stop. Linux process exit reclaims those owners without ordinary C++ teardown. [I/O ownership and quiescence](INVARIANTS.md#io-ownership-and-quiescence)

### Bounded cooperative scheduling

M5.07 extends today's Exchange budget and local TLS readiness test to the whole worker. Classify all time on the owner thread. **Serving** includes admissions, failure paths, protocol and allocator calls, CQEs and bounded handoffs. **Idle event waiting** may enter the kernel to wait after submitting pending work and checking all locally runnable sources. **Cold initialization** occurs before admission and can warm thread-affine state. **Configuration preparation** reserves, builds and validates outside serving. **Retirement** moves expensive destruction off the worker after its pins and kernel borrows end. Work performed inside a serving iteration counts against that iteration regardless of its origin.

| Work class | Unit and continuation | Saturation and progress rule |
| --- | --- | --- |
| Control and prepared handoffs | Commands or segment installs, bounded inbox and cursor | Reserve space for stop, ACK and returns. Refuse new preparation before delivery capacity runs out. |
| CQEs, SQ submission and provided buffers | CQEs per batch, SQEs per submission, returned IDs per publication | Advance only consumed CQEs. Preserve backlog and retry enter/flush on recoverable pressure. Submit required cancels and publish recycled buffers every eligible iteration. Never discard mandatory completions. |
| Timers and closing connections | Expirations, wheel slots and reap items, resumable cursors | Keep overdue timers runnable, measure lateness, reserve close progress. Drain and shutdown walks also need slices. |
| Active connections and exchanges | Ready handles, bytes and steps per endpoint, deduplicated level hints | Round-robin active work and carry unread readiness forward. Recheck state after a wake. Reserve endpoint progress under admission pressure. |
| TLS handshakes and records | Separate ready queues, calls and bytes per visit | Limit new handshakes first. Rotate active records and bound retry work. Preserve alert and shutdown capacity. |
| New admission | Connections, requests, streams or flows per pass | High/low hysteresis, finite queues and classified rejection. Apply per-class and worker ceilings before creating expensive state. |
| Deferred frees and segment/generation reclamation | Objects, bytes and empty segments per slice | Reserve a return slot before acquiring the object. Back off admission when the return backlog grows. Worker handoff has a bounded cost. |
| Future H2, UDP and QUIC | Streams, flows, datagrams, crypto and timer steps per owner | Use protocol-specific queues and separate credits. Ensure an always-ready peer or protocol cannot monopolize CPU, buffers or the common reserve. |

Each class has a finite queue, item/byte budget, elapsed-work observation, continuation and starvation check. Budget exhaustion leaves work explicitly runnable. Select phase order and service weights from measured deadline, latency, fairness and I/O progress on the approved profile. Include the maximum indivisible TLS, protocol-library and allocator call under representative and adversarial load. Counted calls can still overrun an iteration. An unexplained violation blocks qualification. These are measured service objectives on general-purpose Linux. [Performance profiles](PERFORMANCE.md) · [Scheduler metrics](OPERATIONS.md#resource-and-scheduling-metrics)

### Completion tag (`io/OpTag.hpp`)

```
63            32 31          12 11     7 6      3 2     0
+---------------+--------------+--------+--------+-------+
|      gen      |    index     |  kind  |  pool  |  aux  |   explicit shifts, not bit-fields
+---------------+--------------+--------+--------+-------+   (bit-field layout is implementation-defined)
   32 bits          20 bits      5 bits   4 bits   3 bits
```

Capacity is therefore ≤ 2^20 slots per pool, with at most 16 pools (`PoolId`:
echo, l4, http1, http2, http3 today) and 32 operation kinds; both limits are
`static_assert`ed against the enums in `io/OpTag.hpp`. `aux` (0..7)
distinguishes e.g. a connection's own cancel (`kAuxConnection`) from a listener
removal cancel (`kAuxWorker`) or a peer-fd cancel (`kAuxPeer`).

### Connection lifecycle (`io/Connection.hpp`)

```mermaid
stateDiagram-v2
  [*] --> Active
  Active --> Draining: begin_drain (reload / shutdown)
  Active --> Closing: close(reason)
  Draining --> Closing: close(reason)
  Closing --> Closed: inflight == 0 → fd closed
  Closed --> [*]: Worker::reap_closed() destroys the slot
```

There is **no polymorphic base class**. Each connection type (`EchoConn`,
`L4Conn`, `Http1Conn`, `Http2Conn`, `Http3Conn`) embeds a public `ConnCore
core` and provides `start`, `on_cqe`, `on_timer`, `on_drain` (checked by the
`ConnectionType` concept), wrapping _every_ ring submission in
`core.counted(...)`. `ConnCore` owns the fd, the timer node, the in-flight
counter and the close sequence (cancel → wait → close). Details and rationale
in INVARIANTS.md (I2, I3).

```
Worker ── ConnPools ──┬─ ConnPool<EchoConn>   capacity = pool_capacity[echo]
                      ├─ ConnPool<L4Conn>     ... [l4]
                      ├─ ConnPool<Http1Conn>  ... [http1]
                      ├─ ConnPool<Http2Conn>  ... [http2]
                      └─ ConnPool<Http3Conn>  ... [http3]
```

Pool capacities are derived from the loaded configuration (listeners'
`max_connections`, optional `[runtime.pools]`, shared
`max_connections_per_worker` budget; see CONFIG_AND_RELOAD.md) and are fixed
at startup. A protocol with no listener has capacity 0 and allocates nothing.

## 5. Memory

- **I7 requires zero serving-path system-heap fallback.** The implemented `HandlePool` has fixed capacity and
  returns `{invalid, nullptr}` when full; the worker counts
  `conns_rejected` and closes the accepted fd (load shedding).
- **Provided buffers.** One `mmap` slab (`Region`, pre-faulted on the worker
  thread so pages are first-touched on its NUMA node, `MADV_HUGEPAGE` best
  effort). `buffer id → address` is `base + bid * buf_size`. `recycle()` passes
  the real buffer size as the length (the Coring4 pool passed the buffer _count_).
- **Leases.** `BufferRing::Lease` is a move-only RAII handle that recycles on
  destruction; `publish()` makes recycled buffers visible once per loop
  iteration. Never hold a lease across an idle period (I10).
- **Connection storage** is specialized per type. Each pool also pays for slot metadata, alignment and the fields embedded in that type. The current HTTP/1 object includes its largest responder alternative even while idle. [Layout measurement](../TODO.md#m0m5-technical-audit)
- **Timers** are intrusive (`TimerNode` embedded in the connection): scheduling
  never allocates and a destroyed connection can't leave a stale timer behind.

### Process memory budget

[M5.01 Batch II-A](../TODO.md#m5-01-batch-ii-a) is independently accepted as the
`coring5_runtime_memory` library. Production process-memory enforcement is pending.
The library accepts supplied limits, layouts and observations. Configuration through
`runtime.max_memory`, TOML preparation, daemon startup admission, cgroup sampling,
worker memory admission and TLS and ConfigGenerations accounting are future integration.

- **Sizing.** `MemorySize` checks byte arithmetic, alignment, rounding and exact
  integer narrowing. `MemoryPlan` uses explicit capacities and physical layouts
  to compute deterministic extent costs or conservative bounds, tracks external
  uncertainty separately and rejects missing inputs. Shared mappings count once.
- **State and admission.** One shared `BudgetState` moves through Bootstrap,
  Runtime, Closing and Closed. Closing ends new grants while outstanding owners
  retain the state for late returns. One mutex serializes multi-class admission,
  charge transitions and observation updates. A grant checks both limits before
  debiting fixed and dynamic credit together. Bootstrap separately funds dedicated
  progress credit. Embedded progress is an attribution of the physical owner's
  existing charge.
- **Ownership and release.** Move-only reservations can split before allocation.
  Materializing a split portion transfers its pending credit to a move-only backing
  charge, preserving the unspent reservation. Cancelling returns unused credit.
  Physical teardown runs outside the mutex and the physical owner confirms release
  before backing credit is returned. Abandonment publishes retirement, retained
  charge and growth inhibition in one transition. Eight quarantine slots retain
  uncertain charges with incarnation-checked receipts. At capacity, the existing
  owner retains the charge for later reconciliation.
- **External epochs.** Capture ledger identity, epoch, membership and publication
  revision before sampling. Applicable failure invalidates the current epoch even
  after a financial revision. Failure from an obsolete epoch or membership leaves
  the current observation valid. A positive sample needs a matching revision and
  trustworthy data. Recovery needs a fresh basis taken after invalidation.
  The epoch spends the external allowance once per grant. Internal returns leave
  that epoch's debit intact. Deterministic inputs use zero own-memory attribution.

The production design grants finite credits to worker-local pools so ordinary
acquisition touches only worker-owned state. Reserve the entire cost and any overlap
before preparation. Shared pins constrain release across generations while the
physical backing receives one charge.

| Budget class | Accounting treatment |
| --- | --- |
| Fixed runtime | Worker state, ring mappings, provided-buffer ring descriptors, timers, control plane, metrics, log queues and fixed config. Charge RX payload slabs in the buffer class. |
| Connections | TCP slots, downstream and upstream TLS sessions, concurrent handshakes, idle upstream sessions, UDP flows and QUIC connections. |
| Streams | Active HTTP/1 exchanges, H2/H3 streams, request/response state, owned headers, trailers and protocol metadata. |
| Buffers | RX/TX, BodyStream and relay chunks, TLS plaintext/ciphertext, QUIC CRYPTO and retransmission storage, HPACK/QPACK state. |
| Configuration generations | Prepared, active and retiring snapshots, routes, trust stores, certificate contexts and ticket keys. Include resources pinned indirectly by queued commands, active operations and retained upstream sessions. Track underlying fd/connection/allocator charges by reference. |
| Progress reserve | Untouchable by new admission. Cover outstanding I/O, mandatory protocol events, control messages, cancellation, TLS shutdown, draining, returns and retirement. |
| Kernel and external headroom | Withhold margin for kernel-controlled socket buffers and pinning, uninstrumented allocator/library overhead and accounting uncertainty. Track known registrations and mappings explicitly. Reassess the margin from independent measurements. |

Define **reserved** as outstanding authorized capacity credits, including unfulfilled preparation. **Committed** is the charged backing successfully prepared and held by Coring, including prepared, retiring and quarantined backing until release. **Used** is the occupied portion of that backing. A reserved progress allowance belongs inside the budget. Available admission credit excludes that allowance and all other outstanding reservations. Report mapped virtual bytes, process RSS and cgroup usage independently. Account deterministic pool metadata and library arenas directly. Estimate socket memory, extra kernel allocations, pinning overhead, uninstrumented library costs and allocator uncertainty separately with a safety margin. Track memlock and fd obligations in their native units. No internal ledger can predict exact RSS or all cgroup charges.

Production integration will choose a finite effective ceiling from configured `runtime.max_memory` and available host resources. For each cgroup v2 ancestor inspect `memory.max` and `memory.current`, including charges from other processes. Use remaining headroom conservatively for *additional* commitments and avoid subtracting this process's existing usage twice. Use `memory.high` as an external pressure signal for throttling and reclamation. The internal ceiling remains explicit. Also inspect allowed CPUs, NUMA nodes, `RLIMIT_NOFILE`, `RLIMIT_MEMLOCK` and actual kernel capabilities. Check overflow on sums, products, rounding and conversions. Detect falling external headroom during service, suspend growth, trim optional idle resources and resume with hysteresis. [Linux memory controller](https://docs.kernel.org/admin-guide/cgroup-v2.html)

The accepted M5.14 registry holds four total prepared, published or retiring entries and reserves up to 64 MiB for retained generation resources. Its local reservation covers snapshots, normalized route backing, ownership metadata and charged prepared C++ delivery storage. It charges shared backing conservatively in each retaining entry. Temporary preparation memory, allocator overhead, complete process RSS, TLS arenas, FD capacity and other separately funded classes have separate accounting. M5.01 must reconcile those charges in one ledger, attribute shared backing once, account for overlap and pending release, and protect the process progress reserve. [Reload lifecycle](CONFIG_AND_RELOAD.md#transaction-lifecycle)

Measured on the accepted GCC/libstdc++ build, M5.14 adds 392 B of fixed process storage against the original base. Worker (2696 B), Http1Conn (9856 B), L4Conn (528 B) and TlsTransport (288 B) sizes stay unchanged. Remediation preserves the original implementation's fixed layouts and adds 72 B of ownership metadata per prepared snapshot and 32 B per narrow route reference. The last strong public borrower performs one additional ownership decrement. Prepare and collection perform the new allocations and scans on control. No new request-path allocation or blocking synchronization was identified. These are storage and ownership measurements. Throughput and latency evidence belong to the performance gates.

### Segmented worker pools and admission

M5.02 separates initial capacity, soft admission limit and hard resource limit. Control reserves process credit, prepares a stable segment and arranges prefault/first touch on the target NUMA node outside serving. Verify placement. The owner installs only fully prepared segments between iterations within its scheduler allowance. Allocate from worker-local free lists with a bounded index lookup. Keep live addresses fixed and preserve generation history for removed indices. Validate the 20-bit OpTag index boundary. M5.06 also removes the TLS retirement walk over all slots.

Lower soft limits affect new work. Reject a hard ceiling below outstanding commitments during prepare. Detach an empty segment only after timers, queued handles, TLS pins and kernel borrows have retired. Return backing and credit after safe release. Verify concurrency, repeated growth/shrink, fragmentation, failure and process-cap contention. Preserve existing startup semantics for legacy settings. [Configuration compatibility](CONFIG_AND_RELOAD.md#capacity-and-compatibility)

M5.08 separates admission for TCP connections, TLS handshakes, established TLS sessions, upstream connections and HTTP/1 requests. M8–M10 extend the same contract to H2/H3 streams, UDP flows and QUIC connections. On memory, fd, buffer, queue, upstream or retirement pressure, throttle new work, shed optional idle resources and protect the reserve. Re-arm temporarily buffer-starved active reads only with credit, a continuation and a deadline. Demonstrate that resource release needs no allocation from an exhausted ordinary pool. On deadline select the documented protocol-level rejection, reset or close, then resume admission below the low watermark. [Protocol policies](SECURITY.md#protocol-gates)

## 6. Error model

- `Result<T> = std::expected<T, Error>` with `Error{Errc code; int sys;}` (8
  bytes, trivially copyable) on the data path. No exceptions on workers.
- Cold paths (config, startup) return human-readable `std::string` errors.
- Classes: programmer error → `assert`; per-connection error → close with a
  labelled reason (`closes{reason=...}` metric); per-worker exhaustion → shed
  load. An unrecoverable ring failure takes process fail-stop so the supervisor
  can restart the process.

## 7. HTTP/1.1 data path (M4)

Production listeners use one-shot accept. Each listener holds one worker-local credit through its target CQE and FD handoff. Rearming is bounded to 32 visits per loop, with a FIFO and a single early SQ opportunity after a pass without accept progress. One-shot uses an SQE per successful connection and can increase ring enters. Batching remains in place. Throughput and latency have not been benchmarked for this change.

The sketch covers the plaintext HTTP/1 path. The shared Exchange layer and
protocol adapter design are described in the accepted
[ADR 0010](adr/0010-m4-exchange-layer-sessions-tls-static.md).

```mermaid
flowchart TD
  A[one-shot accept] --> B[Connection slot]
  B --> C[recv, provided buffer]
  C --> D[Http1 parse_head]
  D -->|NeedMore: copy to bounded staging| C
  D -->|Done| E[ConfigSnapshot.match]
  E -->|Static| F["StaticFile: open, statx, bounded read"]
  E -->|Proxy| G[UpstreamPool: reuse keep-alive or connect]
  E -->|Respond/Redirect| H[serialize + send]
  G --> I[Relay: bounded queue per direction]
  F --> J[response done]
  I --> J
  J -->|keep-alive| C
  J -->|close| K[Closing → Closed]
```

### Backpressure (I6)

Each byte stream `src → dst` goes through one bounded queue with high/low
watermarks (`limits.queue_high_watermark` / `queue_low_watermark`, replacing
the three conflicting constants in Coring4). Rules the relay must follow:

- Pausing a multishot recv is asynchronous; data may still arrive after the
  decision to pause and must be accepted, not dropped. (Single-shot recv per
  direction in streaming phases gives natural backpressure.)
- `-ENOBUFS` on a recv means "buffer ring empty": treat as "retry later /
  shed", not as a protocol error.
- Half-close: EOF on one side ⇒ flush the queue, `shutdown(SHUT_WR)` on the
  other; close when both directions are done.
- Short sends are normal; `EchoConnection` shows the loop.
- For `SEND_ZC`, a result with `F_MORE` requires the buffer and owner to stay alive through `F_NOTIF`. A result without `F_MORE` completes the borrow. Make the
  threshold configurable and benchmark it (loopback falls back to copying).
  The implemented static-file responder issues bounded reads and sends. Measure copies and latency on that path before considering a different transfer strategy.

## 8. Protocols

Parsers, framers and crypto adapters consume bytes and expose progress. The worker owns sockets, timers and I/O completion. L4 TCP stays outside Exchange. HTTP owns two bounded BodyStreams and independently managed ingress/egress endpoints in the M7 target. Isolate connection, stream, buffer and worker time budgets across protocols. [Exchange](EXCHANGE.md#protocol-independent-exchange) · [UDP accounting](SECURITY.md#udp-relay-accounting)

| Layer | Selected implementation and boundary |
| --- | --- |
| Kernel I/O | liburing with one SINGLE_ISSUER ring per worker. Use provided buffers for eligible receives. Probe registered buffers, SEND_ZC, multishot and UDP offloads and measure copy savings against their pin and notification costs. Use counted conventional I/O when a capability is unavailable. |
| TCP TLS 1.3 | OpenSSL behind sans-I/O `TlsSession`, with a bounded BIO and counted TCP adapter. This reuses deployed TLS semantics and the current integration. Client-mode verification is M5-E. The deployment build must pass allocator, synchronization and latency gates. |
| HTTP/1.1 and HTTP/2 | Retain the strict Coring HTTP/1 parser. Use nghttp2's byte/callback API with `nghttp2_mem` and manual consumption-based flow control on both H2 roles. Worker-local adapters own serialization and stream wakeups. [nghttp2 allocator API](https://nghttp2.org/documentation/nghttp2_session_server_new3.html) |
| QUIC and HTTP/3 | ngtcp2 with `ngtcp2_mem` for transport, nghttp3 with `nghttp3_mem` for H3. Their C APIs support explicit worker-owned connection/stream state from C++23. QUIC carries TLS handshake data in CRYPTO frames and performs packet protection. Qualify the crypto helper independently. [nghttp3 allocator API](https://nghttp2.org/nghttp3/nghttp3_conn_server_new.html) |
| Configuration and control | Keep toml++ on control with immutable prepared resources. Keep coringd and the thin C++23/POSIX coringctl over the authenticated Unix socket. Parsing, formatting and command allocation stay outside serving. |
| Logging and metrics | Keep bounded SPSC access logs with an independent writer and single-writer metric shards with Prometheus rendering on control. Finite labels and sampled histograms bound collection cost. |

For QUIC, route an issued connection ID (CID) to the worker that owns the connection, including during NAT rebinding and path migration. Qualify initial packet placement, CID issuance, rotation and retirement with the selected Linux `SO_REUSEPORT` steering arrangement. A single-worker functional run leaves multi-worker routing open. M9 separately enforces UDP-wide source and listener credit across workers. [Transport qualification](../TODO.md#m10-01) · [UDP accounting](SECURITY.md#udp-relay-accounting)

### TLS backend qualification

M5.10 begins on the existing adapter. Pin library release/build IDs, compile options, provider and CPU features. Separate cold init, control preparation, full and resumed handshakes, first/steady records and retirement. For each synchronization object record identity over its lifetime, purpose, owner (process, provider, library context, SSL_CTX, SSL session or thread), stacks on every accessing thread, frequency, lock mode, contended waits, off-CPU time, throughput and tails. Shared address observations alone establish access. Correlate actual contention separately.

Trace every allocation site, charge, retaining reference and free thread, including fallback paths beyond allocator hooks. Cover encryption/decryption, resumption, KeyUpdate, alerts, certificate validation, handshake and allocation failures, shutdown, destruction, certificate replacement and repeated retirement. Record outside-hook libc/provider calls, memory syscalls, unobserved locks, trace loss and positive controls. A zero count supports only the observed phase, workload, build and event coverage. Preserve the historical 92-block result and scratch builds that reclaimed arenas. Vary worker-local OSSL_LIB_CTX, provider isolation, cold preparation, certificate and backend lifetimes, owner-thread OPENSSL_thread_stop_ex where applicable, deferred foreign frees and context/provider/arena destruction order. Determine which survivors are bounded process state and which must retire with a generation. [Historical experiments](../TODO.md#deployment-qualification) · [OpenSSL context lifetime](https://docs.openssl.org/3.5/man3/OSSL_LIB_CTX/)

Require zero serving system-heap fallback, zero steady-state cross-worker mutex/rwlock use and zero blocking serving calls. Repeated handshakes and rare worker callbacks still count as serving. Global cold initialization is allowed. Require bounded deferred frees, deterministic allocation failure, accounted process-lifetime storage and release of retired-generation obligations on their documented conditions. A thread-affine initialization or destruction step that requires a shared lock in serving code remains a design blocker. Measure indivisible operations and the integrated runtime before considering offload.

If a supported OpenSSL build fails mandatory gates, evaluate a separate compile-time AWS-LC build. Compare equal policies and workloads for correctness, peer interoperability, security maintenance, allocator ownership, synchronization, full/resumed handshakes, record throughput, memory, tail latency, rotation and retirement. Test TCP and the compatible ngtcp2_crypto_boringssl helper. For OpenSSL, inspect ngtcp2_crypto_ossl and its distinct version requirements. In the inspected ngtcp2 v1.18.0 source the helper allocates CRYPTO buffers, context and transport parameters directly. Re-audit the selected release and transitive calls. Core-library allocator hooks alone cannot qualify an adapter. Preserve TLS semantics and use maintained library primitives. [ngtcp2 backend matrix](https://github.com/ngtcp2/ngtcp2/blob/v1.18.0/README.rst) · [Inspected adapter](https://github.com/ngtcp2/ngtcp2/blob/v1.18.0/crypto/ossl/ossl.c)

## 9. Observability

`WorkerMetrics` (cache-line aligned, single writer): `accepts`,
`accept_errors`, `conns_rejected`, `conns_live`, **`stale_events`**, `nobufs`,
`sq_full`, `cq_overflow`, `bytes_in/out`, `loop_iterations`, `cqes`,
`buffers_free`, `config_generation`, `closes[reason]`, and a log2 histogram
`loop_ns`. `coringctl stats` renders Prometheus-style text aggregated over
shards. The log2 histogram is for spotting loop stalls only; measure request
latency with HDR histograms on the load generator (BENCHMARKING.md).

## 10. Security posture

- Control socket: mode 0660 (created under `umask 0117`), `SO_PEERCRED` check
  (same uid as the daemon or root), 1 s receive timeout.
- Parser strictness as above; hard limits on head size, header count, URI.
- systemd unit drops privileges, keeps only `CAP_NET_BIND_SERVICE`.
- M7 qualifies per-peer limits, header deadlines, deployment isolation and the existing access-log path. [Security contract](SECURITY.md)
