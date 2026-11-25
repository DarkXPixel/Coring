# Coring5 milestones

This file tracks the active M5 implementation plan and preserves the M0–M4 acceptance record. [Roadmap](docs/ROADMAP.md) · [Coring5 guide](CORING5_GUIDE.md)

## Milestone status

| Milestone | Status | Evidence |
| --- | --- | --- |
| M0 | Complete | Coring5 module tree, `-Werror`, layering check, sanitizer presets, and CI. Test discovery is enabled explicitly in CI and the Coring5 presets. CI fails on empty test selections. |
| M1 | Complete | Worker and connections share the compile-time ring seam with FakeRing. The 3,000 seeded connection schedules and 2,000 Exchange schedules cover pool recovery, zero stale events, and reaping after the final CQE. |
| M2 | Complete | Nonblocking bounded admin clients, graceful signal drain, access-log sink and rotation, and the NUMA-aware `tools/coring5_cpus.py`. The SIGTERM and echo scaling measurements below passed. |
| M3 | Implementation complete. Physical-link acceptance deferred. | L4 relay and policy, bounded slow readers, and one-million-connection churn verified. The tuned relay reached 33.41 Gb/s against a 193–200 Gb/s direct loopback baseline. |
| M4 | Complete | All four HTTP/1 handlers, idle upstream reuse, conditional files, response trailers, and the WebSocket switch are implemented. Acceptance evidence includes prior one-hour HTTP head and body fuzz runs, the smuggling corpus, the nginx comparison, and a later trailer-aware fuzz smoke run. |
| M5 | Inbound HTTP/1 TLS termination implemented through M5.4. | HTTPS supports cross-worker resumption with rotating ticket keys. Deployment qualification and M5.5 acceptance remain open. |

- [x] Review the standalone guide against both CLIs, the config loader and route bindings, and runtime workflows. The earlier smoke test is recorded below. [Coring5 guide](CORING5_GUIDE.md)
- [x] Keep ADR 0010 Accepted, including the policy to reopen the static-file path and read fresh metadata from the fd that serves the response. [ADR 0010](docs/adr/0010-m4-exchange-layer-sessions-tls-static.md)

### Deferred work

- **M3 physical-link iperf3 acceptance** needs a representative network link. The single-host setup supplied a loopback baseline and relay measurements. Optional L4 `splice` remains deferred.
- **M4 one-hour fuzz refresh with the current harness** is outside the bounded closeout. The historical hour runs and the later trailer-aware smoke runs are recorded separately below.
- Legacy tree relocation and removal are outside this Coring5 closeout.

## M5 TLS implementation plan

