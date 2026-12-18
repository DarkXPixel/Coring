## Quick Reference (TL;DR)

- I1: `Ring` lives/used only on its worker thread; `Worker` built and `init()`ed on that thread.
- I2: count EVERY CQE-producing submission at queue time via `counted(queued)`; cancel SQEs, linked timeouts (2), SEND_ZC (result and any advertised NOTIF) count; multishot drops on CQE without `F_MORE`; unqueued -> not counted -> shed.
- I3: close = Closing -> counted `cancel_fd` (SQ full: `shutdown(2)`) -> wait `inflight==0` -> close fd -> Closed -> Worker reaps after CQE batch; no `on_cqe` in Closing.
- I4: `HandlePool` `{index, gen32}`, gen 0 invalid; `OpTag` gen:32|index:20|kind:5|pool:4|aux:3; `stale_events` must be 0 for own ops; stale peer links are normal.
- I5 requires infallible worker apply. M5.04 reserves listener handles, FDs and delivery lanes before Commit.
- I6: every byte stream has a bounded queue with high/low watermarks.
- I7: no data-path heap allocation; shed load (`conns_rejected`); fail-stop only for unrecoverable process faults.
- I8: connections store ids (`ListenerId`, `UpstreamId`), never snapshot pointers; worker drops snapshot ref before `ack`.
- I9: every wait has a deadline (`DeadlineKind`, `TimerWheel`).
- I10: never park a provided-buffer `Lease` across idle; copy partial head to bounded staging.
- Key types: `ConnCore`, `ConnPool<T>`, `HandlePool`, `OpTag`, `BufferRing::Lease`, `TimerWheel`, `ReloadAck`, `ConfigSnapshot`.
- Lifecycle FSM: Active -> Draining -> Closing -> Closed.
- Retryable `io_uring_enter` errors (EINTR/EBUSY/EAGAIN) never skip the rest of the loop iteration.
- New connection type checklist: at the end of this file ("Review checklist").
- Sections: I1..I10 detail, then checklist.

# Invariants

These ten rules are the contract every module relies on. Most `io_uring` proxy
bugs are violations of one of them. For each: the rule, why it exists, how it
is enforced in code, and how it is tested.

| #   | Rule (short)                                                                                          | Enforced by                                                                                                                             |
| --- | ----------------------------------------------------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------- |
| I1  | A `Ring` lives and is used only on its worker thread                                                  | `Worker::init()` runs on the worker thread; `WorkerGroup` constructs `Worker` there; `SINGLE_ISSUER` makes the kernel reject violations |
| I2  | Every SQE is counted in-flight at prep time; only a CQE without `F_MORE` decrements                   | `ConnCore::counted()`, `Ring::prep` returns `bool`; `assert` in `ConnCore::begin_cqe`                                                   |
| I3  | fd closed / slot freed only when `Closing && inflight == 0`                                           | `ConnCore::finish()`, `Worker::reap_closed()`                                                                                           |
| I4  | `user_data = gen:32 \| index:20 \| kind:5 \| pool:4 \| aux:3`, checked on every lookup; `stale_events == 0` | `OpTag`, `HandlePool::get`, `WorkerMetrics::stale_events` asserted in tests                                                             |
| I5  | Applying config on a worker is infallible                                                             | M5.04 installs prepared listener resources after Commit                                                       |
| I6  | Every byte stream has a bounded queue with watermarks                                                 | `limits.queue_*_watermark`; relay design in ARCHITECTURE §7 (M3)                                                                        |
| I7  | No heap allocation on the data path; shed load, never `terminate()`                                   | Fixed-capacity pools, `conns_rejected`, SQ-full handling                                                                                |
| I8  | Connections store stable ids, never pointers into a snapshot; retired runtime backing dies on the control thread | M5.14 covers final ownership after an ACK timeout                                                                   |
| I9  | Every wait has a deadline                                                                             | `TimerWheel`, `DeadlineKind`, limits table                                                                                              |
| I10 | Never hold a provided buffer across an idle period                                                    | `BufferRing::Lease` is for one recv→process→send step                                                                                   |

