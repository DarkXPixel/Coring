# Configuration and hot reload

## 1. File format (TOML)

Parsed only on the control thread (`config/Loader.cpp`, toml++). A worker never
sees text. See `deploy/coring.example.toml` for a complete example.

```toml
[runtime]                    # fixed for the process lifetime
workers = 2                  # 1..1024
cpus = [2, 3]                # optional; >= one cpu per worker
max_connections_per_worker = 10000   # 1..2^20; budget shared by all pools
buffer_count = 1024          # power of two, 2..32768
buffer_size = 16384          # 512..1 MiB
ring_sq_entries = 2048       # powers of two, cq >= sq
ring_cq_entries = 8192
tick_ms = 50                 # 1..1000, timer-wheel resolution
drain_timeout_ms = 10000
reload_ack_timeout_ms = 5000

[runtime.pools]             # optional explicit per-worker pool sizes (0 = derive)
# echo = 0, l4 = 4000, http1 = 6000, http2 = 0, http3 = 0

[limits]                     # hot-reloadable
idle_timeout_ms = 60000
header_timeout_ms = 10000
connect_timeout_ms = 3000
keepalive_timeout_ms = 60000
max_head_bytes = 16384
max_headers = 100
max_uri_bytes = 8192
queue_high_watermark = 262144
queue_low_watermark = 65536  # must be < high

[[listener]]                 # hot-reloadable
name = "echo"                # unique
address = "127.0.0.1:8080"   # "ip:port", "[v6]:port", ":port"; numeric hosts only
protocol = "echo"            # echo | l4 | http1; http2/http3 rejected for now
max_connections = 5000       # optional, per worker: this listener's share of its pool
# upstream = "name"          # required for protocol = "l4"; must name an [[upstream]]
# route = "name"             # optional HTTP/1 route set
# HTTP/1 listeners may bind a named certificate set with tls.

[[upstream]]                 # hot-reloadable; identity = name
name = "backends"            # unique
backends = ["10.0.0.11:9000", "10.0.0.12:9000"]  # 1..64 numeric ip:port, port != 0
policy = "round_robin"       # round_robin | least_conn
connect_timeout_ms = 3000    # optional; 0/absent = limits.connect_timeout_ms
max_fails = 3                # consecutive connect failures before ejection; 0 = never
eject_time_ms = 10000
```

`[runtime] relay_memory_mib` (default 256, fixed for the process lifetime) is the
per-worker memory for l4 relay queues; chunks are `buffer_size` bytes and the
slab uses a lazy virtual mapping. Validation also rejects an l4 listener without an
existing upstream, duplicate upstream names, unspecified (`0.0.0.0`) or port-0
backends, and an upstream that contains its own listener's address.

Validation (`validate_config`) is separate from parsing (`parse_config`):
syntax/type errors come from the parser; duplicate names/addresses, power-of-two
sizes, watermark ordering, timeouts shorter than the tick, and unimplemented
protocols come from the validator. All errors are human-readable strings naming
the section and key. The `config` fuzz target exercises both.

Numeric hosts only: DNS must be resolved on the control thread before an
`Endpoint` is built (future work for upstreams); the data path never calls
`getaddrinfo`.

### Connection pools

Each worker owns one pool per connection type (echo, l4, http1, http2, http3).
Capacities are computed once, on the control thread, by `derive_pool_capacities`:

1. an explicit `[runtime.pools]` value wins;
2. otherwise the sum of the listeners' `max_connections` of that protocol;
3. listeners without `max_connections` share what remains of
   `max_connections_per_worker`, split evenly between the protocols that have
   such listeners;
4. a protocol with no listener gets capacity 0 (no memory).

The sum must not exceed `max_connections_per_worker` (validator error). Pools
are fixed for the process lifetime, so a **reload** that adds a listener of a
protocol whose pool has capacity 0, or whose explicit `max_connections` exceed
the pool, is rejected on the control thread with "restart required", before any
worker is touched.

### Capacity and compatibility

