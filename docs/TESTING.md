# Testing strategy

GoogleTest runs under CTest. Select the affected targets in a scratch build under `/tmp` with warnings as errors. [Build and test procedure](../CORING5_GUIDE.md#build-and-test-under-tmp)

| Label         | What                                                       | Needs                                                     |
| ------------- | ---------------------------------------------------------- | --------------------------------------------------------- |
| `unit`        | Pure logic: parsers, config, pools, timer wheel, metrics   | nothing special                                           |
| `uring`       | Integration: real `coringd` stack in-process, real sockets | working `io_uring` (skips itself with a reason otherwise) |
| `fuzz-replay` | Replays corpus/regression files through fuzz targets       | clang build with `CORING5_FUZZ=ON`                        |

Use the Coring5 debug preset, `ctest -R` or `-L`, `--no-tests=error`, `--output-on-failure` and a short timeout. Run ASan/UBSan for lifetime and arithmetic changes and applicable TSan checks for handoffs. Preserve the exit status and report real-ring skips separately.

## 1. Current coverage (what exists)

`tests/coring5/unit`:

| File                    | Covers                                                                                                                                                                                                                                                                                                |
| ----------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `handle_pool_test.cpp`  | **Regression for the Coring4 `SessionStorage` free-list bug** (every index handed out exactly once), full pool, stale-handle rejection after reuse, double destroy, invalid/out-of-range handles, **generation wrap never yields 0**, destructors run once, `for_each` with destroy, churn accounting |
| `optag_test.cpp`        | Round-trip of all fields, no bleed between fields, handle conversion, default tag                                                                                                                                                                                                                     |
| `timer_wheel_test.cpp`  | Ordering, never early, cancel, destructor unlinks, reschedule, deadlines beyond one lap, multi-hour stall, callbacks that reschedule/cancel peers, past deadlines                                                                                                                                     |
| `base_test.cpp`         | `Endpoint::parse` accept/reject tables, `Errc` names, `Error` is 8 bytes, `ReloadAck` across threads and timeout                                                                                                                                                                                      |
| `config_test.cpp`       | Parse + validate, empty doc, syntax/type errors, semantic matrix, missing file, `diff_snapshots`                                                                                                                                                                                                      |
| `http1_parser_test.cpp` | Happy paths, NeedMore at every prefix, pipelined bytes, keep-alive rules, **25 smuggling/malformed cases each pinned to a specific `ParseError`**, limits, segmentation independence                                                                                                                  |
| `body_stream_test.cpp`  | `BodyStream`: credit invariant `queued+claimed<=H`, claim clamp, wake rule (low watermark AND credit), no wake on claim release, EOF/trailer ordering, abort wakes both sides and drops credit, declared length, pool exhaustion, borrow semantics, 300-seed randomized run against a reference model; mutation-checked (section 4.2) |
| `obs_test.cpp`          | Histogram quantiles/clamping, metric aggregation, SPSC drop-on-full and 200k-item two-thread ordering                                                                                                                                                                                                 |

`tests/coring5/integration` (uses `support/TestServer.hpp`: in-process
`WorkerGroup` + `ConfigManager`, blocking test client):

| Test                                                                    | Property                                                                                           |
| ----------------------------------------------------------------------- | -------------------------------------------------------------------------------------------------- |
| `Echo.RoundTrip`, `LargePayload...` (1 MiB, short writes, many buffers) | Data integrity through provided buffers                                                            |
| `ManyConcurrentClientsAcrossWorkers`                                    | 64 clients × 4 workers, `stale_events == 0`                                                        |
| `ClientCloseReleasesTheConnectionSlot`                                  | FIN and RST closes; `conns_live` returns to 0 (no slot leak)                                       |
| `PoolExhaustionShedsLoadWithoutCrashing`                                | Pool of 8, 32 clients: `conns_rejected` rises, server survives and recovers                        |
| `IdleTimeoutClosesTheConnection`                                        | Timer wheel → close path                                                                           |
| `GracefulShutdownDrainsAndClosesEverything`                             | Shutdown returns promptly, idle connections get EOF, listener is closed                            |
| `Reload.*` (4 tests)                                                    | See CONFIG_AND_RELOAD.md §3; includes **25 reloads under 4-thread load with zero failed requests** |

`tests/coring5/fuzz` (libFuzzer + ASan + UBSan, clang):

| Target            | Property                                                                                                                                 |
| ----------------- | ---------------------------------------------------------------------------------------------------------------------------------------- |
| `fuzz_http1_head` | **Differential:** the verdict (status, error, consumed, method, target, host, header count) must not depend on how the head is segmented |
| `fuzz_config`     | `parse_config` + `validate_config` never crash on arbitrary text                                                                         |
| `fuzz_endpoint`   | `Endpoint::parse` never crashes                                                                                                          |

## 2. Rules for writing tests here

- **Assert the invariants, not just the output.** Integration tests that stress
  lifecycle must check `stale_events == 0` and `conns_live → 0`.
- **Pin each rejection to a specific error code** (see the smuggling table), so
  a regression that rejects for the wrong reason is still caught.
- **A test for every fixed bug.** The `HandlePool` free-list test fails against
  the old `resize()` logic by construction.
- **Poll with a deadline, never `sleep` and hope** (`wait_until` in
  `echo_test.cpp`). The test client retries `EINTR` (a lesson from this repo:
  `recv` on an idle connection returned `EINTR` in roughly every run, and
  treating that as "closed" made an otherwise correct test fail).
- **Environment must not fail the build.** `CORING5_REQUIRE_RING()` skips with
  the reason (`unsupported errno=1` = EPERM from a seccomp filter) rather than
  failing.
- No test may depend on a fixed port: use `127.0.0.1:0` and read it back from
  the snapshot (`Stack::port()`), or `pick_port()` when two listeners must be
  named in a config.

## 3. What is not covered yet (priorities)

The M5.03 real-ring ownership requirement is satisfied by the archived runs on the approved physical CachyOS host and the Linux 6.1.176 minimum-kernel KVM run. The accepted source and matching host artifacts are recorded in TODO. The Real ring evidence requirements below remain in force for lifetime-sensitive changes. [Approved deployment profile](OPERATIONS.md#approved-deployment-profile) · [M5.03 evidence](../TODO.md#m5-03)

1. Per-state client-disconnect table for every connection type.
2. Control server (malformed commands, slow client, wrong uid).
3. Failure injection for `Ring::create` (blocked syscall) → `Daemon::start`
   error message. (`EPERM` mapped to `Unsupported` is exercised accidentally in
   sandboxes; add an explicit test.)
4. Kernel matrix (6.1 LTS, current) for support coverage.

<a id="4-fakering--the-deterministic-lifecycle-harness-to-build-in-m1"></a>

## 4. FakeRing and deterministic lifecycle tests

FakeRing and FakeBufferRing implement the compile-time production seam. Unit tests instantiate the real worker/connection adapters, record submissions and deliver selected CQEs and flags. M1 has seeded lifecycle evidence and M4 has seeded Exchange schedules. Because the fake never performs kernel I/O, real-ring tests must demonstrate kernel-side lifetime and buffer behavior separately. [FakeRing](../include/coring5/io/FakeRing.hpp) · [Worker harness](../tests/coring5/unit/worker_fake_test.cpp) · [Seeded Exchange harness](../tests/coring5/unit/exchange_random_test.cpp)

The following fixtures describe the deterministic contract and its extensions.

**Behaviour.** Prepared SQEs are recorded. The test (or a seeded scheduler)
decides which CQEs to deliver and in what order:

- success / short sends / EOF / `-ECONNRESET`
- `-ENOBUFS` (buffer ring empty)
- `-ECANCELED` for ops hit by a cancel, delivered in arbitrary order relative
  to other CQEs
- multishot CQEs with and without `F_MORE`
- `SEND_ZC` result followed by `F_NOTIF` when advertised, and a terminal result without `F_MORE`
- late CQEs after a close request; a timer firing between two CQEs; an
  upstream completing before its client
- SQ-full: `prep_*` returning `false`

The verification properties for complete schedules are listed below.

1. `connections.live() == 0` once all in-flight CQEs are delivered
2. every provided buffer is back in the ring (`free_count() == count()`)
3. every connection reached `Closed` with `inflight == 0`
4. `stale_events == 0`
5. no CQE delivered to a connection after it was destroyed
6. fd ownership reconciles using the harness and real-ring fd observations

Reduce failures to a seed + a printed CQE trace.

Run the M5.03 scenarios with `ctest -R '^M503' --no-tests=error --output-on-failure`. FakeRing's transport predicate checks the SQ, visible CQ and simulated overflow. Its independent outstanding tag ledger validates terminal identity and inspects closed connections at the CQ boundary before reap. The missing tick pin negative control shows that the worker would otherwise complete despite an externally observed outstanding request. FakeBufferRing models kernel selection separately from lease acquisition, release and tail publication. Delayed provided receives are selected before CQ dispatch without a temporary lease.

The HTTP/1, L4 and TLS cases inspect live fds and backing storage through delayed terminal events. The L4 case scripts a short enter of the linked connect/timeout pair. Forked tests cover missing completion, lost ownership, a blocked recovery iteration, serving exception, fatal enter, persistent unregister errno and blocked or closed stderr. Success in these tests means the expected emergency exit code or watchdog signal, separately from ordinary teardown. Fixture recovery in the fake has a bounded number of batches and can safely dispose of an incomplete test because it has no real kernel borrowers.

Real-ring cases cover partial startup, active HTTP/1, relay and TLS shutdown, SIGTERM and admin drain with full stderr, and raw-ring operations including fragmented multishot receive and SEND_ZC results with and without notifications. They also observe empty transport queues with a live request, including the explicit fallback mode. Kernel lost entries and partial linked-pair consumption are exercised in the controlled seam rather than injected into real memory or real kernel queues. [Operation matrix](INVARIANTS.md#io-ownership-and-quiescence) · [Run evidence](../TODO.md#m5-03)

The upstream dial regression splits a queued pair at a submit boundary. FakeRing reports the orphan timeout as EINVAL independently of the worker's ownership ledger. A real-ring fixture submits both the intact and split pair while retaining both owners. The worker tests cover expiry versus success, cancellation failure and a full SQ. Startup subprocess tests distinguish ordinary rollback, supervisor-free SIGKILL while a worker remains blocked, and successful disarming. Fixture teardown detaches destruction observers after a test exception.

### 4.1 Design model for the Exchange layer

`tools/exchange_model.py` (Python, standard library, about 20 s, **not in CI**)
exhaustively explores an abstract Exchange with two bounded BodyStreams and
checks safety, cleanup, lost-wakeup and reachability properties, including
mutation runs that must fail. It exists to validate the credit/wake rules of
[EXCHANGE.md](EXCHANGE.md) before they are written in C++; the planned C++
randomized lifecycle test for the `http` module (EXCHANGE.md §8) should reuse
its action alphabet so a failing seed can be replayed in the model.

### 4.2 Mutation check of `BodyStream` (manual, not in CI)

Each rule of EXCHANGE.md 3.4 was removed from `BodyStream.cpp` one at a time
and the suite re-run; every mutation except the deliberately redundant one is
caught, by the named tests:

| Mutation | Caught by |
|---|---|
| no wake on consume | `BodyStreamWake.*` (4), `BodyStreamAbort.WakesBothAtOnce...`, `BodyStreamRandom` |
| wake ignores the low watermark | `BodyStreamWake.ConsumeWakes...`, `BodyStreamRandom` |
| wake ignores available credit | `BodyStreamWake.LargeWantResumesLater...`, `BodyStreamRandom` |
| claim not clamped to H | `BodyStreamCredit.ClaimIsClamped...`, `BodyStreamRandom` |
| abort keeps the claim | `BodyStreamAbort.DropsQueueAndCredit...`, `...Declared.PushingMore...`, `...Pool.Exhaustion...`, `BodyStreamRandom` |
| abort does not wake the producer | `BodyStreamAbort.WakesABlockedProducer`, `...WakesBoth...`, `BodyStreamRandom` |
| abort does not wake the consumer | `BodyStreamAbort.WakesAWaitingConsumer` |
| finish keeps the claim | `BodyStreamEof.FinishReturnsAnOutstandingClaim` |
| push does not settle the claim | 17 tests |
| waking the producer on claim release | **not caught, by design** (rule 6: redundant; the test `ShortPushReturns...WithoutWakingAnyone` only checks the no-wake outcome in a state where the wake rule would not fire anyway) |

The last row is an honest gap: no test can distinguish "does not wake on
release" from "wakes on release" because a blocked producer holds no claim, so
the extra call is unobservable. It is harmless, which is why the spec forbids
it only as a style rule, not as a safety rule.

## 5. Fuzzing

The current targets cover HTTP/1 head and body, config and endpoint. Further path, response, protocol and TLS adapter fuzzing is scoped by the milestone exposure and defense contract. [Current fuzz targets](../tests/coring5/fuzz/CMakeLists.txt)

Conventions:

- Differential harnesses where possible (segmentation independence, parse →
  serialize → parse round trip).
- Seed corpora from real traffic + the smuggling table; keep them in
  `tests/coring5/fuzz/corpus/<target>/`.
- Every crash becomes a file in `tests/coring5/fuzz/regressions/<target>/`; the
  `*_replay` ctest runs them on every build.
- Run: `cmake --preset coring5-fuzz && cmake --build --preset coring5-fuzz`,
  then `build-coring5-fuzz/tests/coring5/fuzz/fuzz_http1_head corpus/ -max_total_time=600`.
  CI runs 30 s per target as a smoke test; run longer nightly.

<a id="6-integration-scenarios-still-to-write-by-milestone"></a>

## 6. Integration scenarios by milestone

Use these scenario families for regressions and extensions. M3/M4 historical evidence and remaining deferrals are in the backlog.

- **M3:** upstream refuse / accept-then-reset / hang / partial / slow; slow
  reader and slow writer with bounded RSS; `ulimit -n` low (EMFILE) and a small
  cgroup memory limit.
- **M4:** `curl --http1.1`, chunked bodies, `Expect: 100-continue`,
  `websocat`; client disconnect at every request state; the smuggling corpus
  end to end; static-file path escape (`..`, `%2e%2e`, `%2f`, backslash,
  double-encoding).
- **M5:** Use an in-memory TLS peer for byte-progress and error cases, FakeRing
  for transport accounting and teardown, and a real ring for HTTPS behavior.
  Check SNI certificates, ALPN, wrong-name verification and resumption with
  `openssl s_client`, then run `testssl.sh` against the agreed policy. Require
  zero failed full handshakes during certificate reload on kept listeners.
  See the [M5 deployment qualification](../TODO.md#m5-13).
- **M6:** reload under load with routes/certs/upstreams changing; SIGTERM under
  load; `kill -9` + restart.
- **M8/M10:** `h2spec`; QUIC interop runner; migration; `tc netem` loss/reorder.

## 7. Static analysis and CI

CI (`.github/workflows/coring5.yml`): layering check; build + unit + uring
tests in debug, ASan+UBSan, TSan; libFuzzer smoke for 30 s per target.
`-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion … -Werror`
on all Coring5 targets (`CORING5_WERROR`). Hosted runners may block `io_uring`,
in which case the `uring` label skips; keep a self-hosted runner or a
QEMU/virtme-ng job on a 6.1+ kernel for the real signal.
Valgrind is not useful for `io_uring`; use ASan/TSan.

## Qualification evidence

Each active task in TODO names its applicable evidence categories. The categories below are evidence types, independent of CTest labels. Save revision and local changes, exact commands, build and dependency IDs, effective config, kernel/capabilities, seed, exit status and the actual assertions or raw observations. Record the reason for exclusions and name the task that owns outstanding coverage. [Active checklist](../TODO.md#active-development-backlog)

| Category used in TODO | Required evidence |
| --- | --- |
| Unit | Deterministic boundary, ownership, arithmetic and state-transition assertions, including invalid transitions, stale references and repeated release. |
| FakeRing | Scripted production worker/adapter seam. Exercise partial or interrupted I/O, delayed CQEs, SQ-full, cancellation races and reordering. Save a failing seed or CQE trace. |
| Real ring | Socket/file integration on Linux 6.1+ with the actual kernel, registration and completions. Run on a capable minimum and deployment kernel for lifetime-sensitive changes. Record feature availability, pass and skip counts. |
| Conformance | Applicable protocol suite, version, case list, exclusions and wire-visible results against the supported feature profile. |
| Interop | Independent peer implementations in client and server roles. Record versions, negotiated protocol, trust, resumption and end-to-end outcomes. |
| Alloc-fail | Inject failure at allocation and growth sites in control, workers, libraries and adapters. Verify deterministic rejection/error, rollback, valid old state, accounting and reuse. |
| Fault | Inject partial work, interrupted syscalls, retryable enter errors, stale handles, invalid transitions, unavailable resources and delayed/failed delivery. Check invariants after recovery. |
| Shutdown | Close in every relevant state, cancel more than once, complete late with resources attached, and exercise graceful and forced shutdown. Assert final ownership, fd, slot and buffer counts. |
| Reload | Fail prepare at each reservation, delay or withhold ACK, apply later, overlap pinned generations and shut down in each transaction stage. Check effective routing, trust and release thread. |
| Sanitizers | ASan and UBSan for lifetime/overflow errors, TSan where inter-thread handoffs are involved. Preserve flags and reports. The kernel can still reference memory outside sanitizer visibility, so require explicit quiescence evidence. |
| Fuzz | Persistent malformed-input and state-machine corpora, deterministic replay, coverage scope and actual duration. Retain minimized failures and historical negative runs. |
| Exhaustion | Isolated and simultaneous memory, fd, queue, buffer, handshake, stream, flow and retirement limits. Verify active progress, finite deadlines and recovery without restart. |
| Security | Defensive fixtures scoped to the milestone's threat and trust boundaries. Record rejection reason, affected scope and collateral work. [Security gates](SECURITY.md#protocol-gates) |
| Performance | Reproducible paired measurement with preapproved thresholds. Include individual backend-call latency, fair progress and resource high-water marks. [Profiles](PERFORMANCE.md) |
| Soak | Continuous, time-stamped workload and resource/latency series, including churn, reload and recovery. Preserve interruptions, observation gaps and remaining blockers. [Release soak](PERFORMANCE.md#release-and-soak) |

Keep separate run records for **passed**, **failed/negative**, **skipped/environmentally blocked** and **incomplete**. A negative experiment can establish a design blocker. A passing failure-injection test must show that the expected rejection and recovery actually occurred. Preserve prior results when rerunning a corrected build. Report a required environmentally blocked test against its active task until the named profile runs successfully.

### Lifetime and admission fixtures

At M5.03 pair each ownership-table row with a FakeRing trace and a real-ring case on a capable host. Use return/close instrumentation, fd reuse and lifetime sentinels to observe final cleanup. Cover terminal and intermediate multishot CQEs, a zero-copy result both with and without an advertised notification, linked connect/timeout in either order, a late successful accept/open, cancellation failure, full SQ, CQ backlog, outstanding TLS/relay operations and infrastructure polls. After quiescence require zero owned operations, reconciled leases and no use-after-free, double release or early reuse. A fake injected stale peer handle and a stale completion for an owned operation have distinct expected outcomes. [I/O ownership matrix](INVARIANTS.md#io-ownership-and-quiescence)

At M5.06 use clients that hold every TLS session through a common occupancy checkpoint. Record client handshakes, worker established count, per-peer application-data checks, idle wakeups and continued progress while another admission is rejected. Exercise handle reuse and shrink/regrowth. Use a diagnostic slot-visit counter or trace to catch whole-pool scans at sparse occupancy, due retirement and high load. Compare timed runs without intrusive tracing. [Single-worker profiles](PERFORMANCE.md#baseline-and-qualification-profiles)

For M5–M10 combine fault scheduling with real peers. Test failed reload preparation, unacknowledged publication, stalled versus delayed workers, changing trust against active and idle sessions, socket/stream reuse and shutdown during outstanding work. Reuse the semantic fixture table for every ingress/upstream pair and verify decoded outcomes with independent peers. Keep kernel feature skips and unavailable load profiles visible. [HTTP fixtures](EXCHANGE.md#http-semantic-normalization)
