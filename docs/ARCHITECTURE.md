## Quick Reference (TL;DR)

- Linux >= 6.1, thread-per-core share-nothing; one pinned `Worker` + one `Ring` (SINGLE_ISSUER) per core.
- Layering: one lib `coring5_<module>` per module, deps downward only (`tools/check_layering.py` + CMake).
- Modules: `base`, `mem` (`HandlePool`, `Region`, `ChunkPool`, `ChunkQueue`), `config`, `obs`, `http` (`BodyStream`), `io`, `net`, `proto/{http1,l4,http1conn,http2,http3}`, `upstream`, `control`, `runtime`.
- Kernel-free modules (testable anywhere): `base`, `mem`, `config`, `http`, `proto/http1`, `upstream`.
- Threads: control thread (signalfd, ConfigManager, ControlServer) + N workers; edges: `Mailbox`, `ReloadAck`, metric shards.
- Worker: `init()` (pin, Ring, BufferRing, TimerWheel, pools, arm mailbox+tick) then `run()` loop: submit_and_wait, reap CQEs, timers, reap_closed, `publish()`, metrics.
- Dispatch: switch on `OpTag::kind()`, then `OpTag::pool()` into static `ConnPool<T>`; no virtual calls.
- `OpTag` = gen:32|index:20|kind:5|pool:4|aux:3; aux: `kAuxConnection`/`kAuxWorker`/`kAuxPeer`.
- Conn lifecycle: Active -> Draining -> Closing -> Closed -> reaped. Types embed `ConnCore core`; concept `ConnectionType` (`start`, `on_cqe`, `on_timer`, `on_drain`).
- Conn types: `EchoConn`, `L4Conn`, `Http1Conn`, `Http2Conn`, `Http3Conn`; pool capacities derived from config.
- Memory: no data-path allocation; fixed pools; provided-buffer slab; `BufferRing::Lease` move-only; intrusive `TimerNode`.
- Errors: `Result<T>=std::expected<T,Error{Errc,sys}>`; cold paths use `std::string`; `terminate` only on `io_uring_enter` failure in `Worker::run`.
- Backpressure (I6): bounded queue per direction, `limits.queue_high/low_watermark`; ENOBUFS = retry/shed; half-close flush then `shutdown(SHUT_WR)`.
- Protocols are sans-IO; HTTP/1 parser strict (rejects). H2=nghttp2 (M8), H3=ngtcp2+nghttp3 (M10), TLS=OpenSSL memory BIOs (M5).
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
| `net`                                           | Listening sockets (control thread); `UpstreamDialer` (worker: pick + connect + retry) | `UpstreamDialer` only         |
| `proto/http1`, `proto/http1session`              | Sans-I/O HTTP/1 parsing, framing, serialization and server session                 | no                            |
| `proto/l4`                                      | `EchoConn` (reference), `L4Conn` (TCP relay, M3; queues are `mem/ChunkQueue`); UDP relay (M9)     | via `io`                      |
| `proto/http1conn`, `proto/http2`, `proto/http3` | `Http1Conn` drives the HTTP/1 session and handlers. HTTP/2 and HTTP/3 are stubs.    | via `io`                      |
| `upstream`                                      | `UpstreamPool`: backend pick, passive health, reload epochs (M3)                    | no                            |
| `tls`                                           | Interface-only today. M5 adds the sans-I/O OpenSSL adapter.                         | no                            |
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
        │  Mailbox (mutex+vector+eventfd)  ▲   ReloadAck (atomic counter)
        └──────────────────────────────────┘   WorkerMetrics shard (single writer)
```

- **Workers share nothing mutable.** Cross-thread edges: the mailbox
  (control→worker, cold), `ReloadAck` (worker→control), and metric shards
  (single writer per shard, relaxed atomics, read by the control thread).
- **All fallible work happens on the control thread** (invariant I5): parsing,
  validation, DNS (future), certificate loading (future), `socket/bind/listen`.
  A worker's `ApplyConfig` handler cannot fail halfway.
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
           submit_and_wait(1)
           ctx.now = now()
           reap CQEs → dispatch (by OpTag kind)
           timers.advance(now) → Connection::handle_timer
           retry tick/mailbox arming if the SQ had been full
           reap_closed()          // destroy Closed connections at a safe point
           buffers.publish()      // one tail store per iteration
           shutdown progress check
           metrics: loop_iterations, buffers_free, sq_full, cq_overflow, loop_ns
```