The startup rules above describe the implemented capacity calculation. M5.09 must make effective limits inspectable, reject unenforceable values and distinguish pure validation from checks requiring live resource occupancy. M5.01/M5.02 propose an optional process ceiling (`runtime.max_memory`), per-class initial capacity, soft admission and hard resource limits. A legacy explicit capacity keeps its documented ceiling and restart semantics. An opt-in scalable profile can grow prepared segments within the approved ceiling. Preparing a smaller soft limit affects new admissions. Preparing a hard limit below existing obligations fails without publication. Count old listeners waiting for their last accept/cancel CQEs, offline-prepared segments and generations awaiting retirement. [Resource model](ARCHITECTURE.md#process-memory-budget)

## 2. What reloads and what does not

| Section                                          | Hot reload | Notes                                                                                                          |
| ------------------------------------------------ | ---------- | -------------------------------------------------------------------------------------------------------------- |
| `[limits]`                                       | yes        | Takes effect for new timers/requests; running timers keep their deadline                                       |
| `[[listener]]` add                               | yes        | New `SO_REUSEPORT` sockets, one per worker, bound on the control thread                                        |
| `[[listener]]` remove                            | yes        | Stop accepting, cancel the multishot accept, close the socket; existing connections continue until they finish |
| `[[listener]]` change of `name` **or** `address` | yes        | Treated as remove + add (a new `ListenerId`)                                                                   |
| `[runtime]`                                      | **no**     | A reload whose `[runtime]` differs is **rejected** with "restart required"; the old config keeps running       |

## 3. The reload protocol

Triggers: `SIGHUP` to `coringd`, or `coringctl reload`. Both call
`Daemon::reload()` → `ConfigManager::apply()` (serialised by a mutex).

```mermaid
sequenceDiagram
  participant C as control thread (ConfigManager)
  participant W as worker i (xN)
  C->>C: 1. parse + validate (nothing touched on error)
  C->>C: 2. reject [runtime] changes
  C->>C: 3. assign ListenerIds (same name+address ⇒ same id)
  C->>C: 4. diff vs current snapshot
  C->>C: 5. bind NEW listener sockets, one per worker (can fail here)
  C->>W: 6. post ApplyConfig{snapshot, add fds, remove ids, ack}
  W->>W: swap snapshot ptr, arm accepts on new fds, cancel removed
  W->>W: drop own snapshot reference
  W-->>C: ack.complete(ok)
  C->>C: 7. wait for all acks (reload_ack_timeout_ms)
  C->>C: 8. record publication and ACK outcome, run available retirement
```

The sequence above describes current mechanics. The named regression tests below cover specific success and failure paths.

### Guarantees (and the tests that check them)

| Guarantee                                                                                                                                               | Test                                                     |
| ------------------------------------------------------------------------------------------------------------------------------------------------------- | -------------------------------------------------------- |
| A broken config (syntax, duplicate name, bad address, `[runtime]` change) is rejected as a whole; generation does not advance; old config keeps serving | `Reload.BadConfigIsRejectedAndOldOneKeepsServing`        |
| A listener that cannot be bound fails the reload on the control thread **before any worker is touched**                                                 | `Reload.UnbindableListenerFailsBeforeAnyWorkerIsTouched` |
| Add/remove of listeners without restart; removed listener stops accepting                                                                               | `Reload.AddsAndRemovesListenersWithoutRestart`           |
| **Reloading under load does not fail requests on kept listeners** (25 reloads while 4 threads loop connect/echo/close; 0 failures)                      | `Reload.UnderLoadDoesNotFailRequestsOnKeptListeners`     |
| `stale_events` stays 0 across all of the above                                                                                                          | all reload tests                                         |

### Failure semantics you should know

- **Eventual consistency across workers.** Workers apply the snapshot as each
  one reaches its mailbox event; for a short window worker A may serve the new
  config while worker B still serves the old one. `reload` returns `acked=true`
  once every worker has applied it.
- **Ack timeout.** If a worker does not ack within `reload_ack_timeout_ms`
  (a stalled loop), `apply()` still publishes the new snapshot on the control
  side and reports `acked=false`; the stalled worker converges when it next
  runs. Control releases its old snapshot reference even if another worker still holds one. The last release can therefore occur on that worker. M5.14 must guarantee bounded control-side retirement.
- **Partial worker failure.** The only worker-side failure is the per-worker
  listener-pool limit (1024). It is reported via `ReloadAck::failures()` and the
  reload returns an error even though other workers applied the change. Treat
  as a bug/limit breach; the status line shows the running generation.
- **Port 0.** For `address = ":0"` worker 0's socket is bound first and its
  resolved port is reused for the other workers, so all share one ephemeral
  port.
- **Listener identity.** `ListenerId` is stable while `name` _and_ `address`
  stay the same, so unchanged listeners keep their sockets and are never
  closed/reopened by a reload (no accept-queue loss — the `SO_REUSEPORT`
  hazard where closing a group member drops its queue is avoided by not
  touching kept listeners).
- **Shutdown during reload** is serialised through the same mutex.

### Transaction lifecycle

**Target for M5.04/M5.14 and M6.01–M6.04.** M5 establishes enough reservation, worker handoff and retirement for TLS correctness on its own. M6 extends these guarantees to every component and to the public CLI. The current code can exhaust listener slots after publication, withdraw tickets during preparation, and release the last old snapshot on a worker after an ACK timeout. These are open differences from the target. [Current manager](../src/coring5/runtime/ConfigManager.cpp) · [Worker apply](../src/coring5/runtime/Worker.cpp)

| Stage | Ownership and observable result |
| --- | --- |
| Prepare | Control validates config, stable identities and normalized effective component contents. Diff listeners, routes, resolved upstreams, TLS/trust material and static roots. Calculate the peak overlap with active and retiring resources. Reserve per-worker listener slots, fds, process/worker/retirement bytes, return capacity and bounded command slots. Prepare sockets, contexts, tables and commands. Validate prerequisites on every worker before commit, including any required cold thread-local state. Failure disposes only the candidate and preserves the published configuration, service and ticket eligibility. |
| Commit | Publish one generation using the reserved commands and prepared objects. Each worker swaps in its state at a safe boundary, preserves sockets and compatible resources, cancels removed accepts and arms new ones using reserved capacity or a guaranteed submission continuation. Commit requires no new allocation, bind, open or unreserved resource. Charge bounded installation work to the worker scheduler. |
| Acknowledge | ACK identifies worker and generation, confirms successful installation, and hands off the prior worker snapshot. New connections, requests on kept connections and multiplexed streams select the worker's applied generation. An already admitted exchange, handshake or dial retains its selected resources until done. A removed listener stops accepting and its admitted work drains under the configured deadlines. An established TLS connection keeps its negotiated security state across request-level route changes. Full ACK requires every targeted worker. Mixed generations are visible between commit and full ACK. |
| Retire | Control retains a final strong owner. Reclaim only after affected workers can no longer create old pins, queued commands and pins are gone, and kernel-visible resources are quiescent. Handoff by the last worker is bounded. Heavy destruction, key cleansing and backing release occur on control or the documented cold owner. Prove any required thread-local crypto cleanup can satisfy the serving boundary. |

**Transaction admission.** Allow one active mutation and at most one unpublished candidate. The effective profile defines a finite retiring generation count R and byte ceiling in addition to the current generation. Reserve overlap with earlier fully acknowledged generations still pinned by active work. A full count or byte budget rejects preparation before publication. The present TLS implementation limits its catalogue list to four entries. M5.14 includes transitively retained resources, and M5.01 reconciles them into the process ledger. [Generation accounting](ARCHITECTURE.md#process-memory-budget)

**Pending publication.** At the ACK deadline report PENDING and DEGRADED with generation, applied and lagging workers, each worker's applied generation, elapsed ACK wait and last heartbeat. A moving heartbeat with a late ACK and a worker that has stopped reporting receive different diagnostic reasons. Keep new reloads blocked. A repeated command for the same transaction returns its existing outcome. An independent mutation receives BUSY with the active generation. Serialize SIGHUP with CLI reloads. Support a bounded request-identity record for mutating CLI retries and read-only status lookup. Duplicate worker messages and ACKs cannot apply twice, decrement ownership twice or advance another generation. After the bounded retry record expires, a caller with an unknown outcome must inspect generation status before initiating another mutation.

Healthy workers keep serving. A late ACK follows the normal commit-completion path. A permanently stalled worker leaves the generation PENDING and all affected ownership intact. Default recovery is operator-directed drain or supervisor restart. An explicitly configured automatic drain uses a separate operational timeout and defaults to disabled. The admin socket must continue serving status and shutdown throughout. Neither timeout permits reclamation or automatic rollback. [Operator diagnosis](OPERATIONS.md#pending-generations-and-retirement)

**Shutdown.** During prepare, stop admission to the transaction, abandon the candidate and collect reservations after handoff. After publication, retain both generations and drain each worker's actual applied state. During retirement, finish bounded returns and prove I/O quiescence before destruction. If a worker never establishes quiescence, use the supervisor process-exit procedure. Test each transition with delayed workers, successive reloads, partial application and exhausted retirement capacity.

## 4. Control protocol

`coringctl [--socket PATH] ping|reload|stats|loop-histograms|status|shutdown`; one line in, one
response out; `ERR ...` responses give exit status 1.

| Command    | Response                                                                                                     |
| ---------- | ------------------------------------------------------------------------------------------------------------ |
| `ping`     | `PONG`                                                                                                       |
| `status`   | `running workers=N generation=G listeners=L tls_generation=T certificate_sets=C`                                                                 |
| `reload`   | `OK generation=G listeners_added=A removed=R limits_changed=B upstreams_changed=B routes_changed=B acked=B tls_generation=T` or `ERR <reason>` |
| `loop-histograms` | Per-worker cumulative loop-work buckets for diagnostic deltas. |
| `stats`    | Prometheus-style text (see OPERATIONS.md)                                                                    |
| `shutdown` | `OK shutting down`; daemon drains and exits 0                                                                |

The socket uses mode 0660 and `SO_PEERCRED` authorization for the daemon's effective UID or root. Client I/O is bounded and nonblocking. A reload handler can still wait for ACK on the admin dispatch path. M6.03 adds distinct applied, PENDING, BUSY and rejected outcomes and responsive worker-level status. Scripts should distinguish the currently implemented `OK ... acked=false` from full ACK. [Current CLI](../src/coring5/apps/coringctl/main.cpp)

The M6.03 CLI contract requires a machine-readable outcome for each mutation. An applied result includes the generation and full ACK. `PENDING` includes that generation and lagging workers so the caller can poll `status`. `BUSY` identifies the transaction already in progress. A prepare error reports the validation or reservation reason and the still-serving generation. Preserve existing success and usage behavior for scripts and qualify distinct incomplete and error outcomes before publishing the CLI contract.

## 5. Prepared resources and M5 TLS

Inbound HTTP/1 TLS is implemented. A listener selects a named certificate set, control prepares its default and SNI contexts, and the worker pins the resources used by the handshake. Current session tickets rotate periodically and all successful TLS reloads invalidate prior tickets. The current withdrawal path can temporarily pause ticket use if preparation times out. Verified outbound HTTP/1 TLS and policy-aware reuse remain M5-E work. [Current configuration and commands](../CORING5_GUIDE.md#tls-status)

### Ticket invalidation and migration

The following TOML is **proposed for M6.05**. It is separate from restart-only pool sizing.

~~~toml
[tls]
ticket_invalidation = "affected"
~~~

| Effective setting | Accepted reload | Scope and migration |
| --- | --- | --- |
| Omitted or `all` | Invalidate all downstream TLS tickets, including on route-only and no-op reloads. A client can perform a full handshake. | Existing configurations retain the legacy behavior. |
| `affected` | Revoke only incompatible security scopes. A no-op or route-only reload preserves compatible epochs, keys and resumption. | Recommended for new deployment profiles after qualification. Migrate explicitly, verify the effective mode through status and test resumption on each scope. Treat an uncertain transition conservatively. |

Keep the configuration generation, each effective TLS policy generation and each ticket key epoch independent. Include tenant/service identity, transport protocol, listener and SNI mapping, certificate and private-key identity, effective trust store, client authentication and ALPN in the security comparison. Read actual prepared material so replacement at the same path takes effect. Keep key material out of status, logs and metrics. Unknown compatibility causes revocation of the affected scope. Validate the ticket scope and currently authorized epoch on every resumed handshake. Old sessions cannot issue tickets usable by an incompatible new policy. Periodic key rotation and overlap keep their own schedule.

Provide authenticated global and selective administrative invalidation independently of reload policy, with transaction identity, status and ACK reporting. Serialize this mutation with reload. Only full ACK completes revocation across the daemon. A PENDING report identifies workers still on the old policy. Retain retiring keys and contexts until final ownership release. Established TLS connections keep their negotiated state and drain normally. Emergency connection termination is a separate policy. Scope upstream idle sessions and resumption by upstream trust, identity, protocol and routing eligibility. Keep TCP and QUIC ticket domains separate.

Qualify both settings with independent peers and multiple workers. Exercise omission and explicit migration, no-op and route-only reload, replacement at the same path, trust, client authentication, SNI and ALPN changes, unrelated tenants, rejected cross-policy resumption, retiring issuers, delayed ACK, periodic rotation, explicit global/selective revocation and active traffic. Inspect aggregate outcomes and per-worker status. [Operational evidence](OPERATIONS.md#pending-generations-and-retirement) · [M6.05](../TODO.md#m6-05)
