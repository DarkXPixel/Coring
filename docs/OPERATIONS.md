# Operations

## 1. Requirements

- Linux **6.1+** (hard minimum: `Ring::create` rejects older kernels with
  `Unsupported`). Features are probed at start-up: `DEFER_TASKRUN` is requested
  and silently dropped if the kernel rejects it; `SEND_ZC`, `splice`, buffer
  rings and multishot recv are recorded in `RingCaps`.
- liburing ≥ 2.4, a C++23 compiler (GCC 14+/Clang 18+ expected; developed on
  GCC 16), CMake ≥ 3.25, Ninja, GoogleTest, toml++ and OpenSSL 3.0 or newer for the current TCP TLS build. (Legacy targets also need Boost.)
- **`io_uring` must be permitted.** It is blocked by:
  - Docker's default seccomp profile (use a profile that allows
    `io_uring_setup/enter/register`),
  - `kernel.io_uring_disabled=1|2` (kernels ≥ 6.6),
  - some hardened/sandboxed environments.

  Symptom: `coringd` exits at start-up with
  `worker 0: io_uring setup failed (unsupported, errno 1). Blocked by seccomp or kernel.io_uring_disabled? Kernel >= 6.1 required.`
  and the `uring` test label skips with `io_uring unavailable: unsupported errno=1`.

## 2. Build

```sh
cmake --preset coring5-release && cmake --build --preset coring5-release
# artifacts: build-coring5-release/src/coring5/{coringd,coringctl}
```

Presets: `coring5-debug`, `coring5-release`, `coring5-asan`, `coring5-tsan`,
`coring5-fuzz` (clang). Keep `CORING5_WERROR=ON`.
`-DCORING_BUILD_LEGACY=OFF` (set by these presets) skips the Coring4 targets and
the Boost dependency.

## 3. Run

```sh
coringd --config /etc/coring/coring.toml [--control /run/coring/control.sock] [--check-config]
```

`--check-config` parses and validates, prints `configuration OK`, exits 0 (or
prints the error, exit 1). Exit codes: 0 clean shutdown, 1 start-up error, 2 usage.

| Signal              | Effect                                                                                                  |
| ------------------- | ------------------------------------------------------------------------------------------------------- |
| `SIGHUP`            | reload config (same path as `coringctl reload`; result is logged to stderr)                             |
| `SIGTERM`, `SIGINT` | graceful shutdown: stop accepting, drain connections up to `runtime.drain_timeout_ms`, then force-close |

`coringctl --socket PATH ping|status|reload|stats|loop-histograms|shutdown` (default socket
`/run/coring/control.sock`).

### systemd

`deploy/coringd.service` runs `--check-config` in `ExecStartPre`, reloads with
`SIGHUP`, drops to user `coring`, keeps only `CAP_NET_BIND_SERVICE`, sets
`LimitNOFILE=1048576` and `LimitMEMLOCK=infinity`, and enables the usual
sandboxing. Size `LimitNOFILE` for client and upstream fds, worker listeners and rings, idle upstreams, control sockets, files, overlapping reload generations and the progress reserve. Count both legs of an active TCP relay.
Do not add a seccomp filter that blocks `io_uring_*`.

### Shutdown escalation

Startup has a 60-second monotonic process deadline. The daemon arms it before reading the configuration and keeps it through listener activation and control startup. A standalone WorkerGroup arms the same policy before allocating or launching workers and keeps it through rollback and join. This allowance covers initial memory population and concurrent worker setup. A reported initialization failure releases the barrier for rollback immediately, even when another worker is still initializing. A blocked initializer or join past the deadline causes SIGKILL. The startup timer is deleted after successful startup or completed rollback.

A public C++ drain duration below zero requests immediate drain. Durations above 4,294,967,295 ms are capped at that limit, which matches the TOML range. A watchdog arm with a nonpositive duration uses 1 ms. Timer creation and arming failures exit the process with code 70. Successful cancellation of a timer before expiry prevents escalation. A fatal signal already generated at expiry can still terminate the process. After successful startup this watchdog is inactive until a protected recovery path begins.

A forced close begins at `runtime.drain_timeout_ms`. The worker continues to retire target and cancellation CQEs. Stopping uses an EXT_ARG wait with a 10 ms timeout, independent of the worker tick CQE. It keeps the original unregister error while retrying. A clean exit means owner counts, CQEs, provided-buffer publication and unregister reconciled before destructors ran.