Dispatch is one switch on `OpTag::kind()`; connection CQEs then switch on
`OpTag::pool()` into a statically typed `ConnPool<T>`, which does one lookup
`HandlePool::get(handle)` and calls `T::on_cqe` directly (no virtual calls).
A failed lookup increments `stale_events`, which must stay at 0 (see
INVARIANTS.md).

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

- **No allocation on the data path** (I7). `HandlePool` has fixed capacity and
  returns `{invalid, nullptr}` when full; the worker counts
  `conns_rejected` and closes the accepted fd (load shedding).
- **Provided buffers.** One `mmap` slab (`Region`, pre-faulted on the worker
  thread so pages are first-touched on its NUMA node, `MADV_HUGEPAGE` best
  effort). `buffer id → address` is `base + bid * buf_size`. `recycle()` passes
  the real buffer size as the length (the Coring4 pool passed the buffer _count_).
- **Leases.** `BufferRing::Lease` is a move-only RAII handle that recycles on
  destruction; `publish()` makes recycled buffers visible once per loop
  iteration. Never hold a lease across an idle period (I10).
- **Connection slots** are exactly `sizeof(T)` of their pool's type, so a
  small type never pays for the largest one.
- **Timers** are intrusive (`TimerNode` embedded in the connection): scheduling
  never allocates and a destroyed connection can't leave a stale timer behind.

## 6. Error model

- `Result<T> = std::expected<T, Error>` with `Error{Errc code; int sys;}` (8
  bytes, trivially copyable) on the data path. No exceptions on workers.
- Cold paths (config, startup) return human-readable `std::string` errors.
- Classes: programmer error → `assert`; per-connection error → close with a
  labelled reason (`closes{reason=...}` metric); per-worker exhaustion → shed
  load; unrecoverable ring failure → `std::terminate()` so the supervisor
  restarts the process (the only remaining `terminate` in `Worker::run`).

## 7. HTTP/1.1 data path (M4)

The sketch covers the plaintext HTTP/1 path. The shared Exchange layer and
protocol adapter design are described in the accepted
[ADR 0010](adr/0010-m4-exchange-layer-sessions-tls-static.md).

```mermaid
flowchart TD
  A[multishot accept] --> B[Connection slot]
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
- Zero-copy: `SEND_ZC` yields two CQEs (result with `F_MORE`, then `F_NOTIF`);
  the buffer and the connection must stay alive until the second. Make the
  threshold configurable and benchmark it (loopback falls back to copying).
  `io_uring` has no `sendfile` opcode: static files use `splice(file→pipe→socket)`
  or `read`+`send`; kTLS allows real `sendfile` from a helper.

## 8. Protocols

Parsers and framers are **sans-IO**: bytes in, events out, no sockets.

- **HTTP/1.1** (`proto/http1`): implemented head parser is strict by policy —
  it _rejects_ (never normalizes) bare LF, NUL/control characters, obs-fold,
  whitespace before `:`, CL+TE together, duplicate/conflicting
  `Content-Length`, `Transfer-Encoding` other than exactly `chunked`, and
  head/URI/header-count over limits. Strings in `RequestHead` point into the
  caller's buffer. Body framing and the response side are M4.
- **HTTP/2** (M8): nghttp2 adapter; stream flow control mapped to the relay
  watermarks; limits for rapid-reset, CONTINUATION floods, HPACK size.
- **HTTP/3** (M10): ngtcp2 + nghttp3, UDP GSO/GRO, multishot `recvmsg`; encode
  the worker id in the connection ID and steer with a reuseport eBPF program,
  because QUIC connections migrate between 4-tuples.
- **TLS** (M5): `TlsSession` will run OpenSSL with memory BIOs and expose
  plaintext and ciphertext progress without fd access. The I/O-facing
  transport will drive it through counted operations and feed the existing
  HTTP/1 session. The control thread will publish prepared contexts alongside
  the configuration snapshot. Allocate bounded transport storage and verify
  OpenSSL's own data-path allocation and synchronization behavior before
  wiring it into the worker. [M5 plan](../TODO.md#m5-tls-implementation-plan)
- **L4** (M3): implemented; see `proto/l4/TcpRelay.hpp` and ADR 0009. UDP is M9.
  ADR 0009 covers L4 passthrough only. HTTP/1/2/3 upstream session pooling, the
  protocol-neutral request/response relay layer, sans-IO TLS and static-file
  bodies are designed in a separate ADR at the start of M4; they reuse
  `UpstreamPool` (and probably `UpstreamDialer`) but not L4's ownership model.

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
- Planned (M7): per-IP connection limits, slowloris/header-bomb timeouts
  (`header_timeout_ms`), access-log ring.