The listener-side certificate catalogue in the roadmap points to inbound HTTP/1 TLS termination as the planning baseline. Reuse `Http1Conn`, the sans-I/O `ServerSession` and the existing Exchange handlers. Higher HTTP versions remain in M8/M10. [Roadmap M5](docs/ROADMAP.md#m5--tls-3-wk)

### M5.0 Resolve scope and feasibility

- [ ] Confirm the ingress scope before adding schema. The roadmap leaves upstream TLS and client-certificate authentication unspecified. Raw L4 relay already passes bytes through. Any SNI-based L4 routing would require a separate scope decision.
- [ ] Agree on the minimum supported OpenSSL version, supported TLS versions and policy, build/deployment opt-in or mandatory linkage, SNI matching and default behavior, and ALPN behavior for absent or unsupported offers. HTTP/1.1 is the only implemented application protocol for TLS. Agree on behavior when SNI and HTTP Host differ. Keep HTTP route matching in the HTTP layer.
- [ ] Decide whether a kept listener can switch between plaintext and TLS, or must reject that change before publish. Plan certificate replacement on the same socket in either case. Set ticket key lifetime, rotation overlap, resumption scope and invalidation policy for certificate or security-policy changes. Decide the early-data policy explicitly before enabling it.
- [ ] Check the OpenSSL allocation and synchronization behavior with the proposed deployment build. Instrument library allocations as well as C++ allocations on accept, full and resumed handshakes, record I/O, recovery, and teardown. Account for backend-internal buffering, fixed worker storage, and per-iteration work. Choose how TLS sessions fit the startup connection budget, how capacity is reclaimed, and where cold creation and retirement occur. Qualify the pinned deployment build and provider configuration against the Gate 1 contract before enabling TLS.

M5.2 implements certificate bindings for inbound HTTP/1 only. It adopts the M5.1 TLS 1.3 and HTTP/1.1 ALPN prototype policy. Absent ALPN is accepted and an offer without HTTP/1.1 is rejected. SNI matches exact ASCII DNS names case-insensitively within the listener's set. Absent and unmatched SNI use the required default. A kept listener may change certificate sets while retaining its socket. Changing its plaintext/TLS mode requires a restart. The control arena is reserved at startup when a certificate catalogue is declared.

Deployment OpenSSL and provider choices, HTTPS capacity, SNI/HTTP Host mismatch handling, upstream TLS and client certificates remain open. M5.4 settles the ticket, resumption and early-data policies for the current implementation.

#### Gate 1 feasibility review

Stock OpenSSL with its default allocator fails I7. The audit covers inbound HTTP/1.1 TLS termination and uses upstream OpenSSL 4.1.0 source, matching the version reported by the host CLI and pkg-config at the time of review. The deployment version and provider policy remain open.

- **Accept and handshake.** `SSL_new` and BIO creation allocate. Preparing contexts, certs and keys off-loop removes cold setup from accept. A full TLS 1.3 `SSL_do_handshake` still creates and grows handshake storage, creates a session, and allocates fresh KDF contexts during key derivation even when algorithms are cached. Moving object creation off-loop or warming a reused `SSL` cannot remove those per-handshake allocations. [Handshake state machine](https://github.com/openssl/openssl/blob/openssl-4.1.0/ssl/statem/statem.c#L450) · [TLS 1.3 key derivation](https://github.com/openssl/openssl/blob/openssl-4.1.0/ssl/tls13_enc.c#L209) · [KDF context allocation](https://github.com/openssl/openssl/blob/openssl-4.1.0/crypto/evp/kdf_lib.c#L24)
- **Record I/O.** `SSL_read` and `SSL_write` use internal record buffers. `SSL_alloc_buffers` can prepare the current buffers and leaving `SSL_MODE_RELEASE_BUFFERS` off avoids idle release and reallocation. A peer's TLS 1.3 KeyUpdate can still drive key derivation and allocate a replacement record layer during a read. Include first I/O, partial writes, alerts, malformed input, retry, shutdown and teardown in any deployment audit. [Buffer API](https://docs.openssl.org/4.1/man3/SSL_alloc_buffers/) · [KeyUpdate processing](https://github.com/openssl/openssl/blob/openssl-4.1.0/ssl/statem/statem_lib.c#L698) · [Record-layer allocation](https://github.com/openssl/openssl/blob/openssl-4.1.0/ssl/record/methods/tls_common.c#L1223)
- **Sessions, tickets and synchronization.** The server creates an internal `SSL_SESSION` on a full handshake even with resumption disabled. Ticket issue and decode add serialization, crypto contexts and session objects. The shared internal session cache uses locks, and provider fetch, RNG, error state and reference lifetimes need a deployment-specific audit even with published contexts treated as immutable. For a first feasibility prototype, disable the internal cache, set TLS 1.3 ticket count to zero, disable TLS 1.2 tickets if enabled, and keep early data off. Audit full and resumed handshakes separately before enabling tickets. [Session creation and cache](https://github.com/openssl/openssl/blob/openssl-4.1.0/ssl/ssl_sess.c#L444) · [Ticket implementation](https://github.com/openssl/openssl/blob/openssl-4.1.0/ssl/statem/statem_srvr.c#L4464) · [Ticket controls](https://docs.openssl.org/4.1/man3/SSL_CTX_set_num_tickets/)

#### Gate 1 I7 policy decision

- [x] **Select Option A and close Gate 1 for advancing M5.1.** I7 permits OpenSSL allocator calls serviced entirely by startup-reserved, fixed-capacity pools, with zero runtime pool growth, zero data-path system-heap allocation, and zero heap fallback. Install process-wide `CRYPTO_set_mem_functions` hooks before the first OpenSSL allocation. Fail TLS startup if hooks or the required reservation cannot be established. [Allocator hooks](https://docs.openssl.org/4.1/man3/OPENSSL_malloc/)

- **Startup bounds.** Fix a maximum number of TLS slots per worker within its connection budget. Reserve fixed, nonzero capacities for ciphertext ingress, ciphertext egress, staged plaintext, and exactly one ciphertext send buffer per slot. The ingress capacity must cover the largest permitted receive completion. Bound total slot storage by the slot count times the sum of these capacities and fixed per-slot metadata. Reserve a separate fixed byte budget for OpenSSL per worker, including allocator overhead, with a fixed per-session byte quota within it. Reserve a fixed control-side byte budget and cap the number of live and retired certificate and ticket generations. Validate the numeric limits and aggregate reservation at startup. Changes that increase a pool require restart. The backend budget values depend on deployment qualification.
- **I7 exhaustion and ownership.** Charge allocation and realloc, including any transient overlap, to the owning pool and quota. Return allocation failure on exhaustion and preserve the old block on failed realloc. Track allocation ownership through teardown and retirement, cleanse recycled secret-bearing storage, and keep worker allocation and frees local. Retire control-owned resources on the control thread through the approved handoff. Reject accepts on slot exhaustion. On backend exhaustion, account for the rejection or TLS failure, close through the normal counted path, and return session capacity after backend cleanup and the final CQEs. A control-side budget failure rejects the candidate generation before publish. No worker termination or hidden fallback.
- **I1–I4.** Keep ring, fd, and session ownership on the worker. Count every queued operation, keep its buffers valid through the final CQE, and reap after the CQE batch. Use generation-checked handles for completion lookup.
- **I5 and I8.** Prepare certificate and ticket generations on the control thread before publishing. Sessions pin only the prepared generation they need. Drop the old snapshot ref before ack and retire prepared resources on the control side after the final use, including delayed acks.
- **I6, I9 and I10.** Bound bytes and per-loop work. Pause and resume against available receive and output credit, apply deadlines to stalled phases, and release provided-buffer leases during the CQE step.
- **Layering.** Keep `tls -> base` and the byte interface free of fd and ring types. Keep OpenSSL private to `coring5_tls`. Add caller edges from `runtime` and `proto/http1conn` when needed, in both CMake and the layering checker. `http`, `mem`, and `config` remain independent of `io` and OpenSSL.

Before enabling TLS on listeners, instrument hook calls and all C/C++, provider, and OS allocations outside the hooks. Qualify peak storage, synchronization and recovery under exhaustion for accept, full and resumed handshakes, record I/O including KeyUpdate, and teardown. Deployment qualification and the remaining M5.0 decisions stay open.

Bounded verification for the Gate 1 decision record and M5.1 design. The scratch `coring5-debug` build of `coringd` passed with `CORING5_WERROR=ON` and tests disabled. The layering checker ran from the scratch directory and passed with 104 files and zero violations. No executed check skipped. CTest, real-ring checks, fuzzing and benchmarks were outside the run. Deployment allocation counts and TLS acceptance evidence remain open.

### M5.1 Build the bounded sans-I/O TLS engine

#### Byte interface and ownership

- **Input and progress.** `feed_ciphertext` copies into preallocated ingress storage and reports the accepted byte count. Expose receive credit so the transport can reserve space for the maximum bytes each outstanding receive can deliver. On CQE, copy into that reservation, return unused credit and release the provided-buffer lease. Signal TCP EOF separately and process buffered input before classifying clean TLS closure or truncation.
- **Plaintext.** `read_plaintext` writes into caller storage up to the HTTP session's receive credit. `write_plaintext` reports bytes accepted into bounded, slot-owned staging, which is the amount the HTTP session can consume. Keep the exact staged span and length submitted to the backend stable across `WANT_READ` or `WANT_WRITE` until that write completes or fails. [Nonblocking TLS](https://docs.openssl.org/4.1/man7/ossl-guide-tls-client-non-block/) · [Write retry semantics](https://docs.openssl.org/4.1/man3/SSL_write/)
- **Output and send lifetime.** Drain ciphertext in order into one preallocated transport send buffer per TLS slot, freeing only the engine bytes copied there. Keep transport bytes stable until their counted send CQE. Advance by the completed byte count and resubmit an unsent suffix before draining more. Count engine output and transport staging in the same slot budget.
- **Driving the engine.** Give the worker independent state, progress and wait information so it can drain pending ciphertext even while the engine waits for input. Expose handshake completion, SNI/ALPN, alerts and close state as slot-lifetime values or views. Use bounded calls and bytes per iteration, wake on input or returned output credit, and use handshake, I/O and shutdown deadlines.
- **Storage and backend binding.** The skeleton exposes caller-owned fixed ingress and egress queues for a custom BIO. Their capacities and the plaintext and send staging capacities are set by the spans supplied to each slot. Charge backend record, handshake, and BIO object allocations to the separate OpenSSL pool budget.

- [x] Implement and build the backend-independent `TlsSession` skeleton. It reserves credit for one receive, preserves the exact pending write span across retries, and stages ciphertext in one send buffer per slot until completion. Build `coring5_tls` with `-Werror` and verify its `tls -> base` edge.
- [x] Implement the private OpenSSL binding and startup-reserved allocator hooks. Exercise the byte adapter and allocation failure paths with an in-memory peer.
- [x] Add private OpenSSL linkage in `src/coring5/CMakeLists.txt`. Build the affected targets with `-Werror` and keep the TLS engine testable without a ring.
- [ ] Qualify capacity, fragmentation, allocator scan cost, provider synchronization, and recovery under exhaustion with the deployment build. Include queued handshake and record bytes, write retries, KeyUpdate, and the M5.4 resumption path in the acceptance evidence. Set the deployed pool sizes from that evidence.

Skeleton verification used the `coring5-debug` preset in a scratch directory under `/tmp`. `coring5_tls` built with `CORING5_WERROR=ON`, and the layering checker scanned 107 files with zero violations. No executed check skipped. CTest, real-ring checks, fuzzing, and benchmarks were outside this run.

#### OpenSSL implementation

- `start_openssl` validates the control and worker byte budgets, slot count, per-slot quota and aggregate size. It maps and prefaults the storage before installing the process-wide hooks. OpenSSL and its arenas live through process-exit cleanup. Bind each worker to its reserved arena before creating backends, and release its OpenSSL thread state after destroying the last backend.
- Allocation sizes include alignment and block headers. The worker's slots share its fixed arena, with a byte quota per slot. The allocator coalesces free blocks and cleanses released payloads. A growing realloc charges both blocks until the copy succeeds. Failure preserves the old block. Foreign-thread frees are deferred to the allocation owner for collection, and foreign-thread realloc fails with the original block intact. Live blocks retain their quota charge through slot reuse. Slot, arena, or quota exhaustion returns `Overloaded` from backend operations. Startup failure after installing the hooks requires a restart.
- The custom BIO borrows the slot's ingress and egress queues for one OpenSSL call at a time. Full output queues request write credit. Drained ingress becomes EOF only after the transport reports it. `TlsSession` retains a write span through retries and cleanses bytes when consumed or discarded. `TlsSendBuffer` retains the unsent ciphertext suffix through short completions.
- The standalone context loads one PEM certificate chain and matching unencrypted key on the control thread. The prototype uses TLS 1.3, selects HTTP/1.1 when offered, rejects an ALPN offer without HTTP/1.1, and accepts an absent offer. The session cache, tickets, early data, and automatic OpenSSL config loading are disabled for this prototype. CMake requires OpenSSL 3.0 or newer to build `coring5_tls`. The deployment version and policies remain open.

Backend verification used the `coring5-debug` preset under `/tmp` with `CORING5_WERROR=ON` and OpenSSL 4.1.0. `coring5_tls` and `coringd` built, and the layering checker scanned 111 files with zero violations. A scratch in-memory check passed with and without UBSan instrumentation of the Coring TLS code. It covered fragmented handshakes and records, short ciphertext completions, write retries, clean shutdown, truncation, late hook rejection, realloc preservation, and quota exhaustion during setup and handshake. No executed check skipped. CTest, real-ring checks, fuzzing, and benchmarks were outside this run.

### M5.2 Prepare and publish certificate generations

- [x] Add ring- and OpenSSL-independent `[[certificate_set]]` metadata and pure validation. Each set declares a default `cert_file` and `key_file`. Optional `[[certificate_set.sni]]` entries declare an exact DNS `name` and their own files. Allow up to 32 sets with case-sensitive names of 1–64 ASCII letters, digits, dots, underscores or hyphens, and up to 16 SNI entries per set. Reject duplicate names, missing defaults, bad paths and unsupported or unknown `listener.tls` bindings.
- [x] Load all declared sets with the existing PEM loader on the control side. Use the same preparation for `coringd --check-config` before starting workers or binding sockets. Publish prepared sets alongside the snapshot through `ConfigManager` and `ApplyConfig`. Startup reserves a provisional 16 MiB control arena. Serialized admin and signal reloads use that same arena.
- [x] Install each prepared set on its worker listener slot before ack. The sans-I/O backend takes a reference to that set through its final OpenSSL teardown. The control side retains up to four current or retired generations, including delayed mailbox deliveries and session pins. Collect unused sets during reload or after workers join at shutdown. Preserve kept sockets and per-request route lookup.
- [x] Reopen PEM paths on every reload. The in-memory check verified new material at the same path, a pending handshake choosing the old certificate after publication, and application data on an established session after rotation. The daemon rejected bad material before publication and kept the prior generation and sockets. Reload and status report `tls_generation` without exposing credential material.
- [x] Pass the listener slot's prepared set to the counted transport when accepting HTTPS. A short live check covered a handshake accepted before reload, an existing HTTPS connection, and a fresh handshake after ack. Rotation under continuous handshake load remains in M5.5.

Bounded M5.2 verification used the `coring5-debug` preset under `/tmp` with `CORING5_WERROR=ON` and OpenSSL 4.1.0. `coringd`, the config and FakeRing worker tests, and the reload test target built. The layering checker scanned 115 files with zero violations. All 19 selected CTest cases passed, including two real-ring reload cases. A scratch CLI check covered valid, missing, corrupt, mismatched and encrypted PEM material, admin and SIGHUP reloads, socket identity, plaintext service and shutdown. A scratch in-memory check covered SNI/ALPN, old and new certificate serials, delayed publication, the retention limit and reclamation. No executed check skipped. Long tests, fuzzing and benchmarks were outside this run.

### M5.3 Wire HTTPS into the HTTP/1 connection lifecycle

- [x] Bind OpenSSL arenas on their worker threads and release the thread state after TLS teardown. A startup certificate catalogue reserves up to 64 TLS slots per worker within the HTTP/1 pool. The provisional worker arena budgets 256 KiB per slot plus 2 MiB per worker. The four slot buffers stay reserved through reap. Ciphertext ingress is at least 32 KiB and fits the largest provided-buffer completion. Slot, arena and quota exhaustion use the existing rejection and close accounting.
- [x] Select the transport and pin the published certificate set at accept. Feed decrypted bytes into `ServerSession` with receive credit after negotiation. Advance HTTP output by bytes staged in TLS and ciphertext output by bytes completed on the socket. Retain write retry spans and unsent ciphertext through their last use. Regenerate `X-Forwarded-Proto` with `ProxyForwarding::tls`. Plaintext HTTP/1 and raw L4 use their existing paths.
- [x] Drive counted socket I/O through `ConnCore` and the production/FakeRing seam. Each ready TLS slot gets at most one handshake or shutdown step per worker iteration. An established slot gets up to one read and one write step. Handshake and close-alert waits use `header_timeout_ms`. Pending ciphertext and retryable writes have a write-stall deadline refreshed by socket send completions. Receive leases return after copying into ingress, and the TLS slot and certificate pin survive until connection reap.
- [x] Drain established HTTP requests on daemon shutdown and cancel incomplete handshakes. On HTTP close, keep the write-stall deadline until the final application ciphertext completes on the socket. Then start the shutdown deadline, send `close_notify`, and wait for the peer alert. A peer alert ends HTTP input and triggers the reciprocal alert. TCP EOF without a peer alert is truncation. TLS failures can flush an already generated fatal alert within the shutdown deadline.
- [x] Run bounded verification for exhaustion, stalled peers, fragmented reads, short sends, SQ-full rejection, late completions, and HTTP/TLS teardown. Exercise HTTPS responses, static files, reverse proxy forwarding, WebSocket switching, and plaintext and raw relay regressions.

The scratch `coring5-debug` build under `/tmp` passed with `CORING5_WERROR=ON` and OpenSSL 4.1.0. The layering checker scanned 117 files with zero violations. All 87 selected CTest cases passed, including nine real-ring cases. Zero selected checks skipped. FakeRing verified zero live connections, TLS slots, and exchanges, zero inflight operations at close, zero stale own-op events, and restored pools, leases and fds. Scratch checks forced slot reuse after OpenSSL arena and quota failures at setup and handshake.

A two-worker real-ring smoke covered HTTPS keep-alive, static streaming, proxy scheme regeneration, WebSocket switching, ALPN rejection alerts, certificate pins across reload, raw EOF, stalled handshake/write/shutdown, and daemon drain. The same smoke passed with a scratch 128-byte ciphertext egress queue to force TLS write retries. The run was limited to targeted checks and short smokes. Deployment allocator and provider qualification remains open in M5.1, and ticket rotation and milestone acceptance remain open in M5.4 and M5.5.

After the shutdown deadline change, a fresh scratch `coring5-debug` build passed with `CORING5_WERROR=ON` and OpenSSL 4.1.0. All 32 selected CTest cases passed, including 21 real-ring cases. The new FakeRing case verified that a short fatal-alert send keeps the TLS slot and socket live through the final send completion. The layering checker reported zero violations across 117 files. Both HTTPS smokes and the three scratch arena and quota exhaustion checks passed. Skips were zero. Long tests, fuzzers, and benchmarks were outside this run.

#### Follow-up: TLS resources on reload

- [x] Size one shared TLS pool per worker from an explicit TLS session limit within the startup HTTP/1 capacity. Prepare the pool when the first TLS listener is enabled, including by reload. Prepare certificate sets and all worker resources before publishing. A preparation failure leaves the current config serving.
- [x] Stop issuing TLS slots when the last TLS listener is removed. Let existing connections retain their slots and certificate generation through the final counted CQE and reap, then release the transport buffers. Use a bounded drain when reclamation needs a deadline. Reuse a compatible pool if TLS is re-enabled while older connections are draining.
- [x] Qualify OpenSSL worker arena reclamation separately. Keep the process-wide allocator hooks installed. Reclaim a retired worker arena only after its backends and OpenSSL thread state are torn down, deferred frees are processed, and zero live blocks are confirmed. Keep the arena available for reuse while those conditions remain unverified.
- [x] Add focused checks for enablement from zero TLS slots, failed preparation, disablement with active sessions, and re-enable during drain. Check delayed reload delivery and ack timeouts, certificate pins, zero stale own-op events, and resource reclamation after the final CQE.

The restart-only `[runtime] tls_sessions_per_worker` limit fits the startup HTTP/1 pool. Workers stage TLS resources before the first TLS publish. A preparation timeout abandons the reservation, while a published apply keeps its reservation through delayed delivery. Kept sockets can switch mode for new accepts. Disabling the last TLS listener bounds existing sessions with `drain_timeout_ms`. Re-enable preserves those deadlines and reuses the pool. Transport buffers retire after counted reap. OpenSSL backing storage retires after backend teardown, thread cleanup and a zero-live-block check, with deferred frees retried on worker ticks and after join.

The scratch `coring5-debug` build under `/tmp` passed with `CORING5_WERROR=ON`, `-Werror` and OpenSSL 4.1.0. The layering checker found zero violations across 117 files. All 19 focused CTest cases passed, including four real-ring cases. Skips were zero. FakeRing checked delayed apply, abandoned preparation, late accepts, retained certificate pins, pool reuse, final-CQE reclamation and zero stale own-op events. The allocator check held a live block across worker teardown and reuse, then freed it on another thread and verified reclamation. The real-ring TLS reload forced PEM and worker preparation failures, kept plaintext serving, then enabled HTTPS on the same socket and served an established TLS session after disabling TLS for new accepts. Deployment allocator and provider qualification remains open in M5.1.

### M5.4 Add rotating session tickets

- [x] Prepare and rotate shared ticket keys in the control arena on a schedule independent of config reload. Publish immutable rings through the worker mailboxes. Retain the prior ring until ack and cleanse retired storage on control. Bound each ring to three keys and retain at most the current ring, one awaiting retirement and one unpublished reload candidate.
- [x] Verify cross-worker resumption, overlap renewal and full handshakes after retirement or policy invalidation. Verify listener and SNI scope, corrupted tickets and certificate reload during rotation. Ticket key material stays out of logs and stats.

Tickets expire after one hour. A key issues for one hour and can decrypt for one more hour to renew still-valid tickets. Control stages the next issuing key before its window starts, so adjacent publications can both resume tickets during overlap. Workers enforce the time windows even if an ack is delayed. TLS 1.3 tickets are scoped to the stable listener ID and the exact case-insensitive SNI offer, including unmatched names and the distinct absent-SNI case. Certificate selection runs before PSK processing. Stateful caching and early data remain disabled. [OpenSSL ClientHello callback](https://docs.openssl.org/3.0/man3/SSL_CTX_set_client_hello_cb/) · [OpenSSL ticket callbacks](https://docs.openssl.org/3.0/man3/SSL_CTX_set_session_ticket_cb/)

Every successful config reload with active TLS invalidates prior tickets, including route-only reloads. Control waits for all workers to withdraw the old ticket keys before publishing the new policy. A withdrawal timeout leaves the old config in service and maintenance restores its ticket publication once the withdrawal completes. Established connections keep their negotiated TLS state. Coring's ticket callbacks use bounded worker-local state and arena-backed OpenSSL allocations. Deployment qualification of OpenSSL provider synchronization and allocation behavior remains in M5.1.

The scratch `coring5-debug` build under `/tmp` passed with `CORING5_WERROR=ON` and OpenSSL 4.1.0. The layering checker scanned 117 files with zero violations. All 16 focused CTest cases passed, including four real-ring cases. Skips were zero. The ticket tests advanced the key clock without waiting for real rotation intervals. Long tests, fuzzing and benchmarks were outside the run.

### M5.5 Record milestone acceptance

- [ ] Run the focused sans-I/O, FakeRing and real-ring checks needed by M5 with `-Werror` and zero layering violations. Record skipped cases and run the real-ring gate on an `io_uring`-capable host. Provide a repeatable HTTPS demo with a trusted local test CA and document the implemented config in the guide.
- [ ] Record `openssl s_client` results for SNI certificate selection, wrong-name verification failure, ALPN and resumed sessions. Require a clean `testssl.sh` result against the agreed TLS policy. Record the scanner version, policy and results.
- [ ] Rotate certificates on a kept listener during continuous **full** handshakes. Require zero failed handshakes, valid old/new certs during the worker transition, and only the new cert for full handshakes started after a successful ack. Keep an established HTTPS stream or keep-alive connection active across the reload and verify it still works. Repeat with bad material and verify the prior generation remains active.
- [ ] Record full and resumed handshakes/s per core, workload and configuration, and the worker loop-stall histogram (`coring_loop_ns_p999_upper_bound_max`) under handshake load. Measure inline first. Use the results and an agreed stall budget to decide whether to propose a helper thread and its cross-thread ownership model. kTLS is optional and requires a compatible, measured, capability-probed path with a userspace fallback. [Benchmark methodology](docs/BENCHMARKING.md)

### TLS transport reuse

- [x] Extract the socket-facing part of `http1conn/TlsTransport` into a common TCP TLS adapter in `net/`. Keep `TlsSession` and OpenSSL in `tls/`. The adapter moves plaintext bytes and owns handshake progress, ciphertext I/O, bounded buffers, backpressure and TLS shutdown. Keep HTTP/1 parsing and delivery in `http1conn`, and migrate HTTP/1 as the first caller.
- [ ] Use the same TCP adapter for HTTPS in M8. Select HTTP/1.1 or HTTP/2 through ALPN on listeners that enable both. Use the adapter for L4 listeners if TLS termination is added. L4 passthrough continues to forward ciphertext directly.
- [ ] For M10, integrate TLS 1.3 through the QUIC backend. QUIC carries the handshake in CRYPTO frames and protects its own packets. Reuse certificate preparation, SNI policy and control-side ticket rotation where supported by the backend. Keep TCP and QUIC ticket scopes separate, negotiate `h3` through ALPN, and leave early data disabled. [RFC 9001](https://www.rfc-editor.org/rfc/rfc9001.html#section-4) · [RFC 9114](https://www.rfc-editor.org/rfc/rfc9114.html#section-3.2)
- [x] For the TCP extraction, update the CMake dependencies and layering checker together. Verify the HTTP/1 caller with focused FakeRing tests for counted I/O, deadlines and final-CQE teardown, plus the existing resumption and reload checks.

`net/TlsTransport` owns the pooled TCP TLS buffers and borrows a plaintext interface for each pump. HTTP/1 supplies receive credit, delivers plaintext to its session and advances response output by the bytes staged into TLS. Ready and retirement events identify the owning pool and generation. The connection retains its TLS lease through the final counted CQE and reap.

The scratch `coring5-debug` build under `/tmp` passed with `CORING5_WERROR=ON` and OpenSSL 4.1.0. The layering checker scanned 117 files with zero violations. All 20 focused CTest cases passed, including two real-ring TLS reload cases. Skips were zero. The ticket rotation test client now retries `SSL_read` when an interrupted socket read returns `SSL_ERROR_WANT_READ`. That case passed 10 consecutive reruns. Long tests, fuzzing and benchmarks were outside the run.

## M0–M4 closeout

### Target Files

(Layout: headers `include/coring5/<mod>/`, sources `src/coring5/<mod>/`, tests `tests/coring5/`.)

- `include/coring5/proto/http1/` + `src/coring5/proto/http1/` (BodyFraming, ChunkedDecoder, ResponseWriter)
- `include/coring5/proto/http1session/` + `src/coring5/proto/http1session/` (ServerSession, sans-IO)
- `include/coring5/http/` + `src/coring5/http/` (BodyStream, Exchange, ExchangePool)
- `include/coring5/mem/` (ChunkQueue, ChunkPool)
- `tests/coring5/unit/` (chunked/framing/session tests), `tests/coring5/integration/`
- S2 only: `proto/http1conn`, `runtime/Worker`, `io/` (FakeRing)
- Routing is in `config/Routes`. The admin socket is in `control/ControlServer`.

### Implementation checklist

- [x] M4.0a OpTag split (`io/OpTag.hpp`, `optag_test.cpp`).
- [x] M4.1.0 BodyStream (`include/coring5/http/BodyStream.hpp`, `http/BodyStream.cpp`, `body_stream_test.cpp`)
- [x] M4.1a Exchange state machine (EXCHANGE.md §4; `http` deps base/mem/config only; sessions/Worker untouched)
  - [x] `http/ReadyList.hpp`: preallocated ring of Handle, cap = pool cap; one entry per live Exchange
  - [x] `http/Exchange.{hpp,cpp}`: Phase, Side, StreamId, RequestMeta/ResponseMeta, uint16_t event bits, `status_for`, `content_forbidden`
  - [x] E1 ctor, E2 `attach_responder`, E2b `respond_synthetic`, E3 `publish_interim`, E4 `publish_final` (R1 gate, no-content => Finished)
  - [x] Stream wrappers (claim/push/finish/consume/wait_readable/abort) -> `harvest()` raises events AFTER state change
  - [x] E6 `cancel_request_body`; E7/E8/E9/E10 via idempotent `detach(who, why)` (R3, always raises an event)
  - [x] `http/ExchangePool.{hpp,cpp}`: `open` (full => invalid, ingress sheds 503), `get`, `has_ready`, `drain(budget, deliver)` reaps (E11)
  - [x] No timers in Exchange; expose `consumed(StreamId)`; sessions own deadlines and call `detach(self, Timeout)`
  - [x] `tests/coring5/unit/exchange_test.cpp`: E1..E11, R1..R5, early response, 502/503/504, post-head abort, stale handle skip
  - [x] `tests/coring5/unit/exchange_random_test.cpp`: seeded; SAFETY/CLEAN/LOSTWAKE; action labels = tools/exchange_model.py
  - [x] CMake: add sources to `coring5_module(http)`, tests to `coring5_unit_http`; `tools/check_layering.py` 0 violations; -Werror
  - [x] Exchange defaults. A responder shutdown before staging a final downstream head maps to 503, including when an interim send must complete first. An open response stream that fails after its head closes the HTTP/1 connection. One pending interim status is coalesced with the latest and superseded by a final head. HTTP/1 emits only 100 Continue.
  - [x] Forced detach is idempotent. Stale ingress delivery detaches the ingress and any attached local responder, then schedules another reap check. Reaping requires detached ingress and no attached responder.
  - [x] Exchange capacity equals the startup HTTP/1 connection pool capacity. Bounded worker stages hold fragmented heads and serialized output. Request head views are borrowed for synchronous routing and upstream request serialization. Response field and trailer bytes remain in bounded responder stages or handler storage through serialization or ingress detach.
- [x] M4.1b Content-Length body framing + unit tests (`proto/http1/BodyFraming.hpp`, `body_framing_test.cpp`)
- [x] M4.1c Chunked decoder state machine (ext, trailers, strict rejects); sans-IO, deps base+config ONLY (no http/mem)
  - [x] `proto/http1/ChunkedDecoder.{hpp,cpp}`: `ChunkedDecoder::feed(in, max_data) -> ChunkedStep{event,error,reason,consumed,data}`
        events NeedMore|NeedCredit|Data|Done|Error; one data run per step (zero-copy span of `in`); resumable at any byte; fixed state, 0 heap
  - [x] Strict: HEXDIG only, <=16 digits (no 0x/+/-/SP/BWS), CRLF only (bare LF/CR rejected), ext syntax validated + dropped (`max_ext_bytes`)
  - [x] Trailers: validated (token name, no obs-fold, no SP before ':', no CTL), forbidden framing/hop-by-hop names rejected,
        `max_headers`/`max_head_bytes` per block; contents discarded + counted (request trailers dropped, EXCHANGE.md 5.3)
  - [x] Errors: size/limit overflow -> `Errc::TooLarge`; all else + premature EOF (`on_eof`) -> `Errc::ProtocolViolation`; sticky Failed; `reason` enum for tests
  - [x] ServerSession caller contract `claim -> feed -> push` (Data, settles claim), `finish(false)` (Done), or `abort(Req, err)`. Chunked bodies use no declared length.
  - [x] CMake builds `ChunkedDecoder.cpp` in `proto_http1` and links `coring5_unit_chunked` against `coring5_http` and `coring5_proto_http1`. The `-Werror` build and layering check pass.
  - [x] `tests/coring5/unit/chunked_decoder_test.cpp`: happy path, split invariance (byte-by-byte + seeded random splits), pipelined tail,
        NeedCredit/max_data, hex overflow, ext accept/reject, trailers accept/reject/limits, EOF at every state, sticky error, BodyStream integration + pool leak check
  - Note: bare LF right after chunk-size digits -> `BadChunkSize`; `max_ext_bytes` counts the terminating `\r` (`;abc\r` = 5 bytes)
  - [x] Decided: BWS in ext rejected, `max_ext_bytes` = 1024, config key `limits.max_request_body_bytes` (0 = unlimited)
  - Request trailers are validated and counted, then discarded. Response trailer fields borrow a bounded responder stage until serialization.

- [x] M4.1d Smuggling corpus tests (CL+TE, bad chunk sizes, obs-fold)
  - [x] `tests/coring5/unit/smuggling_corpus_test.cpp` (target `coring5_unit_smuggling`): CL+TE, dup/conflicting CL, bad CL/TE syntax, obs-fold, bare LF, dup Host, bad chunk size/CRLF/trailers; `HeaderSyntaxRejected` asserts explicit codes (`BadHeaderName` for SP before ':', `BadHeader` for NUL in value)
  - [x] Parser: HTTP/1.0 + `Transfer-Encoding: chunked` -> `BadTransferEncoding`
  - [x] The existing smuggling and HTTP/1 parser tests pass.
- [x] M4.1e Fuzz target for body framing (`tests/coring5/fuzz/http1_body.cpp`, `fuzz_http1_body`; opt-in CORING5_FUZZ)
- [x] Response serializer (`proto/http1/ResponseWriter.{hpp,cpp}`; `response_writer_test.cpp`, target `coring5_unit_response_writer`)
- [x] Server session (keep-alive, pipelining policy, `Expect: 100-continue`)
  - Decided defaults: `max_requests = 1000`; `limits.max_request_body_bytes` (0 = unlimited); stage chunk = `max_head_bytes + buffer_size`;
    BWS in chunk-ext rejected; `max_ext_bytes = 1024`; early final response => close; only `100` interim forwarded
  - [x] S0 prerequisites
    - [x] The HTTP/1.1 fixtures in `KeepAliveRules` and `BodyFramingHeaders` include `Host`.
    - [x] `limits.max_request_body_bytes` and `max_requests` are parsed, stored in the snapshot, and compared by `Limits::operator==`. Existing config tests pass.
    - [x] Validate `queue_high_watermark >= buffer_size` and `max_head_bytes + buffer_size <= http1_stage_effective <= 8 MiB`.
    - [x] Workers with HTTP/1 capacity create the stage `ChunkPool` during `Worker::init()` and expose it through `IoContext` (S2).
    - [x] CMake and `tools/check_layering.py` define the sans-IO `proto/http1session` module and its dependencies. The layering check reports 0 violations.
  - [x] S1 sans-IO `ServerSession` builds with `-Werror` and its existing unit tests pass.
    - [x] Rx states, head staging, `on_data` consumes all input, RequestMeta, 503/400/414/431/413/417 + close
    - [x] Caller contract: prepare_recv (claim) -> on_data (push settles / release) -> finish / abort; Blocked parks tail in stage, resumes on ReqWritable
    - [x] Tx: static 100, head via ResponseWriter (+ small-body coalescing), CL/chunked payload from front(Res) + consume in on_sent, abort after head -> close
    - [x] `keep_alive_after` constexpr predicate + `connection_token`; HTTP/1.0 close-delimited => close
    - [x] Pipelining serial; no recv while Held; early final response => close + cancel_request_body
    - [x] Expect rules; [x] Deadlines + `on_drain`
    - [x] `tests/coring5/unit/server_session_test.cpp` (target `coring5_unit_server_session`; end state: pools full, live()==0)
  - [x] S2 wiring (ServerSession, Worker ready list, and FakeRing lifecycle tests)
    - [x] `runtime.http1_stage_bytes` (+ `http1_stage_effective`, restart-only, checked vs `max_head_bytes + buffer_size` on load/reload); `ExchangePool::set_limits`
    - [x] `ServerSession::close_reason()`, `refresh_limits()` (between requests only)
    - [x] `Ring::submit_nowait()`, `io/Cqe.hpp`, `io/RingSeam.hpp`, `io/FakeRing.hpp` (`CORING5_FAKE_RING`)
    - [x] `Http1Conn` on ServerSession, `ConnPool/ConnPools::on_exchange`
    - [x] Worker: `exchanges_`, `stage_`, `drain_exchanges()` before `reap_closed()`, nowait submit when `has_ready()`, shutdown needs `live()==0`
    - [x] Stale ingress delivery detaches once and lets the pool reap on the next pass; shared Worker/FakeRing check and deterministic two-pass regression
    - [x] FakeRing lifecycle test (close at every state); INVARIANTS checklist walk-through
          (`tests/coring5/unit/http1_conn_fake_test.cpp` + `http1_conn_harness.hpp`: 3,000 seeds × up to 12 steps,
          close trigger from every state, short sends, late/stale CQEs, timer/drain/EOF/error; end state
          live()==0, inflight==0, stale_events==0, pools full, no leaked fds)
- [x] Handlers: Respond / Redirect (`http/Handlers.{hpp,cpp}`; `tests/coring5/unit/handlers_test.cpp`, target `coring5_unit_handlers`; cold-path validation + apply() state machine, 32 tests)
- [x] Handlers: StaticFile (`http/StaticFile.cpp`, `handlers/StaticFileRoot.{hpp,cpp}`). Pinned-root lookup, per-open statx metadata, single byte ranges, weak ETag, Last-Modified, If-Modified-Since, HEAD, and credit-based reads. Includes path-escape tests.
- [x] Handlers: ReverseProxy (`http/Handlers.hpp`, `http/ReverseProxy.cpp`, `coring5_unit_reverse_proxy`)
  - Strips hop-by-hop fields in both directions, regenerates `X-Forwarded-*` from ingress metadata, and permits bounded retries only for idempotent requests before any upstream bytes have been written.
  - Streams through Exchange credit and cancellation. The upstream HTTP adapter owns dialing, framing, I/O buffers, and deadlines.
  - [x] Cache persistent, self-delimited HTTP/1.1 responses after the upload completes. The worker parks up to 64 sockets and four per backend epoch, with the current keep-alive deadline. Evict expired and old-epoch sockets. Check out the backend selected by load balancing and probe with nonblocking `MSG_PEEK`. One idempotent retry is allowed before any successful upstream write, including a close racing the probe.
  - [x] WebSocket upgrades switch both Exchange directions to unframed bytes after a matching, validated 101. The proxy preserves handshake fields and owns hop-by-hop negotiation. Other Upgrade protocols and CONNECT are outside the implemented switch.
  - [x] Validate and carry permitted response trailers for HTTP/1.1 clients that advertise both `TE: trailers` and `Connection: TE`. Record forwarded, dropped, and rejected trailers.
- [x] Router integration into ConfigSnapshot: `[[route_set]]` with nested `vhost` and `location` tables, bound by `listener.route`.
  Exact host, longest wildcard suffix, then default; exact path, then longest segment prefix. Control-thread validation and proxy ID resolution, allocation-free lookup, route-only reload and diff tests.
- [x] HTTP/1 route dispatch for `Respond` and `Redirect`, selected per request using the accepting listener ID and current snapshot. Configured misses return 404, and unconfigured listeners keep the 501 fallback.
  - [x] Serialize handler fields including `Location` with session-owned framing. Deterministic tests cover pipelining, HEAD, empty responses, reload during streaming, and teardown with no live exchanges, inflight operations, or stale events.
- [x] HTTP/1 dispatch for `StaticFile` and `ReverseProxy` through counted ring operations.
  - [x] Pin roots on the control thread. Open beneath the selected root, stat the opened fd, and read ranges against response credit. HEAD and 304 complete without a body read.
  - [x] Serve directory indexes with `index = "index.html"` by default. Configure SPA fallback with `try_files = ["$uri", "$uri/", "/index.html"]`. Ordered probes stay beneath the pinned root and use fresh metadata for the selected file. [Configuration syntax](CORING5_GUIDE.md#directory-indexes-and-spa-fallback)
  - [x] Prepare backend tables before worker apply. Dial within one connect budget, regenerate HTTP/1 framing and forwarding fields, and stream uploads and responses with independent peer I/O deadlines. An active exchange owns its upstream connection. The worker can park a reusable connection after the exchange.
  - [x] Deterministic completion-order, backpressure, timeout, reload and fd/pool cleanup tests in `http1_adapters_test.cpp`. Real-ring proxy-to-file delivery, validators, ranges and failed reload in `http1_handlers_test.cpp`.
- [x] M1: Worker uses the compile-time ring seam in production and FakeRing builds.
  Seeded connection lifecycle tests and deterministic worker tests cover graceful and expired drains,
  zero inflight at reap, zero live connections/listeners/exchanges, restored pools, closed fds and zero stale events.
- [x] M2: event-driven `ControlServer`. The control thread multiplexes 16 nonblocking admin clients, with bounded command staging, read/write deadlines, and partial response writes. Socket tests cover fragmentation, slow readers, shutdown, restart, and fd cleanup.
- [x] M2: access-log SPSC consumer/writer. A dedicated thread drains bounded batches from per-worker rings and flushes accepted records on shutdown after producers quiesce.
  - [x] HTTP/1 request records use fixed-size fields and a nonblocking per-worker push. Pipelined requests account separately. Full rings increment `coring_access_log_dropped_total`.
  - [x] Optional restart-only `[access_log]` sink. The daemon validates the settings, opens the sink before accepting requests, and reports sink errors in stats and at shutdown.
  - [x] Writer rotates at record boundaries using `rotate_bytes` and `rotate_files`. It retains numbered archives with `.1` newest and allows an oversized record to occupy a file by itself.
  - [x] Dedicated tests verify pipelined request records, sink reload rejection, final flush, whole-record automatic rotation, and retention.

### Bounded closeout verification

- [x] Static-file index and fallback passed an out-of-tree GCC 16.2.1 Debug build with warnings as errors, 87 focused unit tests in 0.06 s, and layering (104 files, zero violations). The tests covered lookup ordering, containment, reload, HEAD, validators, ranges and fd cleanup. No selected tests skipped. Real-ring integration, the remaining unit tests, fuzzing and benchmarks were outside this run.
- [x] Out-of-tree GCC 16.2.1 Debug build with `CORING5_WERROR=ON` and `CMAKE_COMPILE_WARNING_AS_ERROR=ON` passed. LTO was disabled for this build.
- [x] All 439 existing-suite unit cases passed, including the partial interim send and stale ingress regressions. Layering checked 104 files with zero violations.
- The closeout used unit tests only. Integration, fuzz and benchmark evidence below comes from earlier runs. Closeout build and test logs are under `/tmp/coring5-m0-m4.dpEkHv/`.

### Audit verification (2026-11-23)

- [x] Clean out-of-tree GCC 16.2.1 Debug, Release (LTO), ASan/UBSan and TSan builds with warnings as errors. Each passed 466 checks (438 unit, 28 real-ring). CTest skips were zero in each build.
- [x] Layering check covered 104 files with zero violations. The Exchange model passed.
- [x] Verified the CI toolchains in Ubuntu 24.04. GCC 14 passed 438 unit tests and one ring-labelled configuration test. Docker's default restrictions skipped the other 27 ring-labelled tests. Clang 19 built all four fuzz targets and passed 1,000 runs per target.

- [x] Verified SIGTERM with 12 active 8 MiB static responses. All bodies matched their expected hashes. The daemon exited successfully in 68 ms against a 3 s drain deadline.
- [x] Recorded first echo scaling run using 24 local client processes and a 1 KiB payload for eight seconds per configuration. Throughput was 186,952, 330,156, and 430,283 round trips/s with one, two, and four pinned workers.
- [x] Passed one million L4 round trips with two pinned workers, 16 local load processes, and three-byte payloads. The run took 74.148 s. Daemon fd lists matched before and after, with zero live connections, chunks in use, rejections, and stale events at quiescence.
- [x] Bounded slow-reader memory. With 16 nonreading clients and a 64 KiB high watermark, the daemon used 6,904 KiB RSS at idle and peaked at 8,960 KiB over 3 s. Relay chunks peaked at 283 and stale events stayed at zero.
- [x] Recorded iperf3 3.22 with four streams for eight seconds per run. Direct loopback measured 223.62 and 223.68 Gb/s. The two-worker relay measured 27.33 and 27.97 Gb/s. With four workers, 256 KiB buffers and a 2 MiB high watermark, a second comparison measured 32.70 and 33.41 Gb/s through the relay and 193.08 and 200.14 Gb/s directly. Physical-link acceptance is deferred because the setup has one host.
- [x] Verified the guide's four HTTP routes and control commands and a real-ring WebSocket exchange with a masked client frame. Closed the demo processes.
- [x] Fresh Clang libFuzzer runs with ASan and UBSan passed 31 s each for the HTTP head, body, config, and endpoint targets. The body harness checks captured trailer bytes across segmentation and credit changes. The one-hour figures below predate trailer capture.

Build, test, smoke, and benchmark artifacts are under `/tmp/coring5-audit.DbqQ55/`.

### Prior M4 acceptance evidence (2026-11-23)

- [x] Parser, framing, and session verification passed all 134 focused checks,
  including 8 smuggling corpus cases. `Smuggling.Http10ChunkedRejected`
  verifies `BadTransferEncoding`.
- [x] GCC 16.2.1 Release with LTO and `-Werror` passed all 430
  unit and 27 real-`io_uring` integration tests.
  `python3 tools/check_layering.py` checked 102 files with zero violations.
  CTest skips: 0.
- [x] The existing HTTP/1 head and body fuzz targets each completed 3,601 s
  with Clang 23.1.4, ASan, UBSan, and coverage instrumentation in the HTTP/1
  library. Both finished with zero sanitizer findings or failure artifacts.
- [x] First nginx 1.30.6 comparison completed. Coring achieved 23.5% higher
  median throughput over five runs per server.

These results were recorded before this audit. See the milestone table for current acceptance status.

#### Fuzz results

| Target | Elapsed (s) | Executions | Final corpus entries |
| --- | ---: | ---: | ---: |
| `fuzz_http1_head` | 3,601 | 39,537,910 | 268 |
| `fuzz_http1_body` | 3,601 | 244,390,070 | 344 |
| `fuzz_config` (smoke) | 31 | 671,241 | 2 |
| `fuzz_endpoint` (smoke) | 31 | 14,448,151 | 63 |

The head target checked segmentation against whole-buffer parsing. The body
target checked chunked decoding across input splits and credit limits, plus
Content-Length bounds. Head and body started with one valid seed each
(`GET` head and chunked `hello` body). The config and endpoint smoke runs
also finished with zero sanitizer findings or failure artifacts. Logs and
corpora are in `/tmp/coring5-m4.p0akLJ/`.

#### HTTP/1.1 keep-alive benchmark

Loopback `GET /` returned a 5-byte `hello` response from Coring's `Respond`
handler and nginx's `return 200` directive. Each server used one worker pinned
to CPU 0, with a 60-second keep-alive timeout and 1,000 requests per connection.
oha 1.16.0 used 64 connections and three client threads on CPUs 1–3. Each run
had a 30-second warmup and a 120-second measurement, with server order alternating
across five pairs. Host was a Ryzen 5 5600X running Linux 7.3.3-1-cachyos. The
HTTP/1 fuzzers ran concurrently on separate cores (CPUs 4–5).

| Run | Coring req/s | nginx req/s | Coring p50 / p95 / p99 (ms) | nginx p50 / p95 / p99 (ms) |
| --- | ---: | ---: | ---: | ---: |
| 1 | 198,113 | 158,173 | 0.296 / 0.474 / 0.774 | 0.375 / 0.619 / 0.862 |
| 2 | 194,856 | 158,689 | 0.299 / 0.487 / 0.832 | 0.374 / 0.617 / 0.903 |
| 3 | 204,475 | 164,552 | 0.293 / 0.437 / 0.587 | 0.372 / 0.489 / 0.683 |
| 4 | 203,134 | 164,507 | 0.295 / 0.461 / 0.521 | 0.375 / 0.473 / 0.671 |
| 5 | 211,511 | 167,184 | 0.293 / 0.355 / 0.490 | 0.369 / 0.453 / 0.662 |
| Median across runs | 203,134 | 164,507 | 0.295 / 0.461 / 0.587 | 0.374 / 0.489 / 0.683 |

All measured responses were HTTP 200 (121,452,983 Coring and 97,574,087 nginx),
with zero client errors. Coring recorded zero accept errors, connection
rejections, and stale events in all five runs. Raw results are in
`/tmp/coring5-m4.p0akLJ/bench/`.

### Key Decisions & Invariants

- C++23; work only in the `coring5/` tree (not legacy `src/` roots outside it).
- `-Werror` on; follow `.clang-tidy` / clang-format.
- Errors via `Result<T> = std::expected<T, Error>`; no exceptions/terminate on data path.
- Parsers/framers are sans-IO: bytes in, events out; strict, reject never normalize.
- No heap allocation on data path; fixed pools; bounded queues with watermarks.
- `HandlePool` handles `{index, gen32}`, gen 0 invalid; stale own-op events must stay 0.
- Wrap every submission in `core.counted(queued)`; no `on_cqe` in Closing.
- `FakeRing` mirrors `Ring` API; end state: live()==0, inflight==0, stale_events==0.
- Layering: deps point downward; `http`/`mem`/`config` must not depend on `io`.
- Every wait has a deadline (`DeadlineKind`).