If proof still fails five seconds after the drain deadline, or a fatal enter error or interrupted CQ batch makes further recovery unsafe, Coring emits a best-effort diagnostic and calls `std::_Exit(70)`. Linux libc uses process-wide exit and skips C++ teardown. The diagnostic includes the failed predicate, worker ID, error, live owners and operation counts. It reports `connection_ops=-1` above 4,096 configured connection slots to bound the diagnostic scan. A CLOCK_MONOTONIC process timer sends SIGKILL if recovery stops making userspace progress past the hard deadline plus 500 ms on a worker, or plus 1 s on the join side. Fatal diagnostic writes have their own 250 ms limit using the same timer mechanism. Timer setup failure takes immediate process exit. Process fail-stop provides emergency containment. An ordinary successful drain establishes in-process quiescence. Escalation deadlines govern the process termination request. Kernel reclamation can continue after that request. [Linux process exit](https://man7.org/linux/man-pages/man2/_exit.2.html) · [Linux timer delivery](https://man7.org/linux/man-pages/man2/timer_create.2.html)

SIGTERM and admin shutdown both call the daemon stop path. The daemon stop deadline includes control-socket teardown and the worker join. A standalone WorkerGroup join also has a deadline even if a worker misses its shutdown message. For systemd-managed stops, leave room in `TimeoutStopSec` for the configured drain interval and six seconds of recovery. Standalone execution uses the same policy. A fatal record may be absent if stderr is closed or blocked. Capture both process exit status and stderr or service journal where available. [Worker ownership contract](INVARIANTS.md#io-ownership-and-quiescence)

### Sizing

| Setting                                                                     | Guidance                                                                                                                                                                                                                                 |
| --------------------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `workers`                                                                   | One per physical core you dedicate; pin with `cpus` on multi-socket/NUMA machines                                                                                                                                                        |
| `buffer_count × buffer_size`                                                | One slab per worker (default 1024 × 16 KiB = 16 MiB); too few buffers ⇒ `-ENOBUFS` closes (`nobufs_total`) and eventually shedding                                                                                                       |
| `max_connections_per_worker`, `[runtime.pools]`, listener `max_connections` | Budget split into one fixed pool per protocol (sized at startup; slot = `sizeof` of that connection type); beyond a pool's capacity new connections are accepted-and-closed (`connections_rejected_total`, `pool_rejected_total{proto}`) |
| `ring_sq_entries` / `ring_cq_entries`                                       | cq ≥ sq, ideally ≥ 2×; watch `sq_full_total` and `cq_overflow_total`                                                                                                                                                                     |
| `tick_ms`                                                                   | Timer resolution and the cadence of listener re-arm after accept errors                                                                                                                                                                  |

## 4. Metrics (`coringctl stats`)

Prometheus-style text aggregated across worker shards (single-writer, relaxed
atomics; scraping does not perturb the data path).

| Metric                                                                          | Type          | Meaning / what to alert on                                                                                              |
| ------------------------------------------------------------------------------- | ------------- | ----------------------------------------------------------------------------------------------------------------------- |
| `coring_accepts_total`                                                          | counter       | Accepted connections                                                                                                    |
| `coring_accept_errors_total`                                                    | counter       | Accept CQE errors (e.g. `-EMFILE`); non-zero ⇒ raise `LimitNOFILE`                                                      |
| `coring_connections_rejected_total`                                             | counter       | Pool full, accepted-and-closed; non-zero ⇒ raise `max_connections_per_worker` or scale out                              |
| `coring_connections_live`                                                       | gauge         | Current connections (all pools)                                                                                         |
| `coring_pool_{accepts_total,rejected_total,connections_live}{proto="…"}`        | counter/gauge | Same, per connection pool (`echo`, `l4`, `http1`, `http2`, `http3`)                                                     |
| `coring_upstream_{connect_ok,connect_fail,retries,ejections,panic_picks}_total` | counter       | l4 upstream health: failures, retries on another backend, passive ejections, picks made while every backend was ejected |
| `coring_relay_pauses_total`, `coring_relay_shed_total`                          | counter       | Directions paused at the high watermark; connections closed because the relay chunk pool was empty                      |
| `coring_relay_chunks_{in_use,peak}`                                             | gauge         | Relay chunks in use now / high-water mark (bounds relay memory)                                                         |
| **`coring_stale_events_total`**                                                 | counter       | **Must be 0.** Non-zero is a lifecycle bug (invariant I3/I4); file it with the log                                      |
| `coring_nobufs_total`                                                           | counter       | Receive buffer ring exhausted                                                                                           |
| `coring_sq_full_total`, `coring_cq_overflow_total`                              | counter       | Ring capacity pressure                                                                                                  |
| `coring_bytes_in_total`, `coring_bytes_out_total`                               | counter       | Payload bytes                                                                                                           |
| `coring_loop_iterations_total`, `coring_cqes_total`                             | counter       | Ratio = CQEs per loop iteration (batching)                                                                              |
| `coring_buffers_free`                                                           | gauge         | Free provided buffers (sum over workers)                                                                                |
| `coring_closes_total{reason="…"}`                                               | counter       | Closes by `Errc` reason (`eof`, `reset`, `timeout`, `no_buffers`, `overloaded`, `shutdown`, …)                          |
| `coring_loop_ns_p999_upper_bound_max`                                           | gauge         | Worst worker's loop-iteration p99.9 (power-of-two bucket upper bound, ns)                                               |
| `coring_workers`                                                                | gauge         | Worker count                                                                                                            |

The worker metric shard records its applied `config_generation`. The current `coringctl status` reads `generation=` from the manager's published snapshot. Per-worker applied generations and ACK lag are M6.03 diagnostics. [Daemon status](../src/coring5/runtime/Daemon.cpp)

## 5. Troubleshooting

| Symptom                                                              | Likely cause / action                                                                                 |
| -------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------- |
| Start-up error mentioning io_uring / errno 1                         | Seccomp or `kernel.io_uring_disabled` (see §1)                                                        |
| `worker N: cannot pin to cpu X`                                      | `cpus` lists a cpu outside the process affinity mask / cgroup cpuset                                  |
| `listener 'x' (addr): cannot bind (errno 98)`                        | Address in use by a process **without** `SO_REUSEPORT` (all coring workers share the port through it) |
| `coringctl: connect …: Permission denied`                            | Control socket is 0660; use the daemon's effective UID or root and check filesystem permissions                                       |
| Reload returns `ERR the [runtime] section changed: restart required` | By design; restart, or revert the `[runtime]` edit                                                    |
| Reload returns `acked=false`                                         | A worker did not ack within `reload_ack_timeout_ms`; check loop stalls (`loop_ns_p999…`)              |
| `connections_rejected_total` climbing                                | Pool exhausted (see sizing)                                                                           |
| `stale_events_total` > 0                                             | Bug; capture config + traffic pattern                                                                 |
| Idle connections closed at exactly `idle_timeout_ms`                 | Intended (`closes{reason="timeout"}`)                                                                 |

## 6. Upgrades

Config changes to `[limits]`/`[[listener]]`: `systemctl reload coringd`. Changes
to `[runtime]` or a new binary: restart (connections are drained up to
`drain_timeout_ms` first). Zero-downtime binary upgrade (passing listener fds to
the new process over `SCM_RIGHTS`) is a future item; it matters because closing
an `SO_REUSEPORT` group member drops that socket's accept queue.

## Resource and scheduling metrics

**Current inspection.** Use `coringctl status`, `stats` and `loop-histograms` on the configured Unix socket. The `stats` command exports aggregate connection, buffer, SQ/CQ pressure, relay and upstream counters. The `loop-histograms` command exports cumulative log2 bucket counts and accept counts per worker. Compare two snapshots over the same measurement window, preserving restarts. A bucket upper bound cannot establish request latency. Inspect process data independently on the host. [Current renderer](../src/coring5/obs/Metrics.cpp)

~~~sh
pid=$(systemctl show --property=MainPID --value coringd.service)
cat "/proc/$pid/smaps_rollup" "/proc/$pid/limits" "/proc/$pid/cgroup"
ls -1 "/proc/$pid/fd" | wc -l
coringctl --socket /run/coring/control.sock status
coringctl --socket /run/coring/control.sock stats
coringctl --socket /run/coring/control.sock loop-histograms
~~~

Use the actual service PID, cgroup v2 mount and relative cgroup path. Read `memory.current`, `memory.events`, `memory.high` and `memory.max` there and at constrained ancestors. Check CPU affinity, allowed NUMA nodes, fd/memlock allowances and actual ring capabilities. Group usage can include siblings or other processes and reclaimable pages.

**Planned Prometheus families for M5.01, M5.07 and M5.08.** Retain the existing metric names and units. Use process totals and separately scoped worker/resource-class views. Fix the sets of phase, protocol, reason and resource-class labels. Use configured worker indices within the effective cap. Keep source addresses, CIDs, arbitrary upstream names, transaction IDs and generations out of labels. Expose generation numbers and heartbeat ages as values.

| Family | Type and interpretation |
| --- | --- |
| `coring_memory_reserved_bytes`, `coring_memory_committed_bytes`, `coring_memory_used_bytes` | Gauges for authorized credits, successfully prepared and charged backing, and occupied backing. Partition by owner/class and report totals without summing duplicate views. |
| `coring_memory_rss_bytes`, `coring_memory_cgroup_current_bytes` | Observed process RSS and current cgroup usage, with the measured scope identified. An unavailable cgroup observation has an explicit unsupported status. |
| `coring_memory_budget_bytes`, `coring_memory_budget_available_bytes` | Effective internal ceiling and credit available for ordinary new admissions after commitments and protected capacity. |
| `coring_memory_progress_reserve_bytes`, `coring_memory_retired_bytes` | Protected capacity and uniquely charged backing still held exclusively for retirement. Show shared pins and other transitive obligations separately in retirement inspection. |
| `coring_memory_admission_rejected_total`, `coring_memory_allocation_failed_total` | Differentiate a policy rejection before admission from a failed preparation or charged allocation. Use finite reason codes. |
| `coring_memory_pool_growth_total`, `coring_memory_pool_shrink_total`, `coring_memory_pressure_events_total` | Count successful segment installs/removals and pressure transitions. Correlate with requested class, failures, current bytes and high/low watermarks. |
| `coring_worker_iteration_duration_seconds`, `coring_worker_phase_duration_seconds` | Histograms for active iteration service and individual phases. Include indivisible calls and incidental preemption. Measure intentional idle event waiting separately and retain whole-loop wall time in traces. |
| `coring_worker_ready_queue_depth`, `coring_worker_cqe_backlog`, `coring_worker_deferred_free_backlog` | Gauges for outstanding class-specific ready items, unread CQEs and pending releases. Observe kernel overflow counters alongside the CQ gauge. |
| `coring_worker_budget_exhausted_total`, `coring_worker_admission_throttled_total` | Counters by bounded phase or reason, including work continued on a later iteration and new admission deferred or rejected. |
| `coring_worker_timer_lateness_seconds` | Histogram of actual dispatch time minus scheduled deadline. Keep the maximum in the run record. |

**Diagnosing overload.** Record offered load and current/peak/retiring commitments per class before changing settings. High reservations with low use can indicate preparation overlap or idle cache pressure. A large total free extent split into small pieces can prevent a required contiguous allocation. Rising RSS or cgroup usage needs independent host and kernel attribution. Distinguish EMFILE/ENFILE, SQ/CQ pressure, ENOBUFS, handshake saturation, busy upstreams and stream/flow exhaustion from global budget exhaustion. Check progress-reserve availability, ready queue depth, timer lateness, per-phase service and admitted peers while admission is throttled. Trim eligible idle resources and allow hysteresis to reopen admission. A worker with rising tails and little backlog needs per-call and off-CPU attribution. [Ledger and scheduling](ARCHITECTURE.md#process-memory-budget)

## Pending generations and retirement

After Commit, `acked=false` reports that full installation was not acknowledged during the wait. Status shows the published generation and `reload=pending health=degraded` while terminal outcomes are outstanding. A late full ACK clears pending. If a worker stops before installation, the outcome remains visible as `reload=incomplete health=degraded` after terminal cleanup. Use coringctl limits to sample worker-applied generations and the runtime registry's active, pending and retiring entries. A limit rejection preserves the active configuration. Terminal handoff and the last applicable borrower make a retiring record eligible for control collection. The next reload or maintenance pass collects eligible records and returns their reservation. In-process diagnostics report generation_retention=closed after join. Administrative holders can still retain snapshot data.

The following richer convergence and ownership diagnostics describe the M6 target.

1. Identify the published generation, current transaction and each applied generation. Check last heartbeat, ring progress, timer lateness and ACK age to distinguish delayed work from a stalled worker. Record timestamps, reason-specific events and transaction outcome.
2. Keep healthy workers serving. Reuse the transaction identity to inspect an existing request. A different reload is busy while publication is PENDING. A late ACK completes normally. No automatic rollback takes place.
3. Inspect current, prepared and retiring counts, charged/transitively pinned bytes, oldest generation, pin owners, outstanding I/O and idle sessions awaiting invalidation. Full ACK can precede final retirement of active work. Wait for final owners and kernel borrows before reclaiming resources.
4. If the worker stays stalled, the operator selects a safe drain or supervised restart. Automatic drain is an explicit disabled-by-default option with its own operational timeout. If orderly drain cannot prove quiescence, capture status and diagnostics and terminate the process through the supervisor without an unsafe destructor pass. A heartbeat or ACK timeout does not prove kernel quiescence.

**Ticket operations in M6.05.** Inspect effective all/affected mode, policy generation, key epoch, affected scope count, reason for invalidation and per-worker acknowledgement. Use bounded counters for attempted, rejected, pending and completed invalidations, failures by reason, and compatible/rejected resumption. Publish identity details only through authenticated status and events. Legacy omission uses all. After qualification, select affected explicitly on new deployments and verify route-only resumption, same-path replacement and independent key rotation on multiple workers. Global/selective administrative revocation uses the same acknowledgement boundary. Established sessions drain separately. [Migration contract](CONFIG_AND_RELOAD.md#ticket-invalidation-and-migration)

## Approved deployment profile

The sole deployment target approved on 2026-12-01 is the physical host `darkpc` running CachyOS (rolling) on Linux `7.3.6-3-cachyos`, build `#1 SMP PREEMPT_DYNAMIC Fri, 27 Nov 2026 07:43:35 +0000`. Additional deployment targets require explicit approval. The Linux 6.1 minimum support contract and the capability-based fallback remain in force.

| Component | Observed configuration |
| --- | --- |
| CPU and architecture | AMD Ryzen 5 5600X, x86_64, one socket, six physical cores, two threads per core, logical CPUs 0–11 online |
| RAM and NUMA | `/proc/meminfo` MemTotal 32,781,492 KiB (about 31.3 GiB usable). One NUMA node, node 0, with CPUs 0–11. The inspected process could use all 12 CPUs and node 0. |
| C++ toolchain | GCC 16.2.1 20261122, package `16.2.1+r501+g4c5507b1d4e9-1` |
| io_uring userspace | liburing 2.15, package `2.15-1.1` |
| TCP TLS backend | OpenSSL 4.1.0, package `4.1.0-1`. The current OpenSSL CLI reports the default provider active. M5.13 records the provider loaded by the pinned deployment build. |

A host probe opened a ring with `SINGLE_ISSUER` plus `DEFER_TASKRUN` and with the fallback `SINGLE_ISSUER` mode. Both reported feature mask `0x3ffff`, including required `NODROP` and `EXT_ARG`, plus `SUBMIT_STABLE` and `FAST_POLL`. The archived M5.03 suite exercised provided-buffer registration, multishot receive and SEND_ZC. The inspected process had `kernel.io_uring_disabled=0`, `kernel.io_uring_group=-1`, no seccomp filter, `NoNewPrivs=0` and a soft memlock limit of 8,192 KiB. Service-specific limits belong in the M5.13 run record. [M5.03 evidence](../TODO.md#m5-03)

## TLS diagnostics and deployment qualification

Record executable and loaded library/provider build IDs, configuration, allocator mode, worker count and instrumentation coverage. Attribute full and resumed handshakes, records, KeyUpdate, validation, alerts, failures, shutdown and reload separately. For shared objects collect owner, lifecycle, stacks, lock mode, counts, actual waiting and impact on application and worker tails. For retained bytes, reconcile allocations with certificate, provider, library-context and thread teardown, deferred foreign frees and final unmapping across cycles. Retain positive controls, lost-event counts and paths the probes cannot observe. Compare uninstrumented timing under the same load.

For M5.13 run the approved two-hop mixed profile on the target system, exercise rotation and overload, and archive effective resource limits, application results, raw histograms and acceptance decisions. The earlier loopback harness and policy scan are engineering evidence. M10.04 additionally requires all nine HTTP pairings, simultaneous TCP/UDP and all HTTP protocols, and the seven-day per-profile resource, latency, reload and recovery series. Investigate unexplained growth before sign-off. [Reproducible profiles](PERFORMANCE.md) · [TLS qualification checks](../TODO.md#deployment-qualification)