---

## I1 — Ring thread affinity

`IORING_SETUP_SINGLE_ISSUER` binds the ring to the task that created it. The
Coring4 `Worker::create()` was a static factory returning by value, so a ring
created in `main` and used on another thread would fail with `-EEXIST`.
In Coring5 the `Worker` object is constructed inside the thread lambda
(`WorkerGroup::start`) and `init()` creates the ring there.

## I2 — In-flight accounting

A connection may be destroyed only after the kernel can no longer deliver a CQE
that refers to it. So _every_ submission that produces a CQE must be counted,
at the moment it is queued (not when it is submitted):

- **Cancel SQEs have their own CQE** (`OpKind::Cancel`) — counted.
- **Linked timeouts** (`Ring::connect_with_timeout`) cost a second SQE _and_ a
  second CQE — both counted (`counted(queued, 2)`). The pair is queued
  atomically: the call reserves two SQE slots first and returns `false`, queuing
  nothing, if it cannot (a link flag set on an SQE that a forced submit already
  sent would be silently ignored).
- **Multishot** ops (accept, poll, multishot recv) keep producing CQEs with
  `IORING_CQE_F_MORE`; the count drops only on the CQE _without_ it.
- **`SEND_ZC`** retains the buffer and slot through the notification when the result CQE advertises `F_MORE`. A result without that flag is terminal.
- A submission that could not be queued (SQ full after a forced submit) returns
  `false` and must **not** be counted. `counted(bool queued)` encodes this.

```cpp
if (!counted(ctx.ring.recv_provided(fd(), bgid, tag(OpKind::Recv))))
  close(ctx, Errc::Overloaded);          // shed this connection, never terminate
```

## I3 — Close sequence

```
close(why):  state = Closing; cancel timer
             if inflight == 0            → finish()
             else cancel_fd (counted)    → (if SQ full: shutdown(2) requests progress)
each CQE:    --inflight (unless F_MORE); in Closing, T::on_cqe() is NOT called
             if Closing && inflight == 0 → finish()
finish():    close(fd); state = Closed; ctx.mark_closed(handle)
reap:        Worker destroys Closed connections after the CQE batch, never from
             inside their own callback
```

Closing the fd only at the end also prevents fd-number reuse from hitting a
later `cancel_fd` meant for a different socket.

Local hard-close transitions must take effect even when the SQ is full. Queue saturation can defer cancellation submissions while the closing owner retains its pins.

### I/O ownership and quiescence

A prepared SQE takes a lifetime pin as soon as its queue operation succeeds. Before enter, the SQE can be local to liburing or published in the SQ. A successful or short enter transfers the consumed prefix to the kernel. A retryable error can leave an unconsumed suffix. Subsequent enters use the existing SQ head and tail to submit it. Owners retain all queued and submitted pins until their matching completion retires them. An unsuccessful queue call contributes no pin for that operation, even when the call entered the kernel to make room for it. A linked pair reserves two adjacent entries before either is prepared. Keep both pins even if a short enter separates their consumption. A chain ends at the kernel submission boundary. An orphan LINK_TIMEOUT can return `-EINVAL`. [liburing 2.15 submission](https://github.com/axboe/liburing/blob/liburing-2.15/src/queue.c)

Connection tags identify `{pool,index,gen,kind,aux}`. Listener tags identify `{index,gen,kind}` with the listener cancel discriminator. Worker poll, tick and their two cancel requests have distinct fixed tags scoped to one ring. Connection prep uses `ConnCore::counted`, listener prep increments `pending_ops`, and worker infrastructure tracks its target and cancel pins separately. The operation rows below share these queue and submission rules.

Equivalent completion and timer orderings must produce the same logical outcome. A published logical outcome leaves physical ownership intact until all applicable terminal events and reclamation conditions have been satisfied.

| Ring operation | Owner and referenced fd or memory | Completion and safe release | FakeRing representation and coverage |
| --- | --- | --- | --- |
| `accept_once` | One worker-local credit per listener pins the listening FD from SQE queue through target CQE | Transfer or close the accepted FD before returning the credit. Cancel completion retires its own pin. Reap the listener after the batch once both pins are gone | `M504Listener.OneShotCreditSurvivesCancelUntilLateSuccessfulAccept`, Echo and Reload real-ring suites |
| `poll_disconnect`, `poll_multishot` | Connection pins downstream fd. Worker pins mailbox poll and WorkerGroup holds the eventfd through join | Disconnect is single-shot. Mailbox poll ends without `F_MORE`. Wait for its own cancel too | Disconnect and multishot Mailbox with fd. `AdapterIo.DisconnectDuringLinkedDialWaitsForBothCompletions`, `M503Startup`, `WorkerRingTest` |
| `recv`, `recv_provided`, `recv_multishot_provided` | ProxyResponder pins writable stage for ordinary upstream receive. Endpoint pins fd. Provided receives borrow the worker buffer group | Single-shot ends on result. Multishot ends without `F_MORE`. Take and recycle each selected bid once, including a late CQE with no protocol callback | Recv records destination or group and shot mode. `AdapterIo.UpstreamTimeoutWithReceiveInFlightReturns504`, `M503Relay`, `M503Tls`, `M503Ring` |
| `send`, `send_zc` | Endpoint pins fd and exact byte range. Echo retains its receive lease, L4 its head chunk, HTTP/1 its output stage, proxy its TX stage and TLS its per-session wire storage | A conventional result ends the pin. A ZC result advertising `F_MORE` retains the range through `F_NOTIF`. A ZC result without `F_MORE` is terminal. Short send progress is applied once | Send or SendZc records span. `WorkerRingTest.GracefulDrainFinishesShortSend`, `M503Http1`, `M503Relay`, `M503Tls`, `M503Ring` |
| `connect`, `connect_with_timeout` | ConnCore pins peer fd. Dialer pins sockaddr and linked timespec | Plain connect has one result. A linked pair has two terminal CQEs. Drain both before replacing the socket or dial scratch | Connect records fd and sockaddr, LinkTimeout records timespec. `M503Ring`, `M503Relay`, `AdapterIo.DisconnectDuringLinkedDialWaitsForBothCompletions` |
| `open_file`, `stat_file`, `read_file` | FileResponder owns a duplicated directory fd, path storage, `open_how`, `statx` and read stage. ConnCore owns opened file fd | Wait for each request's result before releasing its borrowers. Adopt a successful open result or close it during Closing or rejected dispatch | FileOpen with path and `open_how`, FileStat with result pointer, Read with range and offset. `AdapterIo.FileOpenWinningCloseRaceReleasesReturnedFd`, `AdapterIo.FileReadStopsAtCreditAndSurvivesRootRetirement`, `M503Http1Real` |
| `shutdown`, `cancel_fd`, `cancel_tag` | L4 or closing endpoint, listener, or worker owns the request. fd cancellation retains the fd number through its result | Each request has its own terminal CQE. Cancel success or error leaves the target's original terminal condition in force. Socket shutdown can provoke progress while the CQE pins remain live | Shutdown with fd, Cancel with fd or target tag. `M503Relay`, `M503Http1`, `L4.HalfCloseFromClientStillDeliversTheReply` |
| `timeout` and defensive NOP | Worker pins tick timespec. The defensive linked-pair NOP has no external fd or address and uses reserved tag zero | Timeout needs its own CQE. Ring tracks any defensive NOP until its CQE is reaped. The bounded enter wait uses EXT_ARG and creates no SQE | Tick records timespec. Fake linked-pair prep is atomic and emits no NOP. `M503Startup`, `WorkerRingTest` |
| Buffer registration and publication | Worker owns the registered buffer table and the receive slab. A selected bid has an application lease until recycled | Publish the final returned bids, wait for every receive and send pin, and require successful unregister on the live ring. Release the mapping after unregister and the slab after ring teardown | FakeBufferRing tracks selected, leased, returned and published state by BID. `M503Http1.HardStopKeepsStageAndFdUntilTerminalAndRetriesUnregister`, `M503Ring` |

Plain connect, SEND_ZC and provided multishot receive are raw-ring capabilities exercised by its socket fixture. The no-notification SEND_ZC prep rejection is tested via the raw UAPI. The serving worker uses linked TCP connects, conventional sends and single-shot provided receives. Splice and receive zero-copy have no production ownership path. Any future worker use of the raw APIs needs its own ownership coverage. [Multishot contract](https://github.com/axboe/liburing/blob/liburing-2.15/man/io_uring_multishot.7) · [SEND_ZC contract](https://github.com/axboe/liburing/blob/liburing-2.15/man/io_uring_prep_send_zc.3)

Upstream dials use absolute monotonic LINK_TIMEOUTs for their per-attempt slices. A worker-local TimerWheel node enforces the overall budget independently of SQ space or link formation. Reaping observes the dial deadline at the iteration's monotonic sample. A success observed at or after its slice expires is discarded. A timer reporting expiry takes precedence over a successful connect. Normal link cancellation is resolved with the connect result. A timeout setup error aborts the dial and uses normal cancel/close ownership rules. The overall wheel deadline is rounded up to a tick and handled on worker progress, including SQ-full iterations. Expiry starts cancellation and retains all fd, address, timeout and slot pins through terminal CQEs.

During final drain, stop tick and mailbox rearming. Submit and retire their cancels and consume their target CQEs. The cancellation queues use one embedded node per owner. Each iteration visits at most 32 listener entries and 32 connection entries, rotates unresolved entries to the tail, and unlinks an entry before its owner can be reused. Listener and connection slots reap after the CQ batch. A listener with a pending accept or cancel stays live and occupies its slot during reload preparation. Removed listeners reap when their pins retire, and Commit installs only into slots reserved during Prepare.

The transport check covers unconsumed SQ entries, visible CQ entries, CQ overflow backlog, and known defensive NOPs. Empty SQ means the kernel consumed the published entries. Empty CQ means no entries are currently visible to reap. In either mode a request can still hold a kernel reference. With DEFER_TASKRUN, completion work can wait for `io_uring_enter(GETEVENTS)`. The fallback has regular task-work delivery and can still have outstanding requests. On Linux 6.1 the SQ task-work hint is conditional on `IORING_SETUP_TASKRUN_FLAG`, which Coring does not request. Neither the hint nor its absence is an ownership proof. Wait and no-wait service enters drive event delivery while owner pins are held. [Linux 6.1 task work](https://github.com/torvalds/linux/blob/v6.1/io_uring/io_uring.c#L1041-L1090) · [Setup flags](https://man7.org/linux/man-pages/man2/io_uring_setup.2.html) · [liburing 2.15 enter paths](https://github.com/axboe/liburing/blob/liburing-2.15/src/queue.c)

Ordinary destruction additionally requires every application owner to reconcile, return and publish provided buffers, and successfully unregister on the live ring. NODROP and EXT_ARG are required. SQ drops, unrecoverably lost CQEs and stale own-operation completions invalidate the proof. Stale peer links remain valid lookup outcomes. A stale own-operation CQE cannot release the current slot generation. A BufferRing is stationary after allocation. Its owning pointer can move during initialization, and leases always borrow the same object. Future pool changes must preserve that address while it is borrowed.

The worker attempts quiescence until five seconds after its drain deadline, with a process watchdog for a stalled worker or control join. Unrecoverable enter errors and interrupted dispatch take immediate process fail-stop because their batch cannot be safely replayed. On fail-stop, the process retains unreconciled owners through kernel exit. The ring release path can defer kernel cleanup. The buffer unregister helper only unmaps its buffer table after successful unregister. [Shutdown policy](OPERATIONS.md#shutdown-escalation) · [Linux 6.1 ring release](https://github.com/torvalds/linux/blob/v6.1/io_uring/io_uring.c#L2625-L2662) · [liburing buffer unregister](https://github.com/axboe/liburing/blob/liburing-2.15/src/setup.c#L670-L680)

## I4 — Handles and the generation tripwire

`HandlePool` handles are `{index, gen}`; `gen == 0` is invalid; `gen` is a
plain 32-bit counter skipping 0 on wrap (once per 2^32 reuses of one slot).

**What `gen` is for.** For a connection's _own_ in-flight ops, I3 already
guarantees no stale CQE can exist; `gen` is a free tripwire that turns a
violation (bytes delivered to the wrong client) into a counted, harmless event:

```cpp
Connection *c = connections_->get(cqe.tag.handle());
if (c == nullptr) inc(metrics.stale_events);   // must be 0 forever
```

**Where `gen` is real logic**, not just a tripwire: peer links between
connections (client ↔ upstream — the peer can die at any time), mailbox/ack
messages that cross threads or loop iterations, a future QUIC CID → connection
map. Stale hits there are normal and must be handled, not counted as bugs.

Why 32 bits and no quarantine: with a 16-bit generation a hot slot in a
connection-churn benchmark wraps within minutes; at 32 bits it takes days to
years depending on load, and I3 means a stale reference to the _same_ slot
cannot survive anyway. `HandlePool::debug_set_generation` exists so tests can
exercise the wrap (`GenerationNeverBecomesZeroOnWrap`).

Tests/CI must assert `stale_events == 0` (integration tests do).

## I5 — Infallible apply

Control prepares snapshots and sockets and workers reserve actual listener handles before Commit. Each worker consumes its reserved resources during installation. A full SQ defers accept arming while the installed slot retains its FD. M5.14 accounts for transitively retained generation resources through terminal handoff and last-owner release. [Transaction contract](CONFIG_AND_RELOAD.md#transaction-lifecycle)

## I6 — Bounded queues

See ARCHITECTURE §7. A direction pauses its source above the high watermark
and resumes below the low watermark; data that arrives after the pause decision
is still accepted; the queue itself is bounded by pool-backed storage, so it
cannot grow without limit.

## I7 — No data-path allocation, no terminate

- Current connection pools are fixed at startup. Exhaustion increments `conns_rejected` and closes the new fd. M5.02 changes capacity management only for an opt-in scalable profile. Control funds and prepares segments within the hard ceiling. Serving uses worker-local free lists and preserves zero system-heap fallback. Existing fixed-capacity configurations retain their documented behavior.
- SQ exhaustion ⇒ `Ring::prep_*` forces one submit and retries; if still full it
  returns `false`; callers shed the connection. The worker loop re-arms its own
  tick/mailbox ops on the next iteration instead of aborting.
- Unrecoverable ring or ownership faults use the process fail-stop policy.

## I8 — Snapshots

- Connections keep `ListenerId`/`RouteBinding`/`UpstreamId`, and look things up
  per request, so keep-alive connections see new config on their next request.
- A worker hands off its old snapshot before ACK. Active work pins only the prepared resources it needs. Control retains the handoff owner through terminal acknowledgement even after ACK timeout. While runtime accounting is open, control retains private backing until public loans end and the applicable I/O ownership conditions are met. After join, surviving administrative loans own ordinary configuration data until their final release. [Generation retirement](CONFIG_AND_RELOAD.md#transaction-lifecycle)

## I9 — Deadlines

Every wait has a `DeadlineKind` and a configured limit: idle, header read, body
idle, upstream connect, upstream first byte, write stall, keep-alive, max
lifetime, drain. The timer wheel is one coarse wheel per worker (resolution
`runtime.tick_ms`); only `connect` uses a `LINK_TIMEOUT`. The implemented echo, TCP relay and HTTP/1 paths arm deadlines for their respective states. M5.07 must demonstrate timely expiry under CQ, handshake and admission pressure.

Retry scheduling, timer rounding and backpressure must preserve the established absolute deadline. A rounded TimerWheel wake can delay observation. Decisions that observe the deadline use its original monotonic value.

## I10 — No buffers parked on idle connections

Provided buffers are chosen by the kernel when data arrives, which is why
100k idle connections cost no receive buffers. Parking a lease on an idle
connection would defeat that and starve the ring. A partial request head is
copied into a bounded per-connection staging area and the lease released.

---

### Resource and scheduling extensions for M5–M10

I4 also constrains segmented pools. Keep stable addresses and index-to-segment identity, retain generation history across empty-segment removal and regrowth, and validate representable OpTag indices before admission. Reclamation waits for kernel, application, timer and queued references. Free-list operations and retirement slices have bounded serving cost.

I6/I7 require distinct connection, handshake, stream, flow and buffer budgets. Protect a reserve that only admitted work, mandatory protocol/control events, cancellation, drain and reclamation may consume. Verify an allocation-free resource-return path or a separately reserved completion path under simultaneous exhaustion. A bounded wait ends in a safe deadline action. Resume admission below the low watermark. Charge shared resources once, including transitively retained generations, until the last dependent release. [Memory model](ARCHITECTURE.md#process-memory-budget)

I1/I7 apply to callbacks, admissions, failure handling, records and bounded handoffs while serving. All specialized queues need bounded service, continuation, overflow policy and progress metrics. Permit idle ring waiting only after checking all runnable work. Cold initialization, configuration preparation and expensive retirement have separate ownership and timing. For nonpreemptible crypto, protocol and allocator calls the measured latency contract applies to one call as well as the entire iteration. [Scheduler](ARCHITECTURE.md#bounded-cooperative-scheduling)

I5/I8 separate config generation, effective TLS security policy and ticket epoch. Existing configurations use global revocation on accepted reloads. Qualified affected mode preserves compatible scopes and rejects incompatible tickets, including ones minted by retiring sessions. Full ACK fences new handshakes on every worker. A PENDING generation retains the necessary keys and contexts. [Migration and revocation](CONFIG_AND_RELOAD.md#ticket-invalidation-and-migration)

## Review checklist for any new connection type (`ConnectionType` concept)

Use this form for each new connection type. The active milestone tasks and acceptance evidence are in the [backlog](../TODO.md#active-development-backlog).

- [ ] Count each successfully queued connection operation at prep. A failed queue keeps ownership local and follows its documented bounded retry or close path.
- [ ] Once closing, issue only the documented cancellation and shutdown work. Account for target completions and any returned resources.
- [ ] No pool destroy from inside a callback; the worker reaps `Closed` slots.
- [ ] Registered in `ConnPools` with its own `PoolId` (no virtual functions).
- [ ] Other connections referenced only by `Handle`; a stale lookup is handled.
- [ ] Copy partial input to bounded staging and return its provided-buffer lease before going idle.
- [ ] Every wait arms a deadline; `on_timer` handles it.
- [ ] `on_drain` finishes the in-progress unit of work and then closes.
- [ ] A `FakeRing`-style test closes it at every state (see TESTING.md).

The `EBUSY` rule for the worker loop: a retryable `io_uring_enter` error
(`EINTR`, `EBUSY`, `EAGAIN`) never skips the rest of the iteration — the loop
flushes CQ overflow, reaps, runs timers and housekeeping, then waits again.
