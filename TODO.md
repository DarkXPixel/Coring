# Coring5 milestones

The active backlog covers M5–M10. The M0–M4 closeout and the M5 engineering record remain available below. [Roadmap](docs/ROADMAP.md) · [Coring5 guide](CORING5_GUIDE.md)

## Milestone status

| Milestone | Status | Evidence |
| --- | --- | --- |
| M0 | Complete | Coring5 module tree, `-Werror`, layering check, sanitizer presets, and CI. Test discovery is enabled explicitly in CI and the Coring5 presets. CI fails on empty test selections. |
| M1 | Complete | Worker and connections share the compile-time ring seam with FakeRing. The 3,000 seeded connection schedules and 2,000 Exchange schedules cover pool recovery, zero stale events, and reaping after the final CQE. |
| M2 | Complete | Nonblocking bounded admin clients, graceful signal drain, access-log sink and rotation, and the NUMA-aware `tools/coring5_cpus.py`. The SIGTERM and echo scaling measurements below passed. |
| M3 | Implementation complete. Physical-link acceptance deferred. | L4 relay and policy, bounded slow readers, and one-million-connection churn verified. The tuned relay reached 33.41 Gb/s against a 193–200 Gb/s direct loopback baseline. |
| M4 | Complete | All four HTTP/1 handlers, idle upstream reuse, conditional files, response trailers, and the WebSocket switch are implemented. Acceptance evidence includes prior one-hour HTTP head and body fuzz runs, the smuggling corpus, the nginx comparison, and a later trailer-aware fuzz smoke run. |
| M5 | **Open.** Inbound HTTP/1 TLS and rotating tickets implemented. The bounded TLS policy scan passed and handshakes stay inline. [HTTP/1.1 upstream TLS](#m56-add-tls-to-http11-upstreams) is planned. | OpenSSL deployment qualification, the deployment stall budget, and upstream TLS implementation and acceptance remain open. |

- [x] Review the standalone guide against both CLIs, the config loader and route bindings, and runtime workflows. The earlier smoke test is recorded below. [Coring5 guide](CORING5_GUIDE.md)
- [x] Keep ADR 0010 Accepted, including the policy to reopen the static-file path and read fresh metadata from the fd that serves the response. [ADR 0010](docs/adr/0010-m4-exchange-layer-sessions-tls-static.md)

### Deferred work

- **M3 physical-link iperf3 acceptance** needs a representative network link. The single-host setup supplied a loopback baseline and relay measurements. Optional L4 `splice` remains deferred.
- **M4 one-hour fuzz refresh with the current harness** is outside the bounded closeout. The historical hour runs and the later trailer-aware smoke runs are recorded separately below.
- Legacy tree relocation and removal are outside this Coring5 closeout.

## M0–M5 technical audit

This audit describes the worktree based on `7cdab22`, including the local TLS diagnostics. Historical runs below retain their original build, workload and instrumentation scope. A confirmed defect identifies an enforcement mismatch or a source-level contract violation. A risk identifies a plausible failure or cost whose impact still needs measurement. A current measurement requires a dated run and artifacts. New backlog entries are proposed changes with future acceptance criteria.

| Area and evidence class | Finding | Disposition |
| --- | --- | --- |
| M0–M2, verified implementation | C++23 modules, Linux capability checks, one owner per ring, queue-time accounting, generation handles, provided-buffer leases and the production/FakeRing seam exist. Daemon, Unix-socket CLI, metric shards and SPSC access logging are implemented. | Retain these entry points and ownership boundaries. Reuse the real worker seam for M5.03. [Historical closeout](#m0m4-closeout) · [Ring API](include/coring5/io/Ring.hpp) |
| M3–M4, verified implementation and historical evidence | The L4 connection owns both fds and releases RX leases after copying to bounded chunks. HTTP/1 has strict framing, four handlers, BodyStreams, response trailers and an idle upstream cache. Recorded loopback throughput and million-connection churn have distinct scopes. | Preserve these behaviors. Measure copies, idle density and physical-link performance. Keep the physical NIC and current-harness long fuzz deferrals visible. [Closeout measurements](#audit-verification-2026-11-23) |
| M5, verified implementation | Downstream HTTP/1 TLS 1.3, SNI, ALPN, prepared certificate sets, bounded BIO storage, rotating tickets and counted TCP transport exist. The idle upstream cache owns raw fds and caps entries at 64 total and four per backend. | Reuse the sans-I/O engine and transport. Add verified upstream TLS and policy-compatible session ownership in M5.11–M5.12. [TLS transport](src/coring5/net/TlsTransport.cpp) · [Idle cache](include/coring5/net/IdleUpstreams.hpp) |
| Confirmed lifetime contract gap | Hard-stop grace can finish the worker with outstanding targets. Connection, stage, chunk and provided-buffer owners are destroyed before ring teardown. TLS wire storage is explicitly kept through ring teardown. Whether a particular run produces invalid memory access is unverified. | M5.03 is first. Trace every submitted pointer, fd and completion through destruction. [Worker shutdown and destructor](src/coring5/runtime/Worker.cpp) |
| Confirmed limit and publish defects | Two masks and validation impose 64 TLS slots. Config accepts header counts above the parser ceiling of 128. The 1,024 listener slots are acquired on worker apply after snapshot replacement. Listener removal can retain slots through cancellation. | M5.04, M5.09 and M5.06. Include added plus retiring resources during prepare. [Loader](src/coring5/config/Loader.cpp) · [Parser](src/coring5/proto/http1/Parser.cpp) · [TLS pool](include/coring5/net/TlsTransport.hpp) |
| Memory and lookup risks | HTTP/1 embeds responder alternatives in idle connection slots and sizes the stage pool for five chunks per HTTP/1 slot. A virtual reservation and physical residency have different costs. Backend lists, certificate sets, SNI entries and retained catalogues have small fixed caps. Some request/handshake lookups are linear. | Inventory representational, protocol and policy bounds separately. Profile lookup cardinality, copies, faults, fragmentation and peak residency before choosing indexes or optional registered buffers. [Responders](include/coring5/proto/http1conn/Responders.hpp) · [Certificate limits](src/coring5/config/CertificateLoader.cpp) |
| Scheduling and overload risks | CQ reap, timer catch-up, TLS ready draining, TLS retirement scans and deferred frees lack an independent work limit. The worker mailbox takes a mutex and can grow the destination vector. HTTP/1 and TLS close on temporary buffer exhaustion where L4 already retries on tick. | M5.07/M5.08 measure per-call cost and bound continuations. Keep expensive control preparation off the worker. Count buffer and SQ pressure separately. [Worker loop](src/coring5/runtime/Worker.cpp) · [Mailbox](src/coring5/runtime/Mailbox.cpp) · [Allocator](src/coring5/tls/OpenSslAllocator.cpp) |
| Reload and translation risks | The manager waits for ACK under its mutex. After timeout, last release can occur on a worker. The admin reload callback occupies dispatch. Exchange dispatch targets HTTP/1 ingress, some metadata borrows connection staging, and its side reference has a 32-bit stream field. | M5.14 owns safe retirement for TLS. M6 generalizes publication and status. M7.01 separates stream ownership and wire IDs before multiplexing. [Config manager](src/coring5/runtime/ConfigManager.cpp) · [Exchange](include/coring5/http/Exchange.hpp) |
| TLS backend, historical evidence and open research | A reference experiment attributed 92 blocks / 11,440 B to default-provider stores and found that a 10 MiB worker mapping could remain. Selected scratch builds later reclaimed worker arenas across repeated generations. Shared-object accesses were observed across workers. Actual waits, outside-hook allocations and supported deployment behavior remain open. | Preserve positive and negative runs with their build IDs. Test generation vs backend lifetime and thread-affine cleanup. [Reference attribution](#m51-shared-lock-and-worker-arena-follow-up-2026-11-28) · [Ownership experiments](#m51-openssl-context-ownership-during-reload-and-retirement-2026-11-28) |

**Current layout measurement, 2026-11-29.** A C++23 `sizeof` probe against this worktree on x86-64 with GCC 16.2.1 (`-std=c++23 -Iinclude`) measured `Http1Conn` at 9,744 bytes, `ProxyResponder` at 9,000, `FileResponder` at 4,984 and the HTTP/1 `ServerSession` at 400. Every idle HTTP/1 slot contains the responder variant. Its largest alternative includes arrays for 128 response fields and 128 trailer fields. For comparison on the same ABI, `L4Conn` measured 432 bytes, `Exchange` 280 and `TlsTransport` 272. These are object sizes. M5.05 still needs process-level idle and active density measurements. [Connection layout](include/coring5/proto/http1conn/Http1Conn.hpp) · [Responder layout](include/coring5/proto/http1conn/Responders.hpp)

<details>
<summary>Reproduce the object-size measurement</summary>

Run from the repository root with the recorded compiler and source tree. The source diff relative to `7cdab22`, including tests and CMake, had SHA-256 `f232f402470d9e13aebd501ec5a9fe7ab1668cc276b48940ab7027beefcd9cdd`.

```sh
probe_dir=$(mktemp -d)
c++ -std=c++23 -Iinclude -x c++ - -o "$probe_dir/layout" <<'CPP'
#include "coring5/proto/http1conn/Http1Conn.hpp"
#include "coring5/proto/l4/L4Conn.hpp"
#include <cstdio>

int main() {
    using namespace Coring5;
    std::printf("Http1Conn %zu, ProxyResponder %zu, FileResponder %zu, "
                "Http1::ServerSession %zu, L4Conn %zu, Exchange %zu, TlsTransport %zu\n",
                sizeof(Http1Conn), sizeof(ProxyResponder), sizeof(FileResponder),
                sizeof(Http1::ServerSession), sizeof(L4Conn), sizeof(Exchange), sizeof(TlsTransport));
}
CPP
"$probe_dir/layout"
```

Observed stdout on the recorded build follows.

```text
Http1Conn 9744, ProxyResponder 9000, FileResponder 4984, Http1::ServerSession 400, L4Conn 432, Exchange 280, TlsTransport 272
```

</details>

**Source-derived capacity costs.** A worker configured for 10,000 HTTP/1 slots with a 32 KiB effective stage size requests 50,000 stage chunks, or 1,638,400,000 bytes of virtual payload backing before metadata. Actual RSS depends on pages touched. At the default 16 KiB receive size the current TLS pool explicitly prefaults 96 KiB per configured slot plus 16 KiB of worker scratch. The OpenSSL arena and session metadata add separate charges. Raising the current mask width alone would leave these costs, the retirement scan and the shutdown lifetime defect in place. [Worker sizing](src/coring5/runtime/Worker.cpp) · [Chunk backing](src/coring5/mem/ChunkPool.cpp) · [TLS pool initialization](src/coring5/net/TlsTransport.cpp)

The control TLS arena currently reserves 16 MiB. The worker arena formula is 2 MiB plus 256 KiB per configured TLS session when TLS slots are enabled. Certificate preparation admits up to four catalogues, 32 certificate sets and 16 SNI entries per set. The configuration loader limits each upstream to 64 backends. Record workload and high-water use for each cap in M5.09. In the TLS allocator, an allocation can drain the entire deferred-free list and search the free list. Measure both visit counts and per-call time under fragmentation in M5.07/M5.10. [TLS arena and catalogue](src/coring5/runtime/TlsConfig.cpp) · [Certificate loader](src/coring5/config/CertificateLoader.cpp) · [Upstream limits](src/coring5/config/Loader.cpp) · [Allocator](src/coring5/tls/OpenSslAllocator.cpp)

The TLS transport holds a `shared_ptr` to an immutable certificate set. Its content can be shared safely while reference-count updates and final release still have a thread and a cost. M5.14/M5.10 must trace those operations, keep serving pins worker-local where shared updates would violate isolation, and budget the handoff to control. [Session owner](include/coring5/net/TlsTransport.hpp)

The upstream dialer creates a nonblocking socket for each new dial. Plaintext idle-cache lookup scans a fixed array and peeks the fd with `MSG_DONTWAIT`. Count system-call cost and fd pressure in the upstream profile. M5.12 needs the TLS session, verified policy and any pending bytes to establish that a cached connection can be reused. [Dialer](src/coring5/net/UpstreamDialer.cpp) · [Cache lookup](src/coring5/net/IdleUpstreams.cpp)

## Active development backlog

Each unchecked entry has a single acceptance owner. Dependencies below are closure gates. Independent research, profiling and design may overlap. M5.03 is the first runtime implementation task. A skipped mandatory check remains a qualification blocker. Evidence classes and artifact requirements are defined in [Testing](docs/TESTING.md#qualification-evidence) and [Performance](docs/PERFORMANCE.md).

### M5-A — Runtime safety and correctness

- [x] **M5.03 — Protect outstanding I/O during forced shutdown.** <a id="m5-03"></a>
  - **Depends on** No prior task.
  - **Blocker or constraint** First implementation change. Outstanding targets can outlive the hard-stop grace.
  - **Evidence** FakeRing, Real ring, Shutdown, Fault, Sanitizers.
  - **Definition of Done** For every ring operation demonstrate the ownership and terminal-event rules in the I/O table. Force cancel races and failures, SQ saturation, CQ backlog, late and multiple completions, fd reuse, active relay and TLS shutdown. Prove zero outstanding owned operations at quiescence, one release per resource and safe destructor order on both rings. Include ASan and UBSan.
  - **Status, 2026-12-01** Complete. Final independent technical acceptance found no new correctness defects. The archived real-ring runs on the [approved physical CachyOS host](docs/OPERATIONS.md#approved-deployment-profile) and the historical Debian Linux 6.1.176 KVM runs satisfy the deployment and minimum-kernel portions of the [testing requirements](docs/TESTING.md#qualification-evidence) and [ownership risk gate](docs/ROADMAP.md#5-risks). M5 remains open. [M5.13](#m5-13) retains integrated deployment qualification of both TLS hops. M5.04 was the next implementation task at that closeout.
  - **Ownership evidence** The [I/O matrix](docs/INVARIANTS.md#io-ownership-and-quiescence) and [shutdown policy](docs/OPERATIONS.md#shutdown-escalation) define ordinary quiescence and emergency process exit. The source and results below retain the original candidate history and the targeted remediation evidence.

<details>
<summary>M5.03 implementation and local verification evidence</summary>

Base revision `cd7f7220aab5f8a5123ec0097e3bf7ab70a57c98`. The tested source patch digest is SHA-256 `2ee39e08b6b0a005e2113b9595d63159b5f52d7fee164b934bce9df9d89ddbc0` from `git diff --binary -- include src tests`. Local x86-64 Linux `7.3.3-1-cachyos`, GCC `16.2.1`, CMake `4.4.5`, liburing `2.15`, OpenSSL `4.1.0`. The environment supports real single-issuer rings and deferred task work. The local real-ring suite exercised provided buffers and SEND_ZC with zero skips.

| Run | Passed | Failed | Skipped | Exit |
| --- | ---: | ---: | ---: | ---: |
| Original revision with test-only FakeRing hard-stop probe | 0 | 1, expected | 0 | 8 |
| Debug with warnings as errors, M5.03 focused | 11 | 0 | 0 | 0 |
| Debug unit | 472 | 0 | 0 | 0 |
| Debug real ring | 35 | 0 | 0 | 0 |
| ASan and UBSan, M5.03 focused | 11 | 0 | 0 | 0 |
| ASan and UBSan, unit | 472 | 0 | 0 | 0 |
| ASan and UBSan, real ring | 35 | 0 | 0 | 0 |
| TSan, startup rollback | 1 | 0 | 0 | 0 |
| Layering, 117 files | 117 | 0 | 0 | 0 |
| Git diff whitespace | 1 | 0 | 0 | 0 |

Focused results are included in the unit and real-ring totals. The initial implementation build failed because a FakeRing call omitted the connect tag. The corrected build passed. Debug and combined sanitizer builds used `CORING5_WERROR=ON` and `CMAKE_COMPILE_WARNING_AS_ERROR=ON`. ASan and UBSan were linked and used halt-on-error UBSan settings. No sanitizer diagnostics were reported by the selected runs.

| Executable or loaded library | ELF build ID |
| --- | --- |
| Debug coringd | `dc876ad77752f3fcda49c98a6d9dc22fcdb7672f` |
| ASan and UBSan coringd | `ac0885a92f55ed98977300486b0a9044b84fc465` |
| liburing | `a19c63542e24807c4d3223ac2c81899ee9ac4c9d` |
| libssl | `54cec09d68e60c16f4977527b25b3b7fdcf1d301` |
| libcrypto | `af70e52e88e4415d16a13eabeb62593d4fcc3ce7` |

Original regression replay used a scratch `git archive` of the base revision. In the original `WorkerRingTest` fixture, post `Shutdown{Millis{0}}` with its HTTP/1 send outstanding. Deliver the mailbox CQE and run one iteration. Withhold the send CQE, set `ctx_->now = drain_deadline_ + Millis{5001}` and call `check_shutdown_progress()` through the fixture. The connection fd is still open and `conns_live == 1`. The assertion `EXPECT_FALSE(worker->done_)` fails with actual `true`. This run demonstrates the missing lifetime guarantee without submitting unsafe real I/O. The earliest real forced-shutdown observation comes from the source patch above. The original revision has no safe paired forced-shutdown performance sample.

Commands from the repository root, with output captured using the [guide's run_log wrapper](CORING5_GUIDE.md#build-and-test-under-tmp):

```bash
out=$(mktemp -d /tmp/coring5-m503.XXXXXX)
export UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
for mode in debug asan; do
  cmake --preset "coring5-$mode" -B "$out/$mode" -DCMAKE_COMPILE_WARNING_AS_ERROR=ON
  cmake --build "$out/$mode" --parallel 4
  ctest --test-dir "$out/$mode" -R '^M503' --no-tests=error --output-on-failure --timeout 30 --parallel 4
  ctest --test-dir "$out/$mode" -L '^unit$' --no-tests=error --output-on-failure --timeout 30 --parallel 4
  ctest --test-dir "$out/$mode" -L '^uring$' --no-tests=error --output-on-failure --timeout 30 --parallel 4
done
cmake --preset coring5-tsan -B "$out/tsan" -DCMAKE_COMPILE_WARNING_AS_ERROR=ON
cmake --build "$out/tsan" --parallel 4 --target coring5_it_echo
ctest --test-dir "$out/tsan" -R '^M503Startup' --no-tests=error --output-on-failure --timeout 30 --parallel 4
python3 tools/check_layering.py
git diff --check
```

The run logs and CTest XML were captured under `/tmp/coring5-m503.7nHEW9/`. The current host did not provide a runnable Linux 6.1.x test environment. The deployment profile remains open. Kernel allocation failures resulting in lost CQEs and the defensive linked-pair NOP path have source-level ownership guards. The local tests exercise delayed CQEs and CQ backlog without inducing kernel memory failure. No throughput or latency comparison was made.

</details>

<details>
<summary>M5.03 independent review remediation and verification evidence</summary>

Reviewed base `cd7f7220aab5f8a5123ec0097e3bf7ab70a57c98`. The initial working-tree source/test patch reproduced the review SHA-256 `2ee39e08b6b0a005e2113b9595d63159b5f52d7fee164b934bce9df9d89ddbc0`. The remediated source/test SHA-256 is `0ccde4fdb3ce6cc8c54618a1bb4aec7815812aed18e2e6dd9decd91e9837c75c`, including both new headers using the command below. Both independent directories under `/tmp/coring-independent.*` and `/tmp/coring-independent-debug.*` were absent. No unrelated worktree changes were overwritten.

| Run | Passed | Failed | Skipped | Exit |
| --- | ---: | ---: | ---: | ---: |
| Targeted M5.03, WorkerRing, TLS, AdapterIo and HTTP/1 lifecycle | 63 | 0 | 0 | 0 |
| Development host Debug, Werror | 522 | 0 | 0 | 0 |
| Development host Release, Werror | 522 | 0 | 0 | 0 |
| Development host ASan+UBSan, Werror | 522 | 0 | 0 | 0 |
| Debian 6.1.176 KVM Release, real ring | 38 | 0 | 0 | 0 |
| Debian 6.1.176 KVM ASan+UBSan, real ring | 38 | 0 | 0 | 0 |
| Capacity regression with post-batch reclaim removed | 0 | 1 expected | 0 | 8 |
| Layering and whitespace checks | 2 | 0 | 0 | 0 |

Each complete host run includes 484 unit and 38 real-ring cases. The host ran x86-64 Linux `7.3.6-3-cachyos`, GCC `16.2.1 20261122`, CMake `4.5.1`, glibc `2.44`, liburing `2.15` and OpenSSL `4.1.0`. The previous VM artifacts were absent. The replacement scratch guest booted the Debian `linux-image-6.1.0-50-amd64-unsigned_6.1.176-1_amd64.deb` kernel from the Debian archive, SHA-256 `439422e41d2dbb840b60b81e3bf5e5955bfa56b7a8c268aec83c9ff882d421e6`. QEMU `7.2.22` ran with KVM, host CPU, four vCPUs and 4 GiB RAM. A BusyBox initramfs used the exact tested Release and ASan+UBSan host binaries and their host shared libraries. The guest and host ran the same 38 CTest `uring` filters with a 30-second limit per test. The host kernel and host packages were unchanged.
Final `coringd` ELF build IDs are `95eb2e50ab37e9c15dfbe882f4bc36269b0ad30e` (Debug), `d5d862b91c23237130752c8c1041aecd55877d47` (Release), and `0b5d549e451fb9df248cc63f0f0512f2b5e7fb7d` (ASan+UBSan).

- **Capacity regression.** `M503Listener.FullPoolReplacesListenerWithNoOutstandingOperations` reconstructs the review scenario with 1,024 occupied slots, one unarmed removal and one addition. On the scratch mutation, removing only `reap_listeners()` immediately before the additions made `ack->failures()` equal 1 and left the replacement handle invalid. The fixed test verifies slot-index reuse with an advanced generation and closes the accepted fd from a stale generation without releasing the replacement socket.
- **Ownership negative controls.** `IndependentOracleDetectsMissingOwnershipPin` deliberately clears the tick pin in an isolated process. The worker's predicate reaches done while the fake's independent ledger identifies the outstanding tick. The wrong-BID, duplicate-return and extra SEND_ZC notification probes detect their corresponding invalid transitions. No negative control relies on an unrelated crash or timeout.
- **Recovery.** A withheld CQE reaches the real five-second monotonic deadline and exits 70. The simulated blocked recovery iteration and full blocking stderr take SIGKILL from an armed kernel timer. Fatal enter, dispatch exception, lost-completion and persistent unregister probes check the expected predicate and exit status. The unregister probe observes EIO in the diagnostic. The real daemon SIGTERM and admin cases exit 0 with inherited full stderr.
- **Terminal and destruction evidence.** The FakeRing worker seam verifies submitted identities, owner pins, descriptor lifetime and unregister → ring → slab order. It scripts an enter that consumes the connect SQE and leaves the linked timeout in the SQ. The real worker tests exercise normal linked dialing, late cancellation, active TLS/HTTP/1/relay shutdown and fd closure. The raw TCP fixture observes data and terminal events independently, including a positive SEND_ZC result followed by a notification and a reserved-field prep rejection with a terminal result without notification. An invalid fd and an unsupported ZC flag both returned a result with `F_MORE` on the development kernel during fixture development. The final fixture uses the reserved-field rejection described by the [Linux 6.1 prep implementation](https://github.com/torvalds/linux/blob/v6.1/io_uring/net.c#L871-L889) and the [SEND_ZC completion contract](https://man7.org/linux/man-pages/man3/io_uring_prep_send_zc.3.html). The raw TCP case handles short sends and deliberately stages fragmented reception. No real positive short send was forced.
- **Coverage limits.** Kernel CQE-loss injection, permanent real buffer-unregister failure, defensive NOP creation and a real short enter inside a linked pair were not induced. The controlled state-machine tests and the ring contracts are the available ownership evidence for these cases. Raw SEND_ZC and multishot provided receive have no production worker caller. M5.04 retains transactional publication. Independent acceptance and the deployment profile remain open. M5.03 has no benchmark dependency.
- **Verification iterations.** The initial local test builds exposed fixture API and warning errors. A destructor observer initially accessed the reset owning pointer and crashed in targeted Debug and the first complete Debug/Release runs. It now captures the still-live buffer object directly. The failing iterations and the expected capacity mutation are separate from the final passing results.

The remediation changed the following paths relative to the reviewed diff.

- `TODO.md`, `docs/ARCHITECTURE.md`, `docs/INVARIANTS.md`, `docs/OPERATIONS.md`, `docs/TESTING.md`
- `include/coring5/io/BufferRing.hpp`, `CancelQueue.hpp`, `ConnCore.hpp`, `ConnPool.hpp`, `FailStop.hpp`, `FakeRing.hpp`, `IoContext.hpp`, `Ring.hpp`, and `include/coring5/runtime/Worker.hpp`
- `src/coring5/apps/coringd/main.cpp`, `src/coring5/io/BufferRing.cpp`, `ConnCore.cpp`, `Ring.cpp`, `src/coring5/runtime/Daemon.cpp`, `Worker.cpp`, `WorkerGroup.cpp`
- `tests/coring5/CMakeLists.txt`, `tests/coring5/integration/echo_test.cpp`, `tests/coring5/unit/http1_conn_harness.hpp`, `tests/coring5/unit/worker_fake_test.cpp`

Exact host command forms, with stdout and stderr captured per command using the guide's wrapper. The scratch directory is `/tmp/coring5-remediation.AFF0zS`. It contains the archive patch, JUnit reports, guest run lists and serial logs.

```bash
out=/tmp/coring5-remediation.AFF0zS
export UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
for mode in debug release asan; do
  cmake --preset "coring5-$mode" -B "$out/$mode" -DCMAKE_COMPILE_WARNING_AS_ERROR=ON
  cmake --build "$out/$mode" --parallel 3
  ctest --test-dir "$out/$mode" --no-tests=error --output-on-failure --timeout 30 --parallel 4 --output-junit "$out/$mode.xml"
done
ctest --test-dir "$out/debug" -R '^(M503|WorkerRingTest|WorkerTlsRingTest|AdapterIo|Http1ConnFake)' --no-tests=error --output-on-failure --timeout 30 --parallel 4 --output-junit "$out/focused-final.xml"
ctest --test-dir "$out/mutation" -R '^M503Listener.FullPoolReplacesListenerWithNoOutstandingOperations$' --no-tests=error --output-on-failure --timeout 30
python3 tools/check_layering.py
git diff --check

{
  git diff --binary -- include src tests
  for header in include/coring5/io/CancelQueue.hpp include/coring5/io/FailStop.hpp; do
    git diff --no-index --binary /dev/null "$header" || test "$?" -eq 1
  done
} | sha256sum
```

Guest command forms. The initramfs maps the CTest commands to guest paths, runs each invocation with BusyBox `timeout -s KILL 30` and records each exit status and skip. The launcher container derives from `debian:bookworm-slim` with `qemu-system-x86` installed in the container only.

```bash
for mode in release asan; do
  ctest --test-dir "$out/$mode" -L '^uring$' --show-only=json-v1 >"$out/guest-$mode.json"
  timeout 240s docker run --rm --device /dev/kvm -v "$out/vm:/work:ro" coring-m503-qemu:bookworm \
    qemu-system-x86_64 -enable-kvm -cpu host -smp 4 -m 4096 -display none -serial stdio -no-reboot \
    -kernel /work/vmlinuz -initrd "/work/guest-$mode.cpio.gz" -append 'console=ttyS0 quiet panic=-1'
done
```

</details>

<details>
<summary>M5.03 final targeted remediation and durable verification</summary>

Base HEAD `cd7f7220aab5f8a5123ec0097e3bf7ab70a57c98`. Prior reviewed source diff SHA-256 `0ccde4fdb3ce6cc8c54618a1bb4aec7815812aed18e2e6dd9decd91e9837c75c`. Final source/test diff SHA-256 `78936dcb3f7ccfc0d26fcb79ef55bb7a463e586a7c7da8c1f93b2c6b824ed12a`, including the two untracked headers in the same order as the earlier record.

The durable directory is `/home/dark/.local/state/coring5/m503-final-20261130.eyCwtR`. It contains the source patch, compressed JUnit XML, case-level KVM results, tool and ELF identities, exact commands and launch scripts, and the negative control. `SHA256SUMS` SHA-256 is `5b96fe35e915dd69ecf2e4b037fa14942ec6d867ffc9b3561bdfafebec134c92`. `summary.json` SHA-256 is `554541654cc889a8cdc211f6fff8f3a8c37945352f56b9a1c525ff499cdd4e87`. The previous ephemeral logs were unavailable. The directory contains no VM images, build trees or binaries.

| Verification | Passed | Failed | Skipped | Exit |
| --- | ---: | ---: | ---: | ---: |
| Focused Debug/Werror | 59 | 0 | 0 | 0 |
| Complete Debug/Werror | 533 | 0 | 0 | 0 |
| Complete Release/Werror | 533 | 0 | 0 | 0 |
| Complete ASan+UBSan/Werror | 533 | 0 | 0 | 0 |
| Debian Linux 6.1.176 KVM Release, CTest uring selection | 45 | 0 | 0 | 0 |
| Debian Linux 6.1.176 KVM ASan+UBSan, CTest uring selection | 45 | 0 | 0 | 0 |
| Orphan timeout negative control | 0 | 1 expected | 0 | 1 |
| Timer API limit and injected failure probe, UBSan | 3 child outcomes | 0 | 0 | 0 |
| Layering and whitespace | 2 | 0 | 0 | 0 |

Each complete host run covers 488 unit cases and 45 in the CTest uring selection. Two cases in the uring selection exercise deadline arithmetic and the POSIX timer and run without a ring. The other 43 use real io_uring. The host ran Linux `7.3.6-3-cachyos` x86-64, GCC `16.2.1 20261122`, CMake `4.5.1`, glibc `2.44`, liburing `2.15` and OpenSSL `4.1.0`. The guest reused the QEMU 7.2.22 KVM procedure with the Debian `6.1.176-1` kernel package and matching host binaries and shared libraries. The kernel package digest is `439422e41d2dbb840b60b81e3bf5e5955bfa56b7a8c268aec83c9ff882d421e6`. Final host and guest sanitizer runs had no ASan or UBSan diagnostics. The initial focused run had two incorrect fake cancellation assertions, recorded separately in `focused-first.xml.gz`. The final fixtures assert ownership through all cancel and target CQEs.

- **Dial deadline.** The raw linked API remains available. Serving dials use absolute kernel timeouts for attempt slices and an independent TimerWheel node for the full connect budget. Unexpected timeout setup errors take the bounded cancellation path. The loop samples monotonic time before CQ dispatch and rejects successes observed at or after their slice. The wheel rounds expiry up to a tick and initiates cancellation while the worker progresses. Both linked requests and any cancels retain their pins through terminal CQEs. FakeRing generates orphan EINVAL independently of the ownership oracle. The real-ring regression observes both the intact pair and a controlled split by submitting a valid prefix. The mutation discards the orphan error and records erroneous connect success. The test detects that behavior with exit 1. No random kernel allocation failure was induced.
- **Startup.** The daemon and standalone group arm the existing monotonic watchdog before startup can block. A shared startup status wakes the barrier owner on any initialization failure. Successful workers drain before rollback joins. The blocked-initializer child also blocks stderr, verifies rollback of another worker via an fd marker and terminates by SIGKILL. Separate children verify ordinary init failure, injected launch failure and watchdog deletion after successful startup. Expiry is the fatal signal boundary even if deletion subsequently races with signal delivery.
- **Arithmetic and observers.** Public drain arguments clamp to the valid TOML range before grace addition. The time point conversion saturates at the clock maximum. Nonpositive watchdog arms use 1 ms. The UBSan syscall wrapper probe verifies the maximum converted value and injected create and arm failure exits. Fixture teardown detaches observers before cleanup, including after the injected exception.
- **Cost and scope.** The dialer adds one intrusive timer, an absolute slice timestamp and timeout result checks. On this host, `sizeof(L4Conn)` and `sizeof(Http1Conn)` each rose by 40 bytes. Timer scheduling and cancellation occur per attempted dial without new serving-path allocation or synchronization. The startup condition variable is a cold-path mechanism. Deployment profiling and subsequent milestones remain outside this task.

Files changed by this follow-up are `TODO.md`, `docs/{INVARIANTS,OPERATIONS,TESTING}.md`, `include/coring5/io/{FailStop,FakeRing,Ring}.hpp`, `include/coring5/net/UpstreamDialer.hpp`, `include/coring5/proto/http1conn/Responders.hpp`, `include/coring5/runtime/WorkerGroup.hpp`, `src/coring5/io/Ring.cpp`, `src/coring5/net/UpstreamDialer.cpp`, `src/coring5/proto/http1conn/{Http1Conn,ProxyResponder}.cpp`, `src/coring5/proto/l4/L4Conn.cpp`, `src/coring5/runtime/{Daemon,Worker,WorkerGroup}.cpp`, `tests/coring5/integration/echo_test.cpp` and `tests/coring5/unit/worker_fake_test.cpp`.

</details>

<details>
<summary>M5.03 HTTP/1 deadline regression fixes and durable verification</summary>

Base HEAD `cd7f7220aab5f8a5123ec0097e3bf7ab70a57c98`. Reviewed source/test diff SHA-256 `78936dcb3f7ccfc0d26fcb79ef55bb7a463e586a7c7da8c1f93b2c6b824ed12a`. New source/test diff SHA-256 `bbbec28ded2d4c0bf4d43d6931fd41ba33570c1befc4444d00d57b7bedf5e84c`, using `git diff --binary -- include src tests` followed by the two untracked headers in the recorded order.

Evidence directory `/home/dark/.local/state/coring5/m503-http-deadline-20261130.Ye5Tq3` contains exact commands, compressed JUnit XML, guest case results and exit status, the source diff and both negative-control reproducers. SHA-256 for `summary.json` is `4aca5c227f14a2ebc6e6ffee3662ae252b2852a970a52f79f4eaf2511b0f81f7` and SHA-256 for `SHA256SUMS` is `9e305bf7cb6dcf8fa8ffa5b0fe50644ae7d93a941ebf360ca2fc46201c75ea04`. Previous durable evidence is preserved.

| Verification | Passed | Failed | Skipped | Exit |
| --- | ---: | ---: | ---: | ---: |
| Focused proxy, dial, timer, L4 and ownership checks, Debug/Werror | 69 | 0 | 0 | 0 |
| Full Debug/Werror | 545 | 0 | 0 | 0 |
| Full Release/Werror | 545 | 0 | 0 | 0 |
| Full ASan+UBSan/Werror | 545 | 0 | 0 | 0 |
| Debian Linux 6.1.176 KVM Release, CTest uring selection | 45 | 0 | 0 | 0 |
| Debian Linux 6.1.176 KVM ASan+UBSan, CTest uring selection | 45 | 0 | 0 | 0 |
| Retained pre-fix review binary, HTTP/1 probes | 1 | 2 expected | 0 | 1 |

Each full host suite includes 500 unit cases and 45 cases in the uring selection. Forty-three of those use real io_uring. Two cover watchdog and deadline arithmetic. The host ran x86-64 Linux `7.3.6-3-cachyos`, GCC `16.2.1 20261122`, CMake `4.5.1`, glibc `2.44`, liburing `2.15` and OpenSSL `4.1.0`. The KVM runs reused the established QEMU 7.2.22 procedure and Debian kernel package SHA-256 `439422e41d2dbb840b60b81e3bf5e5955bfa56b7a8c268aec83c9ff882d421e6`. The guest used the tested host binaries and libraries. ASan+UBSan runs emitted no sanitizer diagnostics. Layering checked 119 files without violations and `git diff --check` passed.

The HTTP/1 request stores one absolute deadline and passes it unchanged through retries. The dialer retains the earlier applicable attempt boundary and discards late connect completions using the worker's monotonic sample. The first application I/O on a newly dialed peer checks the same deadline. A TimerWheel wake can lag the logical deadline by scheduling and worker progress.

The wheel-driven HTTP/1 timeout publishes the E7 response once for eligible ingress. A dedicated counted, tag-targeted cancel and the original CQE pins govern peer reclamation. The responder drains the session after the response so peer cleanup cannot be bypassed by pipelining. Under SQ pressure it retries the pending output within the normal write deadline and gives the response priority over retrying the peer cancel. The tests cover exact deadline edges, multiple attempt slices, target and cancel orderings, failed cancel, late successful CONNECT, SQ saturation, a complete 504 before peer cleanup and ingress disconnect. These orderings are deterministic FakeRing tests. The full TLS suites ran without a dedicated forced TLS 504 SQ-saturation case.

The dialer adds a pending-Connect flag. HTTP/1 adds timeout/cancel and first-send state plus branches and timer retries on the timeout path. On this host `sizeof(L4Conn)` rose from 512 to 520 bytes and `sizeof(Http1Conn)` from 9824 to 9840. No new serving-path allocation or cross-worker synchronization was added.

Follow-up paths are `TODO.md`, `include/coring5/io/{FakeRing,OpTag,Ring}.hpp`, `include/coring5/net/UpstreamDialer.hpp`, `include/coring5/proto/http1conn/Responders.hpp`, `src/coring5/io/ConnCore.cpp`, `src/coring5/net/UpstreamDialer.cpp`, `src/coring5/proto/http1conn/{Http1Conn,ProxyResponder}.cpp` and `tests/coring5/unit/http1_adapters_test.cpp`. M5.03 remains open pending targeted acceptance.

</details>

<details>
<summary>M5.03 unified HTTP/1 dial outcome and verification, 2026-12-01</summary>

Base HEAD `cd7f7220aab5f8a5123ec0097e3bf7ab70a57c98`. Previous candidate source/test SHA-256 `bbbec28ded2d4c0bf4d43d6931fd41ba33570c1befc4444d00d57b7bedf5e84c`. New candidate source/test SHA-256 `39f7705857bd46f0e7b2b247302e89d0aa28afed2411ff5decbd7b6541f1afa1` uses the same source scope and untracked header order.

The dialer retires a target CQE before checking the unchanged absolute deadline. An unresolved dial expires at `now >= deadline` before an orphan linked-timeout result can establish an internal failure. An orphan before the deadline still fails closed. A confirmed kernel timeout on the final attempt can publish an outcome before CONNECT retires. L4 retains its separate attempt slices and reusable budget. Cancellation CQEs retire their own pins and leave the logical outcome intact.

All HTTP/1 connect timeout origins enter the same E7 response path. Eligible ingress can finish its one 504 while upstream pins remain. HTTP/1 drains the session to prevent responder reuse through pipelining. Plaintext and TLS prioritize response submission and share the existing wheel node for bounded SQ retry and tagged upstream cancellation. SQ retries leave the normal write deadline intact. Tests check actual wire status, no late application I/O, pin and fd ownership until terminal CQEs, and final reclamation. The measured sizes remain 520 bytes for L4Conn and 9840 bytes for Http1Conn. The change adds no allocation or cross-worker synchronization.

| Verification | Passed | Failed | Skipped | Exit |
|---|---:|---:|---:|---:|
| Focused Debug/Werror | 78 | 0 | 0 | 0 |
| Independent plaintext order probes on the new candidate | 4 | 0 | 0 | 0 |
| Independent encrypted TLS probes with full SQ, CQE-first and wheel-first | 2 | 0 | 0 | 0 |
| Full Debug/Werror | 553 | 0 | 0 | 0 |
| Full Release/Werror | 553 | 0 | 0 | 0 |
| Full ASan+UBSan/Werror | 553 | 0 | 0 | 0 |
| Debian Linux 6.1.176 KVM Release, uring selection | 45 | 0 | 0 | 0 |
| Debian Linux 6.1.176 KVM ASan+UBSan, uring selection | 45 | 0 | 0 | 0 |
| Prior candidate, independent plaintext order negative controls | 2 | 2 expected | 0 | 1 |

Each full host and KVM selection includes 43 real io_uring tests. Two additional KVM cases cover deadline arithmetic and watchdog escalation without io_uring. Host and guest binaries matched byte-for-byte, and sanitizer diagnostics were absent. Layering checked 119 files without violations and `git diff --check` passed. The forced SQ and completion order matrix, including the TLS endpoint, uses controlled FakeRing scheduling. The TLS probe uses encrypted requests and responses with a real OpenSSL peer. TimerWheel progress remains subject to worker scheduling.

Evidence directory `/home/dark/.local/state/coring5/m503-unified-timeout-20261201.TGBgrv` contains the matrix, self-review, commands, compressed JUnit, guest selection and serial logs, exact sources and results for the probes, the source diff and binary identities. SHA-256 for `summary.json` is `8b47d747fbf1b216e41af26939575dbd6fa1d83a178ed33d8b76054f67526527`. SHA-256 for `SHA256SUMS` is `4cf9e764a799c084db947a316d1e36100a49db10802b2af89b9318b2d770c5e8`. Prior evidence and unrelated worktree changes are preserved. M5.03 and M5 remain open.

</details>

<details>
<summary>M5.03 TLS hard-close progress under SQ saturation, 2026-12-01</summary>

Source/test SHA-256 `00fc2fb727d9e5227f5b728f48f8a92c841935ad38b05acae696e729c1ee5f7a`, using the preceding candidate's diff scope. The previous candidate `39f7705857bd46f0e7b2b247302e89d0aa28afed2411ff5decbd7b6541f1afa1` missed the timeout close at WriteStall and on the subsequent full-SQ tick in both independent probes (wheel-first and CQE-first, exit 1).

The HTTP/1 adapter handles a session hard failure at entry to synchronization and TLS-ready processing. ConnCore records the close reason once at the timer processing point, retries required cancellation and keeps fd and storage ownership until terminal CQEs. The existing TLS transport still handles its own fatal and graceful shutdown transitions. The measured sizes remain 9840 bytes for Http1Conn and 2656 bytes for Worker.

| Verification | Passed | Failed | Skipped |
|---|---:|---:|---:|
| Focused Debug/Werror, including the plaintext write deadline | 36 | 0 | 0 |
| Independent OpenSSL/FakeRing probes, SQ full through WriteStall | 2 | 0 | 0 |
| Independent OpenSSL/FakeRing probes, capacity restored before WriteStall | 2 | 0 | 0 |
| Full host Debug/Werror, Release/Werror and ASan+UBSan/Werror | 556 each | 0 | 0 |
| Debian Linux 6.1.176 KVM Release and ASan+UBSan | 45 each | 0 | 0 |

All successful runs exited 0. Each full host and KVM selection includes 43 real io_uring tests. Two additional guest cases cover the watchdog and deadline arithmetic. The permanent regressions use real OpenSSL and FakeRing to control SQ exhaustion, repeated ticks, pending wire data and late terminal CQEs. The real-ring tests verify the engineering profiles under ordinary kernel scheduling. No sanitizer diagnostics were recorded. Layering checked 119 files with zero violations and `git diff --check` passed.

Durable evidence `/home/dark/.local/state/coring5/m503-tls-hard-close.CKCYkc`. SHA-256 for `summary.json` is `3ea56d35d5d360c29bd2077a3024062c3c7883001c251834b66c76080ef36341` and SHA-256 for `SHA256SUMS` is `5016347fab96545be3cde63c6f22e731517699077d705d67c2516d8f25227c77`. M5.03 and M5 remain open pending independent acceptance.

</details>

<details>
<summary>M5.03 final independent technical acceptance, 2026-12-01</summary>

The independent review accepted the TLS hard-close correction and confirmed that cumulative runtime evidence meets the technical Definition of Done on the verified engineering profiles. Source diff SHA-256 `00fc2fb727d9e5227f5b728f48f8a92c841935ad38b05acae696e729c1ee5f7a`. The current source and test diff matches the archived diff byte for byte.

| Verification | Passed |
|---|---:|
| Independent focused rerun | 19/19 |
| Implementation focused suite | 36/36 |
| Host Debug/Werror | 556/556 |
| Host Release | 556/556 |
| Host ASan+UBSan | 556/556 |
| Debian Linux 6.1.176 KVM Release | 45/45 |
| Debian Linux 6.1.176 KVM ASan+UBSan | 45/45 |

Each full host and KVM configuration included 43 real io_uring tests. Zero skips and zero sanitizer diagnostics. Layering checked 119 files with zero violations. `git diff --check` passed. The independent review reproduced both negative controls on the previous candidate. With the SQ full through WriteStall and the next retry tick, close accounting failed in both WheelFirst and CqeFirst orderings. Both orderings passed on the accepted candidate, including the separate early SQ capacity recovery probes.

The implementation evidence manifest was verified in `/home/dark/.local/state/coring5/m503-tls-hard-close.CKCYkc/`. The final independent focused logs and JUnit XML, probe logs and available probe sources are preserved in `/home/dark/.local/state/coring5/m503-tls-hard-close-review.WdZPOM/`. The copied files passed their manifest check. SHA-256 for the independent archive's `SHA256SUMS` is `e7bee432b7e70eabef63ce84e29b427cda4dbfcc1582cb5e5ef6de9186b3a339`.

The owner subsequently approved that same physical host and installed kernel as the sole deployment profile. The archived environment matches the current full kernel identity, GCC, liburing and OpenSSL versions. The current base revision and source/test diff match the archive, and all three retained `coringd` executables match their archived SHA-256 values. The host JUnit records include registered buffers, multishot receive, SEND_ZC, explicit fallback, split linked completion and active TLS shutdown coverage. The archived runs satisfy the M5.03 real-ring gate. Approval required no rebuild or test rerun.

</details>

- [x] **M5.04 — Reserve listener capacity before publication.** <a id="m5-04"></a>
  - **Depends on** [M5.03](#m5-03).
  - **Original constraint** Added and retiring slots could overlap after publication.
  - **Evidence** Unit, FakeRing, Real ring, Fault, Reload, Exhaustion.
  - **Definition of Done** Reserve slots, fds and delivery capacity for every worker including draining listeners. At exact capacity and one over, fail before publication or install every prepared listener. A failed preparation leaves kept sockets and service intact.
  - **Implementation evidence, 2026-12-01** Concrete free-slot and fd reservations, fixed worker delivery, compatible socket reuse, and asynchronous ticket withdrawal are implemented. Debug/Werror, Release and ASan+UBSan each passed 574/574 tests, including 55 real-ring cases on the approved physical CachyOS host, with zero skips. The focused TSan run passed 18/19. One TLS case reported races in the existing OpenSSL allocator/library path, reproduced by the same test on the unmodified baseline. Both negative controls triggered the intended assertions. Layering and diff checks passed.
  - **Artifacts and status** Evidence is under `/home/dark/.local/state/coring5/m504-fZf2UEMn/` with `SHA256SUMS`, JUnit, commands, binary identities and source diff SHA-256 `5eb07256c893b6389fde797c1dde5b189c45fff6dffb893ebaf54044035f76d8`. At this checkpoint, TLS TSan evidence and independent acceptance were open. M5.03 remained complete.
  - **Targeted remediation evidence** Independent reproductions and follow-up checks are under `/home/dark/.local/state/coring5/m504-remediation.Vs986d1v/`. HTTP access records retain the logical listener ID assigned at accept. Status retains incomplete installation after terminal cleanup. Debug/Werror, Release and ASan+UBSan each passed 579/579. The targeted Debian 6.1.176 Release and ASan+UBSan selections passed 15/15 each, including the Release slot-capacity rerun with enough descriptors to reach the slot boundary. Focused TSan passed 23/25. Both failures also occur on the baseline. At this checkpoint the independent real-EMFILE probe still reproduced the FD continuity defect. The multishot kernel accept path can install descriptors ahead of pool checks, so pool limits alone cannot fund an enforceable preparation budget.
  - **FD remediation evidence** The subsequent one-shot accept and FD budget candidate is archived under `/home/dark/.local/state/coring5/m504-fd.NbO50ibD/`. A listener holds its local FD credit from SQE queue through target CQE and FD handoff or close. Reload protects configured serving ceilings before file and candidate allocation. The fixed-limit probe preserved fresh application exchanges at NOFILE 19. The funded partial-listen probe observed fresh exchanges while candidate sockets were held, then proved both socket identities were released after each of two Aborts. Debug/Werror, Release and ASan+UBSan passed 582/582 each. Targeted Debian 6.1.176 Release and ASan+UBSan passed 17/17 each. Focused TSan passed 26/28 with the two recorded M5.10 backend failures. M5.04 and M5 were open at this checkpoint.
  - **TLS shutdown test deadline correction, 2026-12-02** The fixture reads the HTTP status prefix over nonblocking TLS under one two-second monotonic deadline. It budgets each poll and checks the deadline after successful reads. The original interrupted read accepted a response at 2,200 ms. The corrected probe accepted the on-time response and rejected late completion, including after repeated interruptions and partial progress. The affected integration test passed on CachyOS in Debug/Werror, Release and ASan+UBSan, and on Debian 6.1.176 in Release and ASan+UBSan (one selected test per run, zero skips). Durable evidence is under `/home/dark/.local/state/coring5/m504-deadline.w0QyUNea/`. The prior runtime matrix and M5.10 finding remain unchanged. M5.04 was open at this checkpoint.
  - **Final independent verdict — ACCEPT** M5.04 is complete with no remaining acceptance blockers. M5.03 remains complete, M5 stays open, and M5.09 is next. On the accepted runtime, Debug/Werror, Release and ASan+UBSan each passed 582/582. The targeted Debian Linux 6.1.176 KVM selection passed 17/17 each in Release and ASan+UBSan. Independent focused Debug passed 26/26 and independent handoff TSan passed 7/7. The historical focused TSan result is 26/28. The two baseline-reproduced OpenSSL diagnostics remain open under [M5.10](#m5-10).
  - **Fixture-only follow-up** Production source is identical to the accepted runtime. The corrected TLS shutdown fixture passed 1/1 in each of five targeted runs on CachyOS (Debug/Werror, Release, ASan+UBSan) and Debian 6.1.176 KVM (Release, ASan+UBSan), with zero skips. Temporary ELF files from those five runs are no longer available for direct hash verification. Recorded SHA-256, Build IDs and archived verification remain available.
  - **Negative controls** The original implementation published a generation with a required listener missing. The headroom-only mutation reached Ready with zero staged handles. The NOFILE=19 baseline interrupted fresh admission during preparation. The original access records used the old ID after rename. The old TLS retry accepted a read at 2,200 ms. Independent reruns verified fresh admission, candidate FD release through repeated Abort, new listener attribution and rejection of late TLS reads.
  - **Durable evidence** Initial implementation and negative controls at `/home/dark/.local/state/coring5/m504-fZf2UEMn/`. Observability remediation and independent probes at `/home/dark/.local/state/coring5/m504-remediation.Vs986d1v/`. Accepted runtime matrix at `/home/dark/.local/state/coring5/m504-fd.NbO50ibD/` and independent runtime review at `/home/dark/.local/state/coring5/m504-final-review.zTo5rdEV/`. Deadline fixture reruns at `/home/dark/.local/state/coring5/m504-deadline.w0QyUNea/` and final independent ACCEPT evidence at `/home/dark/.local/state/coring5/m504-deadline-review.zi9TCm96/`.

- [x] **M5.09 — Align configuration limits with enforcement.** <a id="m5-09"></a>
  - **Depends on** [M5.03](#m5-03).
  - **Blocker or constraint** The header parser clamps at 128 and workers have 1,024 listener slots.
  - **Evidence** Unit, Real ring, Reload, Exhaustion.
  - **Definition of Done** Publish a limit inventory with units, scope, default, effective value, origin and update policy. Test below, at and above each bound from parse and check-config through live prepare and serving. Distinguish protocol/OpTag/kernel widths from configurable limits. Report headroom that only the running daemon can know.
  - **Implementation candidate, 2026-12-13** [Limit inventory](CORING5_GUIDE.md#limit-inventory-and-live-capacity), shared validation, per-request HTTP/1 policy and sampled `coringctl limits` are implemented. Listener contributions size a shared protocol pool. The original accepted 129 headers offline and returned 431 on the wire. The candidate rejects 129 before publication and serves 128. Both validation and buffered-pipeline negative mutations triggered their expected failures.
  - **Unit, Real ring, Reload, Exhaustion** Focused Debug 168/168. Integrated Debug/Werror, Release and ASan+UBSan each passed 590/590 (529 unit and 61 real ring, zero skips) on the physical CachyOS Ryzen 5 5600X, Linux 7.3.8-1-cachyos, GCC 16.2.1, liburing 2.15, OpenSSL 4.1.1. After diagnostic refinements, the affected config and reload selection passed 54/54 in each mode. Layering, Exchange model and diff checks passed. The changes preserve kernel I/O lifetimes. No additional minimum-kernel KVM run or performance qualification was performed.
  - **Funded profiles** Reached 1,024 listeners, 64 TLS sessions, four pinned TLS catalogues, 32 certificate sets, 16 SNI entries per set and 64 backends in separate workloads. The 64-session audit observed 4,345,376 worker arena bytes and 111,184 bytes peak per slot. The 32-set and 16-SNI control peaks were 2,392,032 and 1,754,560 bytes. A file with 18 sets and 281 SNI entries passed offline preparation and exhausted the live control arena. Existing and fresh traffic succeeded and a smaller reload recovered. Extreme widths use production validation and arithmetic with funded serving representatives.
  - **Open evidence and status** Focused TSan passed 16/18 without suppressions. Both TLS reload failures reproduced on unmodified `e80033fc` with the same OpenSSL 4.1.1 build and matching normalized access stacks. Preserve these reports separately from the historical OpenSSL 4.1.0 [M5.10](#m5-10) finding. Evidence, exact commands, coverage limits, JUnit, binary identities and SHA-256 manifest are under `/home/dark/.local/state/coring5/m509-FQqCLK2a/`. M5.09 remains open for independent acceptance. M5.03 and M5.04 remain complete.
  - **Independent review and remediation, 2026-12-17** The [first candidate](CORING5_GUIDE.md#limit-inventory-and-live-capacity) received REJECT. The five findings were reproduced against its Release binaries. M509-01 carries the request's write interval and absolute expiry into TLS. M509-02 retains L4 idle and independent sink deadlines across reload. M509-03 rejects wrong string and enum types and embedded NUL at C-string boundaries. M509-04 bounds the limits client to one second through response EOF, including when a FIFO blocks synchronous reload. M509-05 separates the effective affinity mask from startup policy and worker buffer ownership from unavailable kernel counts.
  - **Boundary evidence** Real TLS slow-reader tests cover increases and decreases before and during stalls, recovery and the next request. Deterministic tests cover partial writes, interval expiry, bidirectional pressure, one full receive after lowering high, ENOBUFS retry and delayed buffer publication. Production preparation at the last listener, upstream and generation IDs rejects wrap without replacing active service. The inventory and serving probes cover access record widths 8/96 and HTTP host widths 253/63. Release admitted 64 TLS peers, rejected peer 65, and recovered from four pinned catalogues. Extreme queue tests use production arithmetic with funded completions.
  - **Remediation verification** Focused Debug 125/125. One integrated run on the same physical CachyOS 7.3.8-1 host with GCC 16.2.1, liburing 2.15 and OpenSSL 4.1.1 passed Debug/Werror, Release and ASan+UBSan at 605/605 each with zero skips. Each includes 541 unit and 64 uring-labelled cases. 60 create real rings. The earlier 61 figure counted labels, including four cases without rings. Focused TSan passed 23/23 including the independent 16/16 selection, plus the separate CLI probe. No suppressions. Both historical OpenSSL versions remain separate open [M5.10](#m5-10) findings. Layering, Exchange model and diff checks passed. No kernel ownership or storage lifetime changes required a repeat minimum-kernel run. Independent review evidence is in `/home/dark/.local/state/coring5/m509-independent.leeT4arR/` and the remediation archive is in `/home/dark/.local/state/coring5/m509-remediation.ikVK7cPj/`. M5.09 stays open pending fresh independent acceptance. M5.03 and M5.04 remain complete.

  - **Final independent verdict — ACCEPT (2026-12-17)** All five findings M509-01 through M509-05 and the mandatory boundary gaps above are closed. The original Definition of Done is satisfied. The inventory records limits, effective values and reload policy. The accepted evidence covers boundary validation, live preparation, serving, representation widths and worker-observed headroom. The independent review matched the accepted production and test files to base `e80033fc324a049c6f2aadd0622116f2fb35e32b` plus the archived candidate patch.
  - **Independent verification** Selected CTest passed 31/31 (21 focused and 10 ownership, zero skips). Negative controls reproduced the former TLS and L4 deadline failures, invalid config acceptance and blocked CLI dispatch. Current probes covered both timeout changes, next-request policy, vhost boundaries, partial I/O, EINTR, and blocked FIFO reload with retained and fresh traffic. CLI commands timed out while the synchronous dispatcher was blocked. A separately blocked SIGHUP reload let the available dispatcher report `control_busy`. The reviewer verified the archived remediation matrix recorded above. The separate CLI TSan probe passed. Layering, Exchange model and diff checks passed.
  - **Evidence identity** Original implementation `/home/dark/.local/state/coring5/m509-FQqCLK2a/` (171 entries, SHA256SUMS digest `b12f9cafe85d46e3b49a184cd61231b9dc54a052da17cc10046c5fcab192b72f`). Previous rejection `/home/dark/.local/state/coring5/m509-independent.leeT4arR/`. Remediation `/home/dark/.local/state/coring5/m509-remediation.ikVK7cPj/` (318 entries, digest `5f4ec40a3f95e18c00a3e79acd161825d1238e80f0388ab692f4e83ec01a57de`). Final independent acceptance `/home/dark/.local/state/coring5/m509-reaccept.uaHviHTY/` (112 entries, digest `01d8cad66e5608dd551974386e5bb70df140ba76834b2d61ab2682a39eeace10`). All three manifests verified.
  - **Measured object layout** Original implementation versus base, in bytes, gives WorkerMetrics 896 → 1280, Worker 2680 → 2696, Http1Conn 9840 → 9848, ServerSession 400 → 408, ReloadWorker 72 → 88, IdleUpstreams 2056 → 2064 and new WorkerCapacity/WorkerCapacityShard 320/384. The remediation adds Http1Conn 9848 → 9856, L4Conn 520 → 528 and TlsTransport 272 → 288. The reviewed Worker and metrics sizes hold at the original implementation values. These are object sizes. Throughput, latency and RSS were outside this measurement.
  - **Qualification scope and remaining work** Accepted on the physical CachyOS AMD Ryzen 5 5600X host with Linux 7.3.8-1-cachyos, GCC 16.2.1, liburing 2.15 and OpenSSL 4.1.1. The Linux 6.1 minimum compatibility contract applies. The accepted delta required no additional KVM qualification. Extreme bounds use production arithmetic and funded profiles. Process-wide budgeting belongs to [M5.01](#m5-01), transitive generation retirement to [M5.14](#m5-14), performance evidence to [M5.15](#m5-15) and [M5.13](#m5-13), and responsive reload transactions to [M6.03](#m6-03). The separate OpenSSL 4.1.0 and 4.1.1 TSan findings and full backend qualification remain open under [M5.10](#m5-10). M5 stays open.

- [x] **M5.14 — Own and retire configuration and TLS generations.** <a id="m5-14"></a>
  - **Depends on** [M5.03](#m5-03), [M5.04](#m5-04).
  - **Blocker or constraint** Late ACK, queued commands, active handshakes and idle sessions can prolong ownership.
  - **Evidence** Unit, FakeRing, Real ring, Reload, Shutdown, Alloc-fail, Exhaustion.
  - **Definition of Done** Bound prepared, active and retiring generations and their transitively retained resources. Test trust rotation, idle invalidation, delayed or missing ACK, last owner and control-side destruction after I/O quiescence. Reconcile bounded local reservations and release records across repeated cycles. This gate can close before M5.01.

  - **Implementation candidate, 2026-12-17** Control anchors prepared, published and retiring snapshots, roots, route data and TLS sets in four shared records with a 64 MiB C++ reservation ceiling. The existing TLS arena and FD limits fund their own backing. Rejection precedes delivery and publication. After terminal handoff, control collects individual retired owners and returns the generation credit after its final release. Worker installation, kernel-facing ownership and ticket handoff retain their accepted contracts.
  - **Verification** On the approved physical CachyOS host, Debug/Werror, Release and ASan+UBSan each passed 615/615 with zero skips, including 547 unit and 68 uring-labelled cases. 64 per profile create a real ring. The focused TSan selection passed 30/33, with three failures and zero skips. All 12 reported OpenSSL 4.1.1 access pairs matched the starting revision with the same library build. The new rotation test used a compatibility fixture on that revision. No suppressions. The separate historical OpenSSL 4.1.0 and 4.1.1 records remain under [M5.10](#m5-10). CLI limits, layering, Exchange model and diff checks passed. Both negative controls triggered the expected failures.
  - **Evidence and open status** [Candidate evidence](/home/dark/.local/state/coring5/m514-rszqbz/README.md) includes the complete reconstruction patch, SHA-256 manifest, object layouts, owner and test matrices, JUnit, commands, ELF identities and sanitizer comparisons. The change keeps the existing kernel-facing I/O owners and does not require another Linux 6.1 KVM run. M5.14 remains open for independent acceptance. M5 and backend qualification remain open.

  - **Independent rejection and remediation, 2026-12-19** [Independent review](/home/dark/.local/state/coring5/m514-review-h4v5tU/acceptance-ru.txt) reproduced weak promotion during registry release, unaccounted opaque route backing and identity collision after Abort. It also observed administrative ownership after shutdown. The candidate separates public loans from private backing, normalizes opaque route data before admission, selects the active record by its actual snapshot and reports closed runtime accounting after join. Four entries, 64 MiB reservation, TLS and FD contracts remain in force.
  - **Remediation verification** Debug/Werror, Release and ASan+UBSan each passed 620/620 on the approved physical CachyOS host with zero skips. Each includes 548 unit tests and 72 uring-labelled cases, of which 68 create real rings. Focused TSan passed 25/25, including 18 real-ring cases, with zero skips and no suppressions. The separate historical OpenSSL 4.1.0 and 4.1.1 findings remain open under [M5.10](#m5-10). Independent probes reproduced the three original blockers before the change and passed with the corrected assertions afterward. Shared release order, process restart, CLI limits, layering, Exchange model and diff checks passed.
  - **Remediation evidence and status** [Remediation archive](/home/dark/.local/state/coring5/m514-remediation-8Tl2Df/README.md) records independent probe replays, full and incremental patches, JUnit, ELF identities, before/after layouts and the verified manifest. Fixed object sizes match the previous candidate. Ownership metadata adds 72 B per prepared snapshot and 32 B per narrow route loan in this build. No kernel ownership changes required another minimum-kernel run. M5.14 and M5 remain open pending independent re-acceptance.
  - **Final independent verdict — ACCEPT (2026-12-19)** M514-01 through M514-04 are closed and the original Definition of Done is satisfied. The four-entry registry and 64 MiB reservation passed trust rotation, idle invalidation, late and missing ACK, terminal I/O, allocation failure and exhaustion checks. Control reclaims backing and credit after the applicable handoff and last borrower. Administrative loans can outlive closed runtime accounting. M5-A is complete and M5 remains open. [Final acceptance](/home/dark/.local/state/coring5/m514-reaccept-jhVdIl/acceptance-ru.md)
  - **Accepted verification** Archived Debug/Werror, Release and ASan+UBSan each passed 620/620 with zero skips, including 548 unit tests and 72 uring-labelled cases. In each profile 68 cases create real rings. Archived focused TSan passed 25/25, including 18 real-ring cases. Separate independent selections passed Debug/Werror 22/22, ASan+UBSan 12/12, TSan 13/13 and additional reload TSan 8/8. Those selections overlap. Both original negative controls reproduced premature last-owner release and admission beyond the byte ceiling. CLI limits, layering, Exchange model and diff checks passed.
  - **Evidence identity** Against base 1f508c8b7c9a368fa1bd7897626df4f2c3b37c1c, independent review verified both patch chains, all 213 remediation manifest entries and 106 ELF SHA-256 and Build ID pairs. Remediation manifest SHA-256 is e1a89916c4c36ff6f61addb198a11a93a38a2cef0d0a4d10bc0dabc4a89fd201. Final acceptance manifest SHA-256 is 01b85ca674e0251305a94101903175efbc939def24a863f526966718f8b70f40. Closeout matched production and test files to the accepted candidate. The independent restart replay overwrote the generated remediation TOML. Closeout recovered its original bytes by the recorded hash and verified all 213 entries in a scratch copy. [Recovered fixture](/home/dark/.local/state/coring5/m514-closeout-5AbKRP/restart.toml)
  - **Costs and remaining scope** Net fixed process increase against the base is 392 B. Worker, Http1Conn, L4Conn and TlsTransport sizes are unchanged. Remediation adds 72 B per prepared snapshot and 32 B per narrow route reference, plus one decrement on final strong borrower release. No new request-path allocation or blocking synchronization was identified. Temporary preparation, allocator overhead, RSS and separately funded resources are outside the local reservation. [M5.01](#m5-01) owns the process-wide ledger. Both OpenSSL TSan findings and full backend qualification remain open in [M5.10](#m5-10). Performance baselines belong to [M5.15](#m5-15) and deployment qualification to [M5.13](#m5-13). The approved physical CachyOS profile and Linux 6.1 minimum compatibility contract apply.

### M5 baseline evidence across phases

- [ ] **M5.15 — Capture pre-optimization comparison baselines.** <a id="m5-15"></a>
  - **Depends on** No prior task.
  - **Blocker or constraint** The original build cannot establish 65 or 1,024 TLS sessions on one worker. Some profiles require deployment hardware.
  - **Evidence** Performance.
  - **Definition of Done** Archive the original revision, effective profile, raw samples and noise for every safely runnable comparison. For unsafe or unsupported cases, record the reason and assign the earliest safe comparison to the task that makes the profile runnable. This disposition allows dependent work to start. That task must archive the revision and first measurement when safe. Never delay M5.03 or estimate a missing measurement.

### M5-B — Memory architecture and resource scaling

- [ ] **M5.01 — Implement the process memory budget.** <a id="m5-01"></a>
  - **Depends on** [M5.03](#m5-03), [M5.14](#m5-14).
  - **Blocker or constraint** M5.03 and M5.14 are accepted. M5.01 is next in the implementation order and imports the accepted local generation reservations.
  - **Evidence** Unit, Alloc-fail, Fault, Reload, Exhaustion, Performance.
  - **Definition of Done** Enforce one overflow-checked ledger for all budget classes and protect the progress reserve. Import and reconcile transitive generation charges, shared backing, overlapping preparation and pending releases exactly once. Verify concurrent grants, rollback, changing cgroup pressure and reconciliation with observed memory.

  - [x] **Early Batch II-A — Independent accounting core.** <a id="m5-01-batch-ii-a"></a>
    The approved sequencing exception allowed checked sizing, ledger admission, ownership and deterministic observation epochs to be implemented as `coring5_runtime_memory`. The library is independently accepted. Production memory enforcement remains pending. [Accounting contract](docs/ARCHITECTURE.md#process-memory-budget)
    - **Review history.** The initial implementation received **REJECT — CORRECTNESS BLOCKERS**. IIA-01 discarded an applicable observation failure after a financial revision. Remediation separated failure eligibility by ledger, epoch and membership from the revision check for positive publication. IIA-02 exposed retirement before abandonment inhibited growth. Remediation published both in one mutex transition. IIA-03 accepted types outside the implementation's narrowing domain. Remediation made exact representability checks cover the declared integral-source and unsigned-integral-destination domain. Final independent verdict **ACCEPT — Batch II-A**.
    - **Archived verification.** Debug/Werror 27/27, Release/Werror 27/27, ASan+UBSan 27/27 and focused TSan 6/6. **Independent verification.** Debug/Werror 27/27, ASan+UBSan/Werror 27/27 and TSan/Werror 6/6, all without skips or sanitizer diagnostics. Independent probes checked 128 concurrent histories per independently tested mode and 256 conversion pairs in each of the two `char` signedness modes. All eight mutations were detected. Layering and whitespace checks passed. Release/Werror was verified from archived build and binary evidence.
    - **Measured ABI costs.** On the accepted x86_64 GCC 16.2.1 build, `BudgetState` is 776 bytes, `Reservation` 32 bytes, `BackingCharge` 64 bytes and `ObservationBasis` 40 bytes. Ledger creation made one allocator request of 800 bytes including the shared control block. The allocator reported 808 usable bytes. Physical memory cost, cgroup charge and RSS were outside this measurement.
    - **Evidence identity.** The following archive directories are under `~/.local/state/coring5/`. Each digest is the verified SHA-256 of that directory's `SHA256SUMS`.

      | Stage | Archive and entry point | Manifest SHA-256 |
      | --- | --- | --- |
      | Approved design | `m501-design/` · `architecture.md`, `refinements.md` and `decision.md` | `9afa9f7e946273326d3852d72dd2857b41ff366de6756a595be19cbd93cadfbd` |
      | Batch I handoff | `m501-batch1-closure-zXVof2VI/batch1-final-contract.md` | `114f298987cd5716b3626eb89f83f6028ff3c09a2f18feb8159eb327d041ea0f` |
      | Initial implementation | `m501-batch2a-28xTq5jF/batch2a-contract.md` | `640ee5f89dc6af6632e42cec66551e69d0aadf36da443e04e799564227d105aa` |
      | Independent rejection | `m501-batch2a-review-jL2O92xi/REPORT.md` | `60c9cae9527a8b4421e1c67cf7f3c3a122044f24a36f021517fae5f4785d5970` |
      | Accepted remediation | `m501-batch2a-remediation-czFVU77J/remediation-contract.md` | `751d443d93ac88e5374416d0886af4751be82ee0f6202b09722734de9b1825e6` |
      | Independent acceptance | `m501-batch2a-reaccept-LopSUbHX/REPORT.md` | `d05a3dd1927f29e91a178b64bcf6cf049fbec66c441ca442b2b33c7c150d96ff` |

      The separately approved `decision.md` has SHA-256 `eb247b53b316debaa364e02bc236b0d14b356d95dc18e38b90cfbdbfff802a9a`. Its companion `decision.md.sha256` has SHA-256 `073ac011aa8497047019153668055583f8861a840ffc697cf0c8e23abdde943d`.

    - **Remaining boundary.** Batch I, full Batch II, M5.01 and M5 remain open. Observation evidence uses deterministic inputs with zero own-memory attribution. A production sampler still owes complete ancestor data, and production adapters still owe allocation ownership, quiescence and confirmed teardown. The deployment limit, TOML preparation, startup admission, real cgroup sampling, worker memory admission, TLS accounting and ConfigGenerations integration remain pending.
    - **Next required gate.** Qualify TOML V1–V6 under approved `decision.md` §§ C–F. Use the private bounded toml++ 3.5.1 workspace, a funded input and fixed emergency diagnostic path, and standard exception delivery within a compatible preparation boundary. Demonstrate managed exhaustion and rollback, including a delivered `bad_alloc` during diagnostics (V1), target linkage and symbol isolation (V2), matching allocators through partial construction and destruction (V3), two results surviving their workspaces and reverse-order release with failed and retried preparation (V4), startup and pre-publication reload failure with the old generation intact (V5), and the approved runtime-failure boundary with its negative control and all five guarantee F conditions (V6). Use target GCC/LTO and ASan+UBSan, with TSan where ownership actually crosses threads. Batch III requires acceptance of Batch I and full Batch II, including the remaining configuration contract and ownership interfaces. M5-A remains complete.

- [ ] **M5.02 — Add segmented worker pools.** <a id="m5-02"></a>
  - **Depends on** [M5.01](#m5-01), [M5.03](#m5-03), [M5.09](#m5-09), [M5.15](#m5-15).
  - **Blocker or constraint** Requires the I/O lifetime proof and safe baseline disposition.
  - **Evidence** Unit, FakeRing, Alloc-fail, Exhaustion, Sanitizers, Performance.
  - **Definition of Done** Grow and shrink prepared NUMA-local segments within process credit. Test concurrent workers, fragmentation, failed preparation, empty-segment reuse and lower limits. Live addresses and handles stay valid, stale handles remain invalid, and serving acquisition has bounded cost.

- [ ] **M5.05 — Move HTTP/1 responder storage out of idle connections.** <a id="m5-05"></a>
  - **Depends on** [M5.02](#m5-02).
  - **Blocker or constraint** Responder alternatives and staging are currently sized from connection capacity.
  - **Evidence** Unit, FakeRing, Real ring, Alloc-fail, Performance.
  - **Definition of Done** Keep only idle-session state in idle slots. Charge active responder and staging storage on use. Run all four HTTP/1 handlers, reuse, cancellation and allocation failure. Measure idle/active density and compare throughput and latency with M5.15.

### M5-C — Cryptographic backend research

<a id="tls-research-checkpoint"></a>

**Early research checkpoint for M5.10.** Start with the reference build and its negative experiments while A/B progress. Record the pinned library, provider, probe coverage and workload. Identify each shared lock and retained allocation, its owner, lifetime and measured cost. Establish feasibility or explicitly block backend-specific implementation and evaluate the compile-time fallback. The investigation can start on the existing adapter. The [final M5.10 gate](#m5-10) is in D after M5.06–M5.08. [Backend qualification](docs/ARCHITECTURE.md#tls-backend-qualification)

### M5-D — Scalable and bounded TLS runtime

- [ ] **M5.06 — Replace the TLS bitmask pool.** <a id="m5-06"></a>
  - **Depends on** [M5.02](#m5-02), [M5.14](#m5-14), [M5.10 research checkpoint](#tls-research-checkpoint).
  - **Blocker or constraint** Requires a funded single-worker profile, live peers and prepared capacity.
  - **Evidence** Unit, FakeRing, Real ring, Interop, Exhaustion, Sanitizers, Performance.
  - **Definition of Done** On one serving worker hold 63, 64, 65 and 1,024 simultaneously established sessions in separate runs. Exchange application data on every session, interleave active peers, wake idle peers, disconnect and reuse slots. Verify exhausted admission, live/stale handles across growth and shrink, bounded slot visits including expiry/retirement, and budget compliance. These four regression cases leave the supported ceiling resource-dependent. Save client and worker occupancy, progress, visit and memory evidence for each case.

- [ ] **M5.07 — Bound cooperative work per worker iteration.** <a id="m5-07"></a>
  - **Depends on** [M5.03](#m5-03), [M5.15](#m5-15).
  - **Blocker or constraint** Queue counts alone cannot bound an indivisible library call.
  - **Evidence** FakeRing, Real ring, Fault, Exhaustion, Performance.
  - **Definition of Done** Demonstrate each work class's budget, continuation, overflow handling, fairness and metrics. With CQ backlog and sustained admissions, service active connections, timers, control and deferred frees. Measure per-call and iteration tails under representative and adversarial profiles. An unexplained latency violation blocks qualification.

- [ ] **M5.08 — Protect admitted work under pressure.** <a id="m5-08"></a>
  - **Depends on** [M5.01](#m5-01), [M5.06](#m5-06), [M5.07](#m5-07).
  - **Blocker or constraint** HTTP/1 and TLS currently close on temporary provided-buffer exhaustion.
  - **Evidence** FakeRing, Real ring, Fault, Alloc-fail, Exhaustion, Security, Performance.
  - **Definition of Done** Under bursts, sustained pressure and combined exhaustion, throttle new work, release optional idle resources and preserve progress credit. Demonstrate bounded ENOBUFS recovery or safe deadline termination, reason counters, hysteresis and admission recovery without restart.

- [ ] **M5.10 — Qualify TLS allocation, synchronization and ownership.** <a id="m5-10"></a>
  - **Depends on** [M5.10 research checkpoint](#tls-research-checkpoint), [M5.06](#m5-06), [M5.07](#m5-07), [M5.08](#m5-08), [M5.14](#m5-14).
  - **Blocker or constraint** Pinned deployment backend, coverage gaps, recurring shared-lock accesses and arena retirement.
  - **Open TSan finding (OpenSSL 4.1.0)** M5.04 independent review matched six OpenSSL method-store reports across the [candidate](/home/dark/.local/state/coring5/m504-fZf2UEMn/tested-tsan.log) and [baseline](/home/dark/.local/state/coring5/m504-fZf2UEMn/baseline-tsan-test.log). The expanded [remediation selection](/home/dark/.local/state/coring5/m504-remediation.Vs986d1v/matrix-test-tsan.log) also found the condition during TLS enable, reproduced on the [baseline](/home/dark/.local/state/coring5/m504-remediation.Vs986d1v/baseline-tsan-enable.log). No new handoff conflict was established. Resolve the backend object lifetime and synchronization before backend qualification. The reports remain unsuppressed.
  - **Separate open TSan finding (OpenSSL 4.1.1)** Both TLS reload diagnostics from the [M5.09 candidate](/home/dark/.local/state/coring5/m509-FQqCLK2a/tsan-test.log) reproduced on `e80033fc` with that OpenSSL build and matching normalized stacks. The [baseline comparison](/home/dark/.local/state/coring5/m509-FQqCLK2a/tsan-comparison.txt) remains open for backend qualification. The accepted 23-case TSan selection and CLI probe cover the M5.09 remediation scope. Both OpenSSL versions' findings remain unsuppressed.
  - **Evidence** Unit, Interop, Alloc-fail, Fault, Shutdown, Reload, Security, Exhaustion, Performance.
  - **Definition of Done** Pass the early research checkpoint and repeat the complete backend qualification on the integrated worker/TLS runtime. Exercise the server and client TLS roles with independent peers at the adapter boundary. M5.11 and M5.13 repeat the client checks through the HTTP/1 upstream path. Attribute locks and retained memory, measure indivisible calls, demonstrate safe failure and bounded reclamation. Publish positive and negative evidence, coverage limits and a supported compile-time backend decision.

### M5-E — Complete upstream TLS

- [ ] **M5.11 — Add verified HTTP/1.1 upstream TLS.** <a id="m5-11"></a>
  - **Depends on** [M5.10](#m5-10), [M5.14](#m5-14).
  - **Blocker or constraint** Current outbound HTTP/1 transport is plaintext.
  - **Evidence** Unit, FakeRing, Real ring, Interop, Fault, Security, Shutdown.
  - **Definition of Done** Prepare explicit opt-in trust and peer identity on control. Verify chain, DNS/IP identity, DNS SNI and HTTP/1.1 ALPN, timeout, cancellation and final-CQE cleanup with independent peers. Fail closed. Preserve existing plaintext configuration semantics.

- [ ] **M5.12 — Pool complete upstream TLS sessions.** <a id="m5-12"></a>
  - **Depends on** [M5.11](#m5-11), [M5.14](#m5-14).
  - **Blocker or constraint** The existing cache stores raw fds.
  - **Evidence** FakeRing, Real ring, Interop, Reload, Exhaustion, Security.
  - **Definition of Done** Pool the fd, TLS session, unread/pending bytes and compatible policy identity as one owner. Permit reuse only at a clean protocol boundary. Verify cold and warm requests, idle eviction, active pins and exclusion of incompatible sessions immediately after worker apply.

### M5-F — Production qualification

- [ ] **M5.13 — Run deployment qualification.** <a id="m5-13"></a>
  - **Depends on** [M5.05](#m5-05), [M5.09](#m5-09), [M5.10](#m5-10), [M5.12](#m5-12), [M5.15](#m5-15).
  - **Blocker or constraint** Requires approved target hardware, provider, workload, numerical SLOs and regression tolerances.
  - **Target status** The [physical CachyOS host and installed kernel](docs/OPERATIONS.md#approved-deployment-profile) are approved. Pin the deployment build and approve the remaining qualification inputs before the M5.13 run.
  - **Evidence** Real ring, Conformance, Interop, Shutdown, Reload, Security, Exhaustion, Performance, Soak.
  - **Definition of Done** On the pinned deployment build qualify HTTPS on both hops with full/resumed handshakes, records, rotation under load, overload and drain. Pass the TLS policy scan, resource and latency gates, with no failed valid handshakes attributable to kept-listener rotation. Archive run manifests, samples and dispositions for all baseline gaps.

### M6 — Configuration transactions and control

- [ ] **M6.01 — Apply a component-level configuration diff.** <a id="m6-01"></a>
  - **Depends on** [M5.13](#m5-13).
  - **Blocker or constraint** Requires normalized identities and prepared resources.
  - **Evidence** Unit, FakeRing, Real ring, Reload, Fault.
  - **Definition of Done** Compare effective listeners, routes, upstreams and TLS material including same-path replacements. Preserve unaffected sockets, caches and resources. Validate failed prepare and infallible commit across every component.

- [ ] **M6.02 — Generalize transaction retirement.** <a id="m6-02"></a>
  - **Depends on** [M6.01](#m6-01), [M5.14](#m5-14).
  - **Blocker or constraint** Build on M5's proven TLS ownership.
  - **Evidence** FakeRing, Real ring, Reload, Shutdown, Exhaustion.
  - **Definition of Done** Enforce single-transaction admission, byte and generation caps, bounded returns and per-worker ACK ownership for all components. Exercise successive reloads, stalled workers, failed prepare and shutdown in each phase.

- [ ] **M6.03 — Expose responsive reload transactions through coringctl.** <a id="m6-03"></a>
  - **Depends on** [M6.01](#m6-01), [M6.02](#m6-02).
  - **Blocker or constraint** A synchronous CLI reload can block the control dispatcher during input, preparation or ACK wait. The limits client has its own one-second deadline. Serving workers can continue handling traffic.
  - **Evidence** Unit, Real ring, Fault, Reload, Security.
  - **Definition of Done** Expose generation, applied/lagging workers, ACK age, heartbeat, PENDING and DEGRADED through the authenticated Unix socket. Prove idempotent retries, busy responses, late completion, responsive status and shutdown, operator recovery and opt-in automatic drain.

- [ ] **M6.05 — Support selective and administrative TLS ticket invalidation.** <a id="m6-05"></a>
  - **Depends on** [M6.01](#m6-01), [M6.03](#m6-03), [M5.14](#m5-14).
  - **Blocker or constraint** Requires effective TLS policy identity and per-worker acknowledgement.
  - **Evidence** Unit, Real ring, Interop, Reload, Security, Exhaustion.
  - **Definition of Done** Qualify legacy all and opt-in affected, independent periodic rotation and authenticated forced global/selective revocation. Verify same-path replacement, no-op, route-only, trust, SNI, client-auth and ALPN changes, scope isolation, old issuers and delayed ACK. Preserve established sessions and compatible resumption.

- [ ] **M6.04 — Qualify reload and graceful draining under load.** <a id="m6-04"></a>
  - **Depends on** [M6.02](#m6-02), [M6.03](#m6-03), [M6.05](#m6-05).
  - **Blocker or constraint** Requires the deployment reload profile.
  - **Evidence** Real ring, Interop, Reload, Shutdown, Security, Performance, Soak.
  - **Definition of Done** At the recorded 70%-of-saturation reload workload verify zero failed valid requests and resets on kept listeners, bounded generation retention and approved latency. Include pending publication, invalid config, removed listeners and operator recovery.

### M7 — Exchange and hardening

- [ ] **M7.01 — Decouple Exchange endpoints and HTTP semantics.** <a id="m7-01"></a>
  - **Depends on** [M5.13](#m5-13).
  - **Blocker or constraint** Current dispatch, borrowed metadata and stream width assume HTTP/1.
  - **Evidence** Unit, FakeRing, Conformance, Fuzz, Security, Exhaustion.
  - **Definition of Done** Progress both endpoints independently, own or pin heads/trailers, budget connections and streams separately and preserve the full 62-bit QUIC wire ID. Pass the shared cross-protocol framing, EOS, half-close, cancellation and backpressure fixtures with independent endpoints.

- [ ] **M7.02 — Qualify L4 and HTTP/1 hardening.** <a id="m7-02"></a>
  - **Depends on** [M7.01](#m7-01), [M5.13](#m5-13).
  - **Blocker or constraint** Physical-link access and current-harness long fuzz evidence remain outstanding.
  - **Evidence** Real ring, Conformance, Fuzz, Security, Exhaustion, Performance, Soak.
  - **Definition of Done** Verify peer limits, deadlines, static-file confinement, slow peers, admin boundaries and deployment sandboxing. Record physical-link L4 results and refresh HTTP fuzz evidence. Run the scoped seven-day hardening soak with approved growth/error limits and zero stale own events.

### M8 — HTTP/2

- [ ] **M8.01 — Serve downstream HTTP/2.** <a id="m8-01"></a>
  - **Depends on** [M7.01](#m7-01).
  - **Blocker or constraint** Requires an allocator-qualified nghttp2 session.
  - **Evidence** Conformance, Interop, Fuzz, Security, Exhaustion, Performance.
  - **Definition of Done** Pass applicable h2spec and independent-peer tests including consumption-based two-level flow control, framing, HPACK, reset/control floods, bounded CPU per iteration, GOAWAY, isolated stream errors and CONNECT policy.

- [ ] **M8.02 — Pool multiplexed upstream HTTP/2 sessions.** <a id="m8-02"></a>
  - **Depends on** [M7.01](#m7-01), [M5.12](#m5-12).
  - **Blocker or constraint** Requires compatible TLS/route identity and stream accounting.
  - **Evidence** Interop, Conformance, Reload, Security, Exhaustion, Performance.
  - **Definition of Done** Verify independent streams on shared upstream sessions, credit on consumption, reset isolation, bounded pending streams, GOAWAY drain and compatibility after reload. Pass the shared semantic and H2 resource suites in the client role.

### M9 — UDP relay

- [ ] **M9.01 — Add bounded ring-backed datagram I/O.** <a id="m9-01"></a>
  - **Depends on** [M5.13](#m5-13).
  - **Blocker or constraint** Requires qualified scheduling and provided-buffer lifetime.
  - **Evidence** FakeRing, Real ring, Fault, Shutdown, Exhaustion, Performance.
  - **Definition of Done** Preserve boundaries, addresses and zero-length messages. Classify truncation, oversized input and RX/TX overflow. Prove ownership through send completion, cancellation and optional feature fallbacks.

- [ ] **M9.02 — Qualify UDP relay ownership and amplification limits.** <a id="m9-02"></a>
  - **Depends on** [M9.01](#m9-01).
  - **Blocker or constraint** Requires source affinity and conservative aggregate quotas.
  - **Evidence** Real ring, Interop, Security, Exhaustion, Performance.
  - **Definition of Done** Verify response routing and finite source/flow/listener/worker byte, packet and state limits from external observations. Distribution, churn, migration, eviction and expiry cannot multiply credit. Exercise all three amplification policies, silent classified drops, slow upstreams, timer expiry and concurrent TCP/TLS/HTTP progress.

### M10 — QUIC, HTTP/3 and release

- [ ] **M10.01 — Qualify worker-owned QUIC transport and crypto adapter.** <a id="m10-01"></a>
  - **Depends on** [M9.01](#m9-01), [M5.10](#m5-10).
  - **Blocker or constraint** Requires pinned ngtcp2, a compatible TLS helper and correct CID routing.
  - **Evidence** FakeRing, Real ring, Conformance, Interop, Alloc-fail, Fault, Security, Performance.
  - **Definition of Done** Prove crypto-adapter allocation and context lifetime, CID issue/retire and routing, migration/rebinding and path validation. Bound anti-amplification, handshakes, CRYPTO, retransmission, pacing and timer work. Verify ACK-driven release and default early-data rejection.

- [ ] **M10.02 — Serve downstream HTTP/3.** <a id="m10-02"></a>
  - **Depends on** [M10.01](#m10-01), [M7.01](#m7-01).
  - **Blocker or constraint** Requires QUIC and protocol-independent Exchange.
  - **Evidence** Conformance, Interop, Fuzz, Security, Exhaustion, Performance.
  - **Definition of Done** Pass H3 conformance and independent-client cases for control streams, QPACK and blocked streams, stream limits, drains, cancellation isolation, backpressure and ticket/replay policy.

- [ ] **M10.03 — Pool upstream HTTP/3 sessions.** <a id="m10-03"></a>
  - **Depends on** [M10.01](#m10-01), [M7.01](#m7-01), [M5.12](#m5-12).
  - **Blocker or constraint** Requires compatible QUIC trust and routing policy.
  - **Evidence** Conformance, Interop, Reload, Security, Exhaustion, Performance.
  - **Definition of Done** Verify multiplexed upstream requests, consumption-driven credit, stream isolation, trust rotation, independent QUIC ticket scope, resumption and rejection of unsafe early data. Pass shared semantics with independent servers.

- [ ] **M10.04 — Qualify the full multiprotocol release.** <a id="m10-04"></a>
  - **Depends on** [M6.04](#m6-04), [M7.02](#m7-02), [M8.01](#m8-01), [M8.02](#m8-02), [M9.02](#m9-02), [M10.02](#m10-02), [M10.03](#m10-03).
  - **Blocker or constraint** Requires target systems, independent peers and preregistered soak limits.
  - **Evidence** Real ring, Conformance, Interop, Reload, Shutdown, Security, Exhaustion, Performance, Soak.
  - **Definition of Done** Pass all nine HTTP ingress/upstream pairings and the mixed TCP, UDP, H1, H2 and H3 resource-isolation profile. Complete the integrated seven-day soak with bounded resources, queues, latency and documented recovery. Archive artifacts, configuration, supported dependencies and runbooks before release.

## M5 TLS implementation plan

**Historical engineering record.** The dated experiments, original assumptions and decisions below retain their original scope. Previously open items point to their current acceptance owners in the [active backlog](#active-development-backlog).

M5 covers inbound HTTP/1 TLS termination on listeners with a named certificate set and outbound TLS for HTTP/1.1 reverse-proxy upstreams. The ingress path reuses `Http1Conn`, the sans-I/O `ServerSession` and the existing Exchange handlers. Higher HTTP versions remain in M8/M10. [Roadmap M5](docs/ROADMAP.md#m5--tls-3-wk)

### M5.0 Resolve scope and feasibility

- [x] Set the M5 ingress scope to HTTP/1 listeners with a certificate-set binding. Raw L4 relay stays byte-transparent. Client-certificate authentication and SNI-based L4 routing are deferred beyond M5. The config validator rejects TLS bindings on other listener protocols. Outbound TLS for HTTP/1.1 reverse proxying is tracked in [M5.6](#m56-add-tls-to-http11-upstreams). [Schema and validation evidence](#m52-prepare-and-publish-certificate-generations) · [CertificateLoader.cpp](src/coring5/config/CertificateLoader.cpp)
- [x] Record the build and listener requirements. Coring5 requires OpenSSL 3.0 or newer at build time, with mandatory SSL and Crypto linkage through `coring5_tls` for `coringd`, including plaintext-only configs. Operators opt in per HTTP/1 listener with `tls` and a positive restart-only TLS session limit. [CMake](src/coring5/CMakeLists.txt) · [TLS status](CORING5_GUIDE.md#tls-status)
- [x] Set the implemented handshake and routing policy. Use TLS 1.3 with the linked OpenSSL's default cipher suites and groups and automatic OpenSSL config loading disabled. Select only HTTP/1.1 via ALPN, accept an absent offer and reject an offer without `http/1.1`. Match exact ASCII DNS SNI names case-insensitively within the listener set and use its required default for absent or unmatched SNI. A valid HTTP Host may differ from SNI. The HTTP layer routes each request by Host and target, while SNI selects the certificate and scopes tickets. [OpenSsl.cpp](src/coring5/tls/OpenSsl.cpp) · [Http1Conn.cpp](src/coring5/proto/http1conn/Http1Conn.cpp) · [Live policy evidence](#bounded-acceptance-run-2026-11-25)
- [x] Set kept-listener reload policy. A kept socket can change certificate sets or switch between plaintext and TLS for new accepts after successful preparation. Existing connections retain the transport and pinned certificates selected at accept. Changing the startup TLS capacity requires a restart. [Reload evidence](#follow-up-tls-resources-on-reload)
- [x] Set ticket and early-data policy. Tickets expire after one hour. Keys rotate hourly and can decrypt for one more hour to renew valid tickets. Resumption works across workers within the stable listener ID and exact case-insensitive SNI offer, including separate scopes for absent SNI and each unmatched name. Every successful reload with active TLS invalidates old tickets, covering certificate and security-policy changes as well as route-only reloads. Stateful caching and early data are disabled. [Ticket policy and evidence](#m54-add-rotating-session-tickets)
- [x] Set TLS pool ownership and lifecycle. Each worker shares one fixed TLS slot pool across its listeners within the startup HTTP/1 capacity, with a configured limit of up to 64. Control prepares certificate and ticket generations before publish, and workers prepare their transport pool and OpenSSL thread state on first enable. Workers create session backends at accept under the arena quota. Slots return after backend teardown and final counted I/O. Retired worker arenas stay reusable until thread cleanup and deferred frees leave zero live blocks. [Gate 1 decision](#gate-1-i7-policy-decision) · [Lifecycle and reload evidence](#m53-wire-https-into-the-http1-connection-lifecycle)
- **Historical open item, now [M5.10](#m5-10).** Approve and qualify a pinned OpenSSL deployment build and provider policy against Gate 1. The CMake minimum is a build requirement. The prior measurements cover the host OpenSSL 4.1.0 build with its built-in default provider. Production worker and TLS sizing, allocation and synchronization behavior, and arena reclamation remain open in [M5.1 deployment qualification](#deployment-qualification).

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

#### Deployment qualification

This closeout found no approved production TLS profile in the repository or
service config. [The service unit](deploy/coringd.service) points to
`/etc/coring/coring.toml`, which was absent on this host. The checked-in
[service config](deploy/coring.toml) and [proxy example](deploy/coring.example.toml)
are plaintext and default to zero TLS slots. Keep that deployment setting
until qualification is complete.

The [shared-lock and worker arena follow-up](#m51-shared-lock-and-worker-arena-follow-up-2026-11-28)
records the certificate-cache fix and the remaining OpenSSL blockers.

##### Proposed qualification profile

This is one staging candidate for approval. The repository contains no
approved production HTTPS build, host, sizing, traffic or stall limit.

| Input | Status | Value |
| --- | --- | --- |
| TLS and I7 policy | Approved | M5.0 TLS 1.3 and HTTP/1.1 policy, stateless tickets, early data disabled, fixed OpenSSL pools, zero data-path system-heap allocation or fallback, and no shared worker data-path locks. |
| OpenSSL reference candidate | Proposed | CachyOS/Arch `openssl 4.1.0-1`, Linux x86-64, shared `libssl.so.4` build ID `54cec09d68e60c16f4977527b25b3b7fdcf1d301` and `libcrypto.so.4` build ID `af70e52e88e4415d16a13eabeb62593d4fcc3ce7`. Built-in default provider 4.1.0 only, automatic config loading disabled. The recorded shared locks already fail Gate 1 for this reference build. |
| Deployable binary and dependency pin | Missing | Coring revision and release binary IDs, an OpenSSL build that resolves the lock finding, package/source revision, patches and build options, hashes and build IDs of mapped libraries, and the approved provider/module versions, hashes and runtime configuration. Carry forward the proposed provider policy only if it qualifies on the final build. |
| Host and placement | Proposed | Dedicated bare-metal Linux host with real `io_uring`, two workers on separate physical cores on the NIC's NUMA node, one RSS queue and matching IRQ affinity per worker, control on a separate physical core, and an off-host generator with at least four available cores. Use a fixed performance frequency and record SMT and mitigation settings. |
| Target identity and CPU assignments | Missing | Server and generator IDs, kernel and libc, CPU model and microcode, exact worker and control CPU IDs, NIC/driver/firmware, NUMA/IRQ/RSS mapping, network path/MTU and service fd/memlock limits. |
| Capacity | Proposed | Per worker, 128 connection slots with 128 reserved for HTTP/1, 32 TLS slots, 256 provided buffers of 16 KiB, and 16 MiB relay storage. OpenSSL charges 256 KiB per TLS slot within a 10 MiB worker arena, including 2 MiB headroom, with a separate 16 MiB process control arena and at most four certificate generations. The TLS transport maps 3,162,112 B per worker plus slot metadata, using 32 KiB each for ciphertext ingress and egress, 16 KiB each for plaintext write and ciphertext send, and a shared 16 KiB read scratch. |
| Endpoints and certificates | Proposed | One HTTPS listener with a default P-256 leaf and a named P-256 leaf, one intermediate per chain, verified SNI/hostname, default TLS cipher suites and groups, and access logging disabled. |
| Deployment fixtures | Missing | Listener and SNI inventory, representative chain/key algorithms and lengths, route/upstream response profile, runtime TOML, client trust bundle and valid replacement/bad-material fixtures for the target. |
| Mixed offered load | Proposed | Open loop, across both workers, 200 full and 300 resumed new connections/s (40/60), plus 2,000 HTTP requests/s over 32 established keep-alive connections. Churn connections serve one GET and close cleanly. Count keep-alive replenishment within the new-connection rates and seed tickets before measurement. Use TCP_NODELAY, 1 KiB and 64 KiB responses (90/10), small GET heads, and peer-requested KeyUpdate on 1% of established requests. Run all streams concurrently. |
| Measurement and sizing criteria | Proposed | Fresh daemon per repetition, 30 s warm-up, 120 s measured, five repetitions. At least 25% spare charged capacity in each arena and slot quota during normal load, including across the maximum live certificate set, and sufficient contiguous space for the largest required charged request in its arena. |
| Work and retirement limits | Missing | Maximum allocator nodes per scan and scan ns, maximum allocator and TLS work per loop (calls/bytes and time), and either an approved reclamation deadline or an approved residual byte/block cap and release event. |
| Production p99.9 | Missing | Approve the numeric loop-work limit in ns, the mixed workload and measurement window, and comparison against the log2 bucket upper bound. The historical 2,097,152 ns loopback measurement remains a regression reference. |

- **Historical open item, now [M5.10](#m5-10).** Measure peak worker, session and control arena storage, fragmentation (total free bytes and largest free block), allocator scan cost and queued handshake and record bytes under representative load. Use the results to approve the deployed pool sizes and per-iteration work limits.
- **Historical open item, now [M5.10](#m5-10).** Instrument OpenSSL hooks and outside-hook C/C++, provider and OS allocation paths. Cover accept and backend creation, full and resumed handshakes with tickets, first and steady-state record I/O, write retries, KeyUpdate, alerts, shutdown and teardown. Verify fixed-pool service with zero data-path system-heap allocation, pool growth and heap fallback.
- **Historical open item, now [M5.10](#m5-10).** Resolve the shared libcrypto rwlocks observed across workers. Verify provider, RNG, error-state and reference-lifetime synchronization against the lock-free worker data-path rule on the pinned build.
- **Historical open item, now [M5.10](#m5-10).** Force slot, worker arena, session quota and cold and warm control arena exhaustion. Verify counted rejection or close, continued service on rejected reload or rotation, reuse after pressure, and retirement across disable/re-enable. Identify the owners and lifetimes of retained worker arena blocks and establish bounded reclamation or approve a bounded retention policy.

##### Qualification checks and pass criteria

Pin the release binary and its loaded libraries for every run. Use
instrumented replicas for allocation, lock and fault evidence. Match
their source, provider, config and topology to the release run and save
the diagnostic patch, tool versions, commands and output with the
profile. The earlier scratch probes are described in the historical
evidence. The checked-in mixed runner and the covered diagnostic probes
are documented in [the guide](CORING5_GUIDE.md#mixed-https-and-openssl-audit-smoke).

| Gate | Reuse and remaining evidence | Pass criteria |
| --- | --- | --- |
| M5.0/M5.1 build and provider identity | `coringd --check-config`, ELF IDs/hashes, loaded-object maps, and in-daemon provider enumeration after TLS preparation and under load. The CLI provider list alone covers the CLI's configuration. | Binary, loaded SSL/Crypto and provider identity and configuration match the approved manifest. Check allocator hook registration occurs before the first OpenSSL allocation. |
| M5.1 heap and fallback | Count hook malloc/realloc/free, failed calls, owners and system allocations by worker TID and phase. Audit the pinned libraries and trace C/C++ allocation, aligned allocation, libc-internal and provider entry points, and memory syscalls including `brk`, `mmap` and `mremap`. Include accept, full/resumed with ticket issue/decode, first and steady record reads/writes, retries, KeyUpdate, alerts, EOF, shutdown, teardown and fault recovery. Attribute mailbox allocations during overlap with reload. The historical interposer missed internally bound libc calls and observed a mailbox allocation. | Positive controls hit each probe and event loss is zero. Every worker allocation is accounted for. Zero data-path system-heap allocations, runtime pool growth and heap fallback, including after failure. Record fixed-size prep mappings and control work by phase. Any uncovered allocation path keeps the gate open. |
| M5.1 arena peaks and fragmentation | Add fixed-size diagnostic counters at charge/free, including alignment, headers and growing-realloc overlap. Log worker, slot and control peaks, free bytes, largest free extent and block count at peak and over churn, and queue high-water marks for handshake and record ingress, egress, plaintext staging and send. Sample fragmentation outside timed scans. Exercise the maximum certificate catalogue and retained generations for the approved profile. | Normal load has zero arena/quota failures, meets approved headroom and contiguous-space criteria, and stays within all transport and arena bounds. Forced realloc failure preserves the old data and charge. Headroom and certificate inventory require approval. |
| M5.1 allocator scan and worker work | Instrument `Arena::allocate` and the contiguous-space check for visited nodes, maximum scan length/time and per-iteration totals. Correlate TLS pump calls and bytes with peak loop work. Include fragmented and exhausted arenas and report timing with probe overhead identified. The local maxima give observations for that workload. | Worst observed scan and per-iteration work stay within approved limits, including failure paths. Record the structural upper bound from fixed capacity and eligible free blocks. Work limits require approval. |
| M5.1 synchronization | On both workers capture lock/once call sites and object addresses for provider fetch/cache, RNG, error state and reference lifetimes, including accept, ticket handling, KeyUpdate, teardown and overlapping reload. Cross-check with syscall/off-CPU traces. The local shared rwlocks remain a blocker even without matching futex waits. | Zero accesses requiring shared locks on the worker data path. Classify once fast paths and worker-local synchronization and account for cold initialization. Resolve the observed rwlocks on the pinned build and rerun. |
| M5.1 exhaustion and reclamation | Reuse the two `Reload.Tls*` cases, `OpenSslWorkerArena.DeferredForeignFreeKeepsRetiredArenaReusable` and the TLS FakeRing tests. On the target, hold all slots and separately fill the worker arena, session quota and cold/warm control arena with real charged blocks. Repeat across disable/re-enable, delayed final CQEs and deferred frees. Keep a verified HTTPS session and valid ticket through rejected reload/rotation, then release pressure and retry. Inventory survivors by allocation site, owner and lifetime after thread stop and final generation retirement. | Extra accepts shed with the expected counters, failed workers close through counted I/O, valid service and tickets survive rejected control work, and retries succeed. Zero stale own-op events, no live connections after drain and all provided buffers returned. Reuse succeeds without growth. Retired arenas unmap by the approved deadline or every retained block has an approved bounded charge, owner and release event, with zero growth over repeated retirement/reuse. The local residual blocks still need attribution and a reclamation decision. |
| M5.1 TLS paths | Reuse `TlsTickets`, the trusted HTTPS demo and FakeRing fragmentation, short-send and fatal-alert checks. On the pinned server, run verified full and explicitly ticket-resumed connections and a slow reader to drive record write retry. Use a TLS 1.3 OpenSSL peer with requested KeyUpdate (`s_client -msg`, interactive `K` after handshake) before application data, in both handshake modes. Exercise close-alert exchange and the alert/timeout paths with the audit probes active. | Client confirms expected full or resumed mode, ALPN and verified hostname/chain. Expect both directions of KeyUpdate, byte-exact HTTP responses across retry and KeyUpdate, and the expected alerts and bounded teardown on error. Zero unexpected failures or fallback, with allocation and lock coverage for every phase. |
| M5.5 production loop stalls | Run the approved mixed load on the uninstrumented deployment release. Record offered, started, completed, reused, failed and missed launches, full/resumed handshakes/s per worker core, achieved HTTP rates, worker distribution and `coringctl stats` before and under load and after drain. Export/read raw per-worker loop histogram buckets at both measurement boundaries for a windowed result. The CLI exposes the maximum of cumulative worker quantiles, which include warm-up and cannot be differenced. | Each valid repetition reaches the approved offered mix with zero missed launches and unexpected failures, rejections or ring pressure. Both the in-load `coring_loop_ns_p999_upper_bound_max` and the maximum worker p99.9 from window bucket deltas must be at or below the approved ns limit. Use the same bucket upper-bound rule as Coring. Require samples on every target worker. Profile over-budget iterations and attribute them to TLS, allocator, scheduler or other worker work before revisiting inline ownership. The window and numerical limit still need approval. |

##### Fast qualification preparation (2026-11-28)

- **Passed.** Scratch `coring5-debug` configure/build exited 0 with
  `CORING5_WERROR=ON` and `CMAKE_COMPILE_WARNING_AS_ERROR=ON`. GCC 16.2.1,
  liburing 2.15 and OpenSSL 4.1.0 were used on Linux 7.3.3-1-cachyos.
  The SSL and Crypto ELF build IDs matched the proposed reference.
  `python3 tools/check_layering.py` exited 0 with 117 files and zero
  violations. Both checked-in TOMLs passed `coringd --check-config` and
  `/etc/coring/coring.toml` was absent.
- **Initial failures and retry.** The initial 15-case selection passed
  in 0.27 s. Two expanded 17-case runs each exited 8 with 16 passes
  and `Reload.TlsPolicyChangeDuringTicketRotation` failing at its first
  `SSL_connect`. The case passed five isolated repeats. A scratch
  interposer caught both real-ring test clients failing after
  `SSL_connect` returned -1 with `EINTR`, `SSL_ERROR_WANT_READ` and an
  empty OpenSSL error queue. The blocking test clients now retry
  interrupted handshake I/O for WANT_READ/WANT_WRITE. Other failures
  still reach the assertions.
- **Final CTest.** Rebuilding only `coring5_it_reload` exited 0. The
  17-case selection below passed in 0.27 s with a 15 s case timeout
  (15 unit/FakeRing and two real-ring). Both `Reload.Tls*` cases also
  passed ten consecutive repetitions each with
  `--repeat until-fail:10` in 1.67 s. Both CTest commands exited 0.
- **Live smoke.** The guide's trusted one-worker HTTPS demo and the
  added scratch `s_client -msg` KeyUpdate check exited 0. Full and
  explicitly resumed TLS 1.3 connections verified the peer, exchanged
  KeyUpdate in both directions and returned HTTP 200 and the expected
  body. After five accepts and 62 loop iterations, stats reported
  `coring_loop_ns_p999_upper_bound_max 1048576`, zero live connections,
  rejections, accept errors, stale events, SQ-full, CQ overflow and
  buffer exhaustion, and 256 free buffers. The histogram result
  verifies the CLI path for this short smoke.
- **Consistency.** `git diff --check`, Bash syntax checks for both
  qualification command blocks, and comparisons against the starting
  checklist, historical evidence and working-tree edits all passed.
- **Skips.** Zero CTest skips. Production profiling and fault injection
  on the pinned build, the mixed load gate, a policy rescan, long runs,
  soaks and extended fuzzing were outside this run. No deployment gate
  was completed.

Build, CTest, diagnostic and smoke logs are in
`/tmp/coring5-m5-qual.z4Or6D`. Command output was capped at 60 displayed
lines and exit status was preserved.

##### Qualification run inputs and commands

Approval is needed for the final Coring and OpenSSL/provider manifest,
the target machines and exact CPU/NIC placement, the TOML and fixed
capacity values, the certificate and route fixtures, the offered rates,
mix/concurrency and repetition window, the arena headroom and allocator
work limits, the reclamation deadline or retention cap and lifetime,
and the worker-loop p99.9 limit in ns. Keep the shipped TLS capacity at
zero until Gate 1 and M5.5 pass.

Run from the same source revision as the approved artifact. Use
`run_log` from the [guide](CORING5_GUIDE.md#build-and-test-under-tmp).
The first block is runnable locally and remains a prerequisite on the
target, with both real-ring tests required to run.

```bash
set -euo pipefail
out=$(mktemp -d /tmp/coring5-m5.XXXXXX)
run_log "$out/layering.log" python3 tools/check_layering.py
run_log "$out/config.log" cmake --preset coring5-debug -B "$out/debug" \
  -DCORING5_BUILD_TESTS=ON -DCORING5_WERROR=ON -DCMAKE_COMPILE_WARNING_AS_ERROR=ON
run_log "$out/build.log" cmake --build "$out/debug" --parallel 4 --target \
  coringd coringctl coring5_unit_obs coring5_unit_tls_ticket \
  coring5_unit_worker_fake coring5_it_reload
run_log "$out/ctest.log" ctest --test-dir "$out/debug" \
  -R '^(Histogram|Metrics|TlsTickets|OpenSslWorkerArena|Worker.*Tls.*)\.|^(WorkerRingTest\..*Tls|Reload\.Tls)' \
  --no-tests=error --output-on-failure --timeout 15
```

For production evidence, `M5_BIN` is the directory containing the pinned
release executables and `M5_CONFIG` is the approved staging TOML.
`M5_SUMS` is its input checksum manifest and `M5_PROFILE` records the
approved values, including stage timeouts and repetition count.
The local interfaces are `M5_AUDIT=tools/m5_audit.sh` and
`M5_MIXED_RUN=tools/m5_mixed_run.sh`. Both take a profile and an output
directory. The audit also takes `M5_AUDIT_BUILD` in its environment.
The local audit exercises the covered probes and fault checks and exits
nonzero while required coverage or criteria are unmet. The mixed
runner starts a fresh daemon, checks the configured ELF identities and
both loop bounds, and verifies drain. Production still requires
release provider attestation, off-host coordination, KeyUpdate and
keep-alive replenishment in the offered mix. Set `qualification = true`
for a deployment profile so unsupported qualification cannot pass.
Within each trial use `coringctl --socket "$sock" status` and
`coringctl --socket "$sock" stats` for the boundary and in-load captures,
then `coringctl --socket "$sock" shutdown` after drain evidence. The raw
bucket snapshot and the rate/reuse assertions are runner requirements.
For an over-budget replay, run
`perf record -g -t "$worker_tid" -o "$trial_dir/worker.perf.data" -- sleep "$sample_seconds"`
while the same mixed load is active, with timestamps for slow iterations.
Save the profile as diagnostic evidence alongside the release trial.

```bash
export M5_BIN M5_CONFIG
: "${M5_BIN:?}" "${M5_CONFIG:?}" "${M5_SUMS:?}" "${M5_PROFILE:?}"
: "${M5_AUDIT:?}" "${M5_MIXED_RUN:?}" "${M5_REPETITIONS:?}"
: "${M5_AUDIT_TIMEOUT:?}" "${M5_TRIAL_TIMEOUT:?}"
run_log "$out/pin.log" sha256sum -c "$M5_SUMS"
run_log "$out/target-config.log" "$M5_BIN/coringd" --config "$M5_CONFIG" --check-config
mkdir "$out/audit"
run_log "$out/audit.log" timeout "$M5_AUDIT_TIMEOUT" \
  bash "$M5_AUDIT" "$M5_PROFILE" "$out/audit"
failed=0
for ((trial=1; trial<=M5_REPETITIONS; trial++)); do
  mkdir "$out/trial-$trial"
  run_log "$out/trial-$trial.log" timeout "$M5_TRIAL_TIMEOUT" \
    bash "$M5_MIXED_RUN" "$M5_PROFILE" "$out/trial-$trial" || failed=1
done
test "$failed" -eq 0
```

#### Bounded OpenSSL qualification run (2026-11-25)

Commit `7cdab224d2e78932dc4b6ac47a68bfdba207937c` linked the host
`/usr/lib/libssl.so.4` and `libcrypto.so.4` from the CachyOS/Arch
`openssl 4.1.0-1` package on Linux 7.3.3-1-cachyos with glibc 2.44. The
ELF build IDs were `54cec09d68e60c16f4977527b25b3b7fdcf1d301` (SSL) and
`af70e52e88e4415d16a13eabeb62593d4fcc3ce7` (crypto). The daemon disabled
automatic OpenSSL config loading and enumerated only the built-in default
provider, version 4.1.0. The loopback peer verified the P-256 certificate
and hostname. TLS 1.3 negotiated `TLS_AES_256_GCM_SHA384` and
`X25519MLKEM768`. There was no installed Coring5 service config or pinned
production HTTPS profile on this host. The checked-in service config
validated as plaintext with the default zero TLS slots.

**Capacity and scan cost.** Two one-worker runs each held 32 TLS connections
at a time for three batches. Each batch attempted one extra connection
while the slots were held. Each successful connection sent a 6,128-byte
request with a requested KeyUpdate and verified the 262,144-byte response
and the server's KeyUpdate. The resumed run first obtained a ticket with
a full handshake. Probes in a scratch copy counted aligned charges with
64-byte block headers, transient realloc overlap and free-list visits.
Free bytes and largest free block were sampled at peak arena charge.

| Profile | Peak worker charge, B | Peak slot charge, B | Free bytes / largest block / block count at peak | Scans / nodes visited / max nodes in one scan | Max observed scan wall time |
| --- | ---: | ---: | --- | --- | ---: |
| 96 full | 2,213,392 | 115,952 | 8,271,600 / 7,492,928 / 321 | 81,340 / 84,415 / 9 | 74,960 ns |
| 96 resumed + seed | 2,193,168 | 115,392 | 8,291,824 / 6,808,176 / 337 | 77,438 / 81,124 / 16 | 134,680 ns |

Free bytes outside the largest block at these peaks were 778,672 and
1,483,648 B. The two-worker syscall-traced run saw up to 27 visited nodes
in one scan. The wall samples include scheduling and probe overhead.
These short workloads give observed costs and fragmentation, with no
worst-case scan or latency bound. The one-certificate control arena
peaked at 1,081,824 B, with 15,695,168 B free and a 15,657,984 B largest
block at peak.

**Hook calls and queued bytes.** The following totals include null
free calls. The read probe attributed work after receipt of the peer
KeyUpdate message to the KeyUpdate row.

| Worker phase | Full malloc / realloc / free | Resumed + seed malloc / realloc / free |
| --- | --- | --- |
| Thread preparation | 81 / 0 / 106 | 81 / 0 / 106 |
| Accept backend creation | 2,496 / 0 / 16,416 | 2,522 / 0 / 16,587 |
| Handshake | 61,391 / 578 / 132,545 | 57,337 / 584 / 122,993 |
| Record read | 864 / 96 / 19,392 | 770 / 96 / 13,191 |
| KeyUpdate read | 5,280 / 0 / 13,536 | 5,376 / 0 / 13,728 |
| Record write | 10,848 / 96 / 126,720 | 10,995 / 96 / 127,989 |
| TLS shutdown | 380 / 0 / 18,840 | 357 / 0 / 17,193 |
| Backend teardown | 0 / 0 / 24,960 | 0 / 0 / 25,220 |
| Thread stop | 0 / 0 / 105 | 0 / 0 / 105 |

There were zero hook failures in either normal profile. Peak queued
handshake input was 1,506 B full and 1,793 B resumed-profile. Handshake
output and send staging each reached 1,840 B. Peak record input was
6,150 B full and 6,177 B resumed-profile, output reached 16,406 B and
send staging reached 16,384 B in both. With a scratch 128-byte egress
span, one full seed plus four resumed connections completed with 56
handshake and 10,245 record-write `WANT_WRITE` results, zero record-write
`WANT_READ` results and exact response bytes. The normal profiles saw
zero record-write retries. FakeRing checked fragmented handshake input
and the unchanged suffix after a short ciphertext send.

**Outside hooks and synchronization.** The worker probe counted zero
interposed C heap/aligned allocation or mapping calls during backend
creation, handshake, record I/O, backend teardown and thread stop,
including the forced worker failures. The wider worker-loop probe
attributed one C++ allocation per worker in each normal profile to the
control mailbox inbox vector. A separate two-worker `strace` 7.3 run
saw zero worker memory syscalls between TLS preparation and shutdown
while completing 24 full, 24 resumed and one seed connection. These
measurements cover the observed paths and APIs. In particular, the
interposer cannot observe allocator calls bound internally to libc.

The full and resumed-profile handshakes respectively called libcrypto's
pthread read lock 3,413 and 2,978 times, write lock 34 and 36 times, and
`pthread_once` 33,130 and 30,902 times. KeyUpdate reads took 288 read
locks in each profile. In the traced two-worker run, the TLS operations
on both workers accessed 11 of the same rwlock objects. No traced futex
address matched those lock objects in that run. Each worker made two
`pthread_setspecific` calls during RNG/error-state preparation and two
during `OPENSSL_thread_stop`, with zero such calls in the measured TLS
operations. Shared rwlocks on TLS operations violate the current
lock-free worker data-path rule even when the calls stay in userspace.

**Exhaustion and retirement.** Both 32-slot profiles recorded three
slot rejections and reused capacity. Separate fault probes held all
worker free blocks or all remaining session quota just before the first
ClientHello was processed. Each produced eight failed hook calls, one
counted overloaded close and two subsequent successful connections.
The clean daemon also passed 64 resumed connections with KeyUpdate and
two expected slot rejections. The successful runs returned to zero
live connections, stale events, SQ-full, CQ overflow and accept errors,
with all provided buffers free. The worker pressure runs returned to
the same post-retirement charge as the full profile.

Actual worker arena reclamation remained incomplete. After thread
stop, the normal full and resumed profiles retained 11,584 B in 95
blocks and 12,160 B in 99 blocks respectively. After the control
catalogue cleared and reclaim collected deferred frees, 10,912 B in
88 blocks and 11,488 B in 92 blocks still held their worker mappings.
Three disable/re-enable cycles on a kept listener all acked and served
fresh HTTPS, reusing the arena with a stable 11,488 B residual charge
after each retirement retry. These checks do not establish the owners
or eventual release of every retained block before process exit.

A separate control-side probe filled the arena with real arena blocks
before preparing a reload candidate. The daemon exited with SIGSEGV
instead of rejecting the candidate and continuing to serve. GDB
showed recursive `CRYPTO_malloc` → `ERR_new` → `CRYPTO_zalloc` →
`CRYPTO_malloc` while the control thread attempted to allocate
OpenSSL error state. This probe predates the fix recorded in
[Control-arena exhaustion on reload](#control-arena-exhaustion-on-reload).

**Sizing decision.** Retain the measured local profile of 32 slots per
worker within 128 connection slots, 256 KiB of OpenSSL quota per TLS
slot, a 10 MiB OpenSSL worker arena (including 2 MiB fixed headroom)
and a 16 MiB OpenSSL control budget. With 16 KiB receives, the transport
maps 3,162,112 B per worker for 32 slots, including the shared 16 KiB
plaintext read scratch. The slot spans are 32 KiB each for ciphertext
ingress and egress and 16 KiB each for plaintext write and ciphertext
send. Keep those reservations for local testing. No production HTTPS
pool size is approved. Keep the checked-in deployment at zero TLS
slots and leave M5.0/M5.1 qualification open pending shared-lock
resolution, exhaustion qualification and a reclamation decision on a
pinned production build and certificate/workload profile.

**Verification and skips.** The clean scratch `coring5-debug` build
under `/tmp` used `CORING5_WERROR=ON` and
`CMAKE_COMPILE_WARNING_AS_ERROR=ON`. The layering checker scanned 117
files with zero violations. The final focused CTest run passed 14 of
14 (12 unit/FakeRing and two real-ring) in 0.25 s, with zero skips. One
earlier 14-case run failed `Reload.TlsPolicyChangeDuringTicketRotation`
at its first `SSL_connect`; that case passed five isolated repeats and
the final focused run. The intermittent error remains unexplained.
Production-only checks (actual deployment binary, providers and traffic
profile) were unavailable. Long tests, fuzzers and multi-minute
benchmarks were outside this run.

Skeleton verification used the `coring5-debug` preset in a scratch directory under `/tmp`. `coring5_tls` built with `CORING5_WERROR=ON`, and the layering checker scanned 107 files with zero violations. No executed check skipped. CTest, real-ring checks, fuzzing, and benchmarks were outside this run.

#### OpenSSL implementation

- `start_openssl` validates the control and worker byte budgets, slot count, per-slot quota and aggregate size. It maps and prefaults the storage before installing the process-wide hooks. OpenSSL and its arenas live through process-exit cleanup. Bind each worker to its reserved arena before creating backends, and release its OpenSSL thread state after destroying the last backend.
- Allocation sizes include alignment and block headers. The worker's slots share its fixed arena, with a byte quota per slot. The allocator coalesces free blocks and cleanses released payloads. A growing realloc charges both blocks until the copy succeeds. Failure preserves the old block. Foreign-thread frees are deferred to the allocation owner for collection, and foreign-thread realloc fails with the original block intact. Live blocks retain their quota charge through slot reuse. Slot, arena, or quota exhaustion returns `Overloaded` from backend operations. Startup failure after installing the hooks requires a restart.
- The custom BIO borrows the slot's ingress and egress queues for one OpenSSL call at a time. Full output queues request write credit. Drained ingress becomes EOF only after the transport reports it. `TlsSession` retains a write span through retries and cleanses bytes when consumed or discarded. `TlsSendBuffer` retains the unsent ciphertext suffix through short completions.
- The standalone context loads one PEM certificate chain and matching unencrypted key on the control thread. The prototype uses TLS 1.3, selects HTTP/1.1 when offered, rejects an ALPN offer without HTTP/1.1, and accepts an absent offer. The session cache, tickets, early data, and automatic OpenSSL config loading are disabled for this prototype. CMake requires OpenSSL 3.0 or newer to build `coring5_tls`. The deployment version and policies remain open.

Backend verification used the `coring5-debug` preset under `/tmp` with `CORING5_WERROR=ON` and OpenSSL 4.1.0. `coring5_tls` and `coringd` built, and the layering checker scanned 111 files with zero violations. A scratch in-memory check passed with and without UBSan instrumentation of the Coring TLS code. It covered fragmented handshakes and records, short ciphertext completions, write retries, clean shutdown, truncation, late hook rejection, realloc preservation, and quota exhaustion during setup and handshake. No executed check skipped. CTest, real-ring checks, fuzzing, and benchmarks were outside this run.

#### Control-arena exhaustion on reload

- [x] Reject a reload when the control arena cannot initialize OpenSSL's
  error queue on a cold thread or satisfy certificate preparation on a warm
  thread. Keep the published certificate generation, listeners and tickets
  serving and retry successfully after capacity returns.

OpenSSL 4.1 can report a failed allocation after the hook returns, then try
to allocate its thread-local table before installing its error recursion
sentinel. Before the first certificate or ticket preparation on an attached
control thread, require 16 KiB of contiguous space in its fixed arena and
initialize the error queue there. Allocation hooks reject reentry and
exhaustion with allocation failure. Certificate and ticket preparation
return `Overloaded` before publishing a candidate. There is no heap fallback.

The out-of-tree `coring5-debug` build of `coringd` and `coring5_it_reload`
passed with OpenSSL 4.1.0, `CORING5_WERROR=ON` and
`CMAKE_COMPILE_WARNING_AS_ERROR=ON`. The layering checker scanned 117 files
with zero violations. The only CTest case run,
`Reload.TlsPolicyChangeDuringTicketRotation`, passed on a real ring. It held
the arena's free blocks through cold and warm reload attempts and a warm
ticket rotation attempt. It checked that the rejected reloads kept the
published snapshot, that an established HTTPS connection could serve
another request, and that new connections still received the old certificate
and could resume. Releasing the blocks restored available capacity and the
next reload published the replacement certificate. Skips were zero. Long
tests, fuzzers and benchmarks were outside this run.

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

- [x] Run the focused sans-I/O, FakeRing and real-ring checks needed by M5 with `-Werror` and zero layering violations. Record skipped cases and run the real-ring gate on an `io_uring`-capable host. Provide a repeatable HTTPS demo with a trusted local test CA and document the implemented config in the guide.
- [x] Record `openssl s_client` results for SNI certificate selection, wrong-name verification failure, ALPN and resumed sessions.
- [x] Require a clean `testssl.sh` result against the agreed TLS policy. Record the scanner version, policy and results.
- [x] Rotate certificates on a kept listener during continuous **full** handshakes. Require zero failed handshakes, valid old/new certs during the worker transition, and only the new cert for full handshakes started after a successful ack. Keep an established HTTPS stream or keep-alive connection active across the reload and verify it still works. Repeat with bad material and verify the prior generation remains active.
- [x] Record bounded full and resumed handshakes/s per core, workload and configuration, and the worker loop-stall histogram (`coring_loop_ns_p999_upper_bound_max`) under inline handshake load. [Benchmark methodology](docs/BENCHMARKING.md)
- [x] Decide whether the bounded inline measurements warrant a helper-thread ownership proposal for M5.

#### Bounded acceptance run (2026-11-25)

- **Build and tests.** Commit `7cdab224d2e78932dc4b6ac47a68bfdba207937c`,
  Linux 7.3.3-1-cachyos, GCC 16.2.1, CMake 4.4.5, liburing 2.15, and OpenSSL
  4.1.0 with the default provider. Scratch `coring5-debug` used
  `CORING5_WERROR=ON` and `CMAKE_COMPILE_WARNING_AS_ERROR=ON`. CTest passed
  34 of 34 with a 15 s per-case timeout. The 27 unit cases included the
  sans-I/O engine ticket tests with a socket-pair peer, config validation,
  FakeRing fragmentation, short sends, timeout, SQ-full, fatal-alert drain,
  TLS resource staging and retirement, and the deferred arena-free check.
  All seven real-ring reload cases ran and passed. CTest skips were zero.
  The layering checker scanned 117 files with zero violations. The guide's
  HTTPS demo ran verbatim, including trusted curl, full and resumed
  `s_client` requests, and clean shutdown. Command logs were capped at 60
  displayed lines with exit status preserved.
- **Live policy.** OpenSSL `s_client` 4.1.0 trusted the local test CA and
  verified the P-256 leaf for `www.coring.test` (serial 201). Absent and
  unmatched SNI selected the default leaf (serial 101). With
  `-verify_return_error`, the wrong hostname produced `hostname mismatch`
  and exit 1. The client negotiated ALPN `http/1.1`, accepted absent ALPN,
  and received the expected alerts for TLS 1.2 and an h2-only ALPN offer.
  The full and saved-ticket connections negotiated TLS 1.3,
  `TLS_AES_256_GCM_SHA384` and `X25519MLKEM768`. The second reported
  `Reused, TLSv1.3`. Forcing each of AES-128-GCM, AES-256-GCM and
  ChaCha20-Poly1305 also succeeded. Cipher and group selection use the
  linked OpenSSL defaults. Stateful caching and early data are disabled.
  Tickets are scoped to listener and SNI, have a one-hour lifetime, and use
  hourly key rotation with an additional hour for renewal of valid tickets.
  Offering the pre-reload ticket after reload produced a full handshake
  with the new leaf (serial 202). `testssl.sh` was absent during this
  run, so the scan was skipped. See the
  [follow-up TLS policy scan](#bounded-tls-policy-scan).
- **Kept-listener rotation.** Two Debug workers on CPUs 3 and 2 served
  eight continuous loopback clients on CPUs 4 and 5. Each connection
  verified the CA and hostname, checked the leaf fingerprint, asserted a
  full handshake, fetched a 200 response and exchanged TLS close alerts.
  All 1,872 attempts succeeded. Before reload, 651 received the old leaf.
  During the 8.07 ms command/ack window, eight overlapping handshakes
  received the old leaf and four received the new leaf. Both listener
  socket inodes were preserved, and reload returned `acked=true` with zero
  listener additions or removals. All 1,209 handshakes started after ack
  received the new leaf, including 626 started before the bad-material
  attempt. Reload with a
  mismatched key returned a certificate preparation error, status stayed
  at config and TLS generation 2, and the two listener inodes stayed the
  same. All 17 handshakes overlapping the bad reload and all 573 started
  after it received the new leaf. Seven of the 17 had started before the
  bad reload and also count among the 626. The same HTTPS keep-alive
  connection returned 200 before rotation, after ack and after rejection
  of the bad material. At quiescence, live connections, rejections, accept errors,
  stale events, SQ-full, CQ overflow and buffer exhaustion were zero.

#### Bounded TLS policy scan

On 2026-11-25, `testssl.sh` 3.2.5 (installed as `/usr/bin/testssl`)
used OpenSSL 4.1.0 to scan `www.coring.test:18443` at `127.0.0.1`.
The one-worker Debug `coringd` used the HTTPS demo config, with 16 TLS
slots, HTTP/1.1 ALPN, OpenSSL default TLS 1.3 cipher suites and groups,
P-256 leaves, one-hour stateless tickets, and early data and stateful
session caching disabled. The scanner trusted the private demo CA via
`--add-ca`. The command used `-p -s -P -S -U --warnings batch --nodns none
--ip 127.0.0.1`, a 55 s wall timeout, a 2 s connect timeout, and a 3 s
OpenSSL timeout.

The initial scan flagged the demo leaf's missing CRL or OCSP URI. The
rerun used leaves with a local CRL distribution point. A separate HTTP
listener on loopback served the signed CRL, and `openssl verify -crl_check`
passed against the downloaded CRL for both leaves. The rerun completed in
16 s with exit status 0 and zero Low, Medium, High or Critical results.
All applicable vulnerability checks passed. The scanner verified the
hostname and chain, found TLS 1.3 only and ALPN `http/1.1`, and reported
only AES-256-GCM, AES-128-GCM and ChaCha20-Poly1305. It observed a 3,600 s
ticket lifetime hint and successful resumption. A separate `s_client`
connection confirmed that TLS 1.3 still receives a ticket with
`-no_ticket`, which the scanner uses for its session ID probe. Its
`ID: yes` result therefore does not establish stateful resumption.
`s_client` also reported `Max Early Data: 0`.

The two scanner warnings covered the lack of a GOST engine in the client
and NPN being inapplicable on a TLS 1.3-only listener. The
`coring5-debug` scratch build of `coringd` and `coringctl` passed with
`CORING5_WERROR=ON` and `CMAKE_COMPILE_WARNING_AS_ERROR=ON`. The layering
checker found zero violations across 117 files. No executed check skipped.
CTest, fuzzers and benchmarks were outside this follow-up.

#### Bounded inline handshake measurements

The same commit was built with `coring5-release` (LTO, `-Werror`).
The host was a Ryzen 5 5600X, microcode `0xa20102e`, NUMA node 0, with
the powersave governor and no explicit `mitigations=` kernel override.
Traffic stayed on IPv4 loopback (MTU 65536). The host's Realtek
RTL8111/8168/8211 interface (r8169) was outside the data path. The single
worker was pinned to CPU 3, control to CPU 1, and the Python 3.14.9
client process (OpenSSL 3.5.9) to CPUs 4–5 on separate physical cores.
The host was shared and CPUs were neither isolated nor frequency fixed.

Each repetition used a fresh daemon, one TLS listener, 128 connection
slots, 32 TLS slots, 256 provided buffers of 16 KiB, a 16 MiB relay
budget and access logging disabled. Four closed-loop clients made
one verified TLS 1.3 connection per request, read a 15-byte HTTP/1.1
response, and exchanged close alerts. Each resumed client obtained a
ticket before warmup, offered it on each measured connection and checked
`session_reused`. Full clients offered no session and also checked reuse
status. Each mode had three repetitions with a 2 s warmup and a 3 s
measurement. Rates count complete connection cycles per second per
worker core. The second run changed only the client TCP_NODELAY setting.

| Client TCP_NODELAY | TLS mode | Handshakes per second per core, median (range) | `coring_loop_ns_p999_upper_bound_max` under load |
| --- | --- | ---: | ---: |
| Off | Full | 1,398.3 (1,314.0–1,466.0) | 2,097,152 ns |
| Off | Resumed | 93.3 (92.7–93.3) | 2,097,152 ns |
| On | Full | 1,543.0 (1,481.7–1,554.3) | 2,097,152 ns |
| On | Resumed | 1,789.0 (1,705.3–1,861.3) | 2,097,152 ns |

Each histogram sample came from `coringctl stats` near the end of load
and includes iterations since worker startup, including warmup. The
reported value is the upper bound of the worker's p99.9 loop-work
bucket, excluding time spent waiting for I/O. All measured cycles
completed without errors, and the quiescent lifecycle and ring pressure
counters listed above were zero. The resumed rate was sensitive to the
client socket setting in this request-and-close workload. These short
loopback samples characterize the local setup only. The longer runs,
open-loop request latency and comparable proxy baselines in the
benchmark methodology were outside this run, as were fuzzing and soak
tests.

#### Stall-budget decision

Keep handshakes inline for M5 with TLS session, transport and ring
ownership on the worker. The local profile completed a median of
1,543 full and 1,789 resumed handshakes/s/core with
`coring_loop_ns_p999_upper_bound_max` at 2,097,152 ns (2.10 ms) in
both modes. Use that bucket as the regression reference for this exact
workload. The 200 µs figure in the benchmark plan is an example, and
this loop-work metric includes other worker work and scheduling delays.
These samples do not establish how much of the bucket is attributable to
handshakes or whether a helper thread would improve it.

- **Historical open item, now [M5.13](#m5-13).** Agree on the production loop-stall budget and verify
  `coring_loop_ns_p999_upper_bound_max` against it on the pinned deployment
  build and target workers under representative mixed HTTPS traffic. Record
  full and resumed handshake rates and profile any over-budget iterations
  before revisiting the inline decision.

Use the [qualification profile](#proposed-qualification-profile) and the
[M5.5 checks](#qualification-checks-and-pass-criteria) for the production run.

Agree on a production stall budget and measure it on the pinned
deployment build under representative mixed traffic. Revisit a
helper-thread ownership model if stalls exceed that budget and profiling
attributes them to inline handshake work. M5.1 capacity, allocation,
provider synchronization and exhaustion qualification remain open. kTLS
stays optional and unimplemented. An explicit requirement would need
measurements, capability probing and a userspace fallback.
[Benchmark methodology](docs/BENCHMARKING.md)

#### M5 closeout review (2026-11-28)

M5 remains open. The pinned OpenSSL build and provider policy, target
capacity and workload, and production stall budget are still missing.
The prior local run observed shared libcrypto rwlocks and worker arena
blocks that survived retirement. The later control-arena exhaustion
check verified reload and rotation recovery on the local build.

`python3 tools/check_layering.py` exited 0 with 117 files and zero
violations. `git diff --check` exited 0. Fast consistency checks passed
for both plaintext deployment TOMLs, the absent installed service config,
closeout links, open gates, historical evidence and preservation of the
other working-tree edits. Zero executed checks skipped. Builds, CTest,
the TLS policy scan and handshake measurements were outside this
planning-only pass. Their results above are from prior runs.

#### Mixed qualification tool smoke (2026-11-28)

The local two-worker timing smoke passed. The audit reproduced Gate 1
failures with traceable shared rwlock objects and retained blocks. The
historical 2,097,152 ns loopback reference and the inline handshake
decision above still apply. M5.1 and M5.5 production qualification stay open.

Artifacts are under `/tmp/coring5-m5-tools.26DS3i`. The exact final smoke
commands used the artifact directory as `out`, with `run_log` from the guide.

```bash
out=/tmp/coring5-m5-tools.26DS3i
run_log "$out/final-layering.log" python3 tools/check_layering.py
run_log "$out/config.log" cmake --preset coring5-debug -B "$out/debug" \
  -DCORING5_BUILD_TESTS=ON -DCORING5_WERROR=ON -DCMAKE_COMPILE_WARNING_AS_ERROR=ON
run_log "$out/build-final-clean.log" cmake --build "$out/debug" --parallel 6 --target \
  coringd coringctl coring5_unit_obs coring5_unit_control coring5_unit_tls_ticket \
  coring5_unit_worker_fake coring5_it_reload
run_log "$out/audit-config.log" cmake --preset coring5-debug -B "$out/diagnostic" \
  -DCORING5_BUILD_TESTS=ON -DCORING5_WERROR=ON -DCMAKE_COMPILE_WARNING_AS_ERROR=ON \
  -DCORING5_M5_ARENA_AUDIT=ON
run_log "$out/audit-build-final.log" cmake --build "$out/diagnostic" --parallel 6 --target \
  coringd coringctl coring5_unit_worker_fake coring5_it_reload coring5_unit_tls_ticket
run_log "$out/build-fixture-retry.log" cmake --build "$out/debug" --parallel 4 \
  --target coring5_unit_worker_fake
run_log "$out/audit-fixture-retry.log" cmake --build "$out/diagnostic" --parallel 4 \
  --target coring5_unit_worker_fake
run_log "$out/ctest-final-retry.log" ctest --test-dir "$out/debug" \
  -R '^(Histogram|Metrics|ControlSocket|TlsTickets|OpenSslWorkerArena|Worker.*Tls.*)\.|^(WorkerRingTest\..*Tls|Reload\.Tls)' \
  --no-tests=error --output-on-failure --timeout 15
M5_BIN="$out/debug/src/coring5" run_log "$out/verified-mixed.log" \
  timeout --kill-after=8s 30s bash tools/m5_mixed_run.sh smoke "$out/verified-mixed"
audit_status=0
M5_AUDIT_BUILD="$out/diagnostic" run_log "$out/verified-audit.log" \
  timeout --kill-after=10s 35s bash tools/m5_audit.sh \
  "$out/verified-mixed/profile.json" "$out/verified-audit" || audit_status=$?
test "$audit_status" -eq 0
```

- The base revision was `7cdab224d2e78932dc4b6ac47a68bfdba207937c`
  with the existing and new worktree changes archived in `source.patch`.
  Both builds used GCC 16.2.1 and kernel 7.3.3-1-cachyos. The timing
  `coringd` ELF ID was `ef36424f63df290cb7a741b87721f86b88265ea5`.
  The diagnostic ELF ID was `bccf44da99c7ac52d4385a19c73be218ca4766f1`.
  Both used the reference `libssl.so.4` and `libcrypto.so.4` IDs listed in
  the proposed profile. The lock interposer had ELF ID
  `3bfb10a034484f7f75c5aa8713e0ba78c7d36042`. Both runs used TOML SHA-256
  `8ed26b01432646f923f74ed53f9d4032a5b7b9f7e79a3f8cfd5da17909264da8`.
  The runner output has the full SHA-256 manifests and startup and in-load
  maps. The diagnostic daemon enumerated the built-in default provider
  4.1.0 after preparation and during stats scrapes.
- Layering passed with 117 files and zero violations. Both final builds
  and the 24-case CTest selection exited 0, with 22 unit/FakeRing cases,
  two real-ring TLS reload cases and zero skips. The audit reused 12
  focused cases, all passed with zero skips. The growing realloc control
  produced one failed hook call, preserved the original bytes and made
  the freed extent reusable. The Python checks covered exact quantile
  rank, missing workers, empty windows, counter reset and trace loss.
- The timing smoke exited 0. The three-second measurement offered,
  started and completed 60 full handshakes, 60 resumed handshakes
  with confirmed reuse, and 240 keep-alive requests. The achieved mix
  was 20 full/s, 20 resumed/s and 80 keep-alive requests/s,
  or 10 full and 10 resumed handshakes/s per worker core on average.
  Misses, failures, resets, rejections, stale events, accept errors, SQ-full,
  CQ overflows and buffer exhaustion were zero. Drain ended with zero
  live connections and all 512 buffers free.

| Timing worker | Window samples | Window accepts | Window p99.9 upper bound |
| --- | ---: | ---: | ---: |
| 0 | 2,070 | 57 | 524,288 ns |
| 1 | 1,297 | 63 | 1,048,576 ns |

The window maximum and in-load cumulative CLI maximum were both
1,048,576 ns. The runner recorded both histogram counter snapshots and
their scrape time brackets. The smaller local audit run completed all
9 full, 9 verified resumed and 36 established requests without misses,
failures or resets. Its diagnostic loop times include probe overhead
and were excluded from timing evidence.

The audit exited 1 for incomplete required coverage, shared libcrypto
locks and worker arenas that remained mapped after retirement. It logged
25,977 lock events and 63,504 arena events with zero observed loss by
the writer/end-marker checks. The pthread read, write, mutex and once
positive controls were present. The probes recorded 1,603 worker read,
50 worker write and 14,522 worker once calls. Both workers touched
14 of the same lock objects. Eleven had OpenSSL backend stack frames on
both workers. Raw addresses and PCs are in `verified-audit/locks.log`.
The offline `shared-lock-symbols-verified.json` resolves stripped
libraries only where the PC lies within an ELF symbol. Confirmed frames
include `CRYPTO_THREAD_read_lock` and `CRYPTO_THREAD_write_lock`, with
handshake, RNG and EVP fetch paths in the stacks.

| Diagnostic arena | Peak charged B | Peak slot B | Free B at peak | Largest free B at peak | Free extents at peak | Max alloc nodes / wall ns |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Worker 0 | 399,568 | 101,008 | 10,085,424 | 9,980,096 | 49 | 12 / 10,710 |
| Worker 1 | 464,976 | 112,256 | 10,020,016 | 9,884,656 | 68 | 8 / 1,260 |
| Control | 1,082,096 | — | 15,694,912 | 15,657,936 | 280 | 23 / 1,600 |

The control contiguous-space check visited one node in 120 ns. The
scan bound from arena capacity and the minimum block size was 131,062
nodes per worker and 209,712 on control. The measured times include
instrumentation and scheduling. The normal audit load had zero observed
hook failures. Worker 0's slot 4 retained 4 blocks and 576 B through
thread stop and generation retirement. Worker 1's slot 0 retained
98 blocks and 11,824 B after thread stop, falling to 88 blocks and
10,864 B after deferred frees at retirement. All retained blocks at
those checkpoints had an allocation file and line, charge owner and
slot lifetime in the trace. Sites include property tables, EVP KEM,
core algorithms and stack containers. The trace observed ten releases
between checkpoints. The remaining 92 blocks had no observed release
by the last trace event. A bounded lifetime and retirement policy
still require evidence.

During preparation, full-rate diagnostic probes missed launches. A
later low-rate trial completed the offered work but counted 18 daemon
resets during the window. Waiting for TCP EOF after the TLS close
exchange removed those resets on the verified replay. The first
growing-realloc fixture expected a larger contiguous retry after
failure and failed one CTest case. The trace showed OpenSSL allocating
error data beside the original extent. The corrected control verifies
reuse of the original extent. The final checks had no skips.

The smoke leaves off-host generation, KeyUpdate in the mixed window,
connection replenishment within the offered rates and release provider
attestation open. Gate 1 still needs resolution of the shared locks,
coverage of outside-hook and internally bound libc and provider
allocation and synchronization paths, memory syscall and off-CPU
correlation, TLS queue and per-loop work attribution, and the full
exhaustion and retirement matrix. Approve the pinned build, hosts,
capacity, corpus, representative mixed rates, scan limits, retirement
criteria and numerical stall limit before an approved run. Long runs,
soaks, policy rescans and extended fuzzing were outside this pass.

#### M5.1 shared-lock and worker arena follow-up (2026-11-28)

The reference OpenSSL build still fails Gate 1. Preparing the leaf
certificate's extension cache on control removed a 10-block, 960 B
generation-owned charge from worker slots. The remaining 92 blocks
(11,440 B) belong to OpenSSL's process-default provider stores and
survived worker shutdown. Recurring shared rwlock accesses persisted
after warming, so both deployment gates stay open.

**Identity and reproduction.** Artifacts and scratch-only diagnostic
sources are under `/tmp/coring5-m5-attribution.sEe7Qi`. The existing
diagnostic daemon ID was `bccf44da99c7ac52d4385a19c73be218ca4766f1`.
The rebuilt daemon ID was `d71aef59ef66926a05b5b4962c5f6bf409a04193`.
Startup and in-load maps matched for libssl
`54cec09d68e60c16f4977527b25b3b7fdcf1d301` and libcrypto
`af70e52e88e4415d16a13eabeb62593d4fcc3ce7`. Both daemons enumerated
only the built-in default provider 4.1.0 during preparation and four
stats scrapes. Neither mapped an external provider module. See
`{replay,warm}/live/{mapped-artifacts.json,maps.txt,in-load.maps}` and
`verified-evidence.json`. The debug files fetched from Arch debuginfod
match both mapped library IDs. The upstream source checkout is
`openssl-4.1.0` commit `2f4e3a5fec05394068cfa7379890ab552483a8a6`.

| Mixed diagnostic profile | Lock events | Arena events | Worker read / write / once calls | Shared objects / with backend stacks on both workers |
| --- | ---: | ---: | ---: | ---: |
| Existing daemon, replay | 25,989 | 63,504 | 1,603 / 50 / 14,534 | 8 / 5 |
| Rebuilt daemon, same profile | 25,973 | 63,494 | 1,602 / 49 / 14,504 | 14 / 11 |

Writer/end-marker checks reported zero loss in both mixed runs. The
historical 14-object run and both replays have complete per-address
ledgers in `{historical,replay,warm}-attribution.json`, including
allocation lifetimes where identifiable, worker IDs and TIDs, mode,
access counts, TLS phase, and symbolized stacks with raw PCs. The
rebuilt replay had worker TIDs 77230 and 77231. `warm-lock-summary.txt`
lists their read/write counts by object. All libssl, libcrypto and
Coring frames in the shared worker stacks resolved. The rebuilt mixed
stacks still contain 109 unresolved libstdc++ and 113 unresolved libc
frame hits when weighted by access count, below the identified TLS
or worker entry. The interposer captures calls into dynamically linked
pthread functions and the counts represent acquisition attempts.

**Phase attribution.** Serial probes separated accept, full and
resumed handshakes, first and established HTTP requests, close,
generation reload and retirement, and teardown. The modified build
still made 1,053 reads of the libctx ex-data registry in the mixed run
(165 accept, 570 handshake, 42 ticket issue, 12 ticket decode, 33
record read and 231 final reap). The serial record-read stacks came
from the first request on the TLS connection, including the peer held
across disable. The probe saw no shared rwlock with a steady
application-write stack. The serial run associated recurring namemap
and process-global OBJ name lookups with both full and resumed
handshakes, X509 store reads with full handshakes, and the context's
session ID lock with ticket issuance despite cache-off. The thread
handler lock and primary DRBG locks appeared at attach or detach,
including subsequent enable/disable. The serial runs each recorded
85 method-construction acquisitions during the first full handshake
(52 read, 33 write) and 12 during the first resumption (10 read, 2
write), with zero such acquisitions in later handshake windows.
Provider activation, operation bits, algorithm mapping and method
store locks were shared during the mixed cold path. The distribution
of cold accesses across workers varied between runs.

The recurring paths start at `get_and_lock` for ex-data new/free,
`ossl_namemap_doall_names` for EVP key assignment,
`evp_pkey_name2type` → `OBJ_sn2nid` / `OBJ_ln2nid`,
`ssl_add_cert_chain` → `X509_STORE_CTX_get1_issuer`, and
`ssl_generate_session_id` → `SSL_has_matching_session_id` for
ticket issuance. The last path acquires the SSL context lock.
[Ex-data](https://github.com/openssl/openssl/blob/openssl-4.1.0/crypto/ex_data.c#L218) ·
[OBJ lookups](https://github.com/openssl/openssl/blob/openssl-4.1.0/crypto/objects/obj_dat.c#L548) ·
[TLS chain path](https://github.com/openssl/openssl/blob/openssl-4.1.0/ssl/statem/statem_lib.c#L1014) ·
[Session ID path](https://github.com/openssl/openssl/blob/openssl-4.1.0/ssl/ssl_lib.c#L1160)

**Charge attribution.** The four-cycle runs held a verified TLS peer
over each disable, requested another response, exchanged close
alerts, checked final reap, and then forced certificate collection
with a second plaintext reload. Each run had 29 full and 25 verified
resumed transactions plus four held full TLS peers. The 60 scripted
requests and eight requests on held peers passed body verification.
Drain at each checkpoint returned all 512 provided buffers with zero
live connections and zero stale events.

| Surviving worker allocation sites | Blocks and individual charges | Total charge | Owner and release event |
| --- | --- | ---: | --- |
| `asn1_lib.c:534,436`, `tasn_new.c:135,113`, `stack.c:228,194` | 7 × 96 B, 2 × 80 B, 1 × 128 B | 960 B | Leaf extension cache, first full handshake slot. In the original build the blocks outlived slot release and thread stop. Control freed them upon certificate generation collection, and the arena processed all ten deferred frees on the next reclamation attempt. |
| `property.c:136` | 20 × 144 B | 2,880 B | Default EVP method cache query entries. Sixteen came from the first full handshake and four from the first resumed handshake. |
| `evp/kem.c:302` | 12 × 208 B | 2,496 B | Cached EVP KEM methods. |
| `property.c:417,473` | 11 × 112 B, 1 × 128 B, 12 × 80 B | 2,320 B | Method store implementations and property records. |
| `core_algorithm.c:197` | 8 × 80 B, 4 × 96 B | 1,024 B | Provider algorithm mapping. |
| `stack.c:194,228` | 11 × 96 B, 13 × 128 B | 2,720 B | Method store stack storage. |

The origin trace saw 88 provider blocks charged to the first full
handshake's slot 0 (10,864 B) and four to the first resumed
handshake's slot 0 (576 B). The owners were workers 0/1 before the
fix and 1/0 after it. The ordinary replay could place both groups on
the same worker. There was no provider-charge growth across four
retire/re-enable cycles and final shutdown in these traces. The
original worker charge was 12,400 B before each certificate collection
and 11,440 B after deferred-free processing. The rebuilt worker
charge was 11,440 B at both checkpoints and at shutdown. See
`{isolated,origins,warm-isolated}-attribution.json` for per-block
allocation stacks where captured, charges, slot release and deferred
free line numbers, and snapshots. The ordinary daemon emitted no
provider survivor frees through its final marker. With scratch
opt-in `OPENSSL_cleanup()` at process exit, OpenSSL's global
destructor called the free hook for all 92 survivors. Those calls
enqueued 92 foreign frees after the final arena collection and after
the diagnostic end markers. No worker arena collection or unmap was
observed in that tail. Both origin runs matched their pre-cleanup
markers (44,978 locks / 105,602 arena events before the fix and
44,946 / 105,552 after). The optional cleanup tail is outside that
loss check. [Method construction](https://github.com/openssl/openssl/blob/openssl-4.1.0/crypto/evp/evp_fetch.c#L318) ·
[Global cleanup](https://github.com/openssl/openssl/blob/openssl-4.1.0/crypto/init.c#L214)

The Coring change runs `X509_check_purpose(leaf, -1, 0)` during
control-side certificate preparation. It fills the extension cache
without adding a purpose check. Allocation failure rejects the
candidate through the existing arena exhaustion path. The generation
continues to own the cache, now charged to control. The provider
blocker begins with `evp_kem_init` → `EVP_KEM_fetch` →
`ossl_method_construct`, with additional query entries from the
hybrid key exchange, TLS KDF and first resumed PSK binder.
[Certificate cache API](https://github.com/openssl/openssl/blob/openssl-4.1.0/doc/man3/X509_check_purpose.pod#L60)

The smallest ownership experiment worth testing next is to prepare
one bounded `OSSL_LIB_CTX` and generation-local `SSL_CTX` per
worker using `SSL_CTX_new_ex`, and route implicit-default operations
through that worker's libctx. Keep provider, certificate and ticket
policy in the experiment. Check the remaining process-global
`crypto/objects/obj_dat.c` name lookup lock independently. Per-worker
libctxs cannot isolate that lock, so a threaded build change would
still need to address the global lookup path and any remaining
process-global locks reached on workers.

**Checks.** Both mixed runs completed 9 full, 9 verified resumed and
36 established requests in the window, with zero misses, failures
or resets, and drained to zero live connections and 512 free
buffers. Layering passed (117 files, zero violations). The scratch
build passed with `CORING5_WERROR=ON`. Each audit's targeted CTest
passed 12 cases (four unit, six FakeRing and two real-ring reload),
with zero failures and zero skips. The isolated reload and lifetime
runs passed. The separate KeyUpdate peer sent and received one
KeyUpdate on each of the full and resumed sessions, verified
hostname, chain, ALPN and both 1,024 B responses, and completed
close-alert exchange and TCP EOF. It captured 11,106 lock events
and 21,748 arena events with zero marker-reported loss and saw no
identified rwlock stack inside the KeyUpdate handler. The first
scratch peer compile failed on deprecated `SSL_set1_host` under
`-Werror`. The corrected peer uses the hostname verification
parameter API and passed. Both audit commands exited 1 due to
remaining shared locks, unreclaimed provider blocks and incomplete
qualification coverage. The checked-in clang-format file was rejected
for a duplicate `ConstructorInitializerIndentWidth` key. A scratch
copy with that key deduplicated and the surrounding code's two-space
indentation matched the edited range. `git diff --check` passed.
No executed test skipped. These were diagnostic runs and are excluded
from release timing evidence.

Commands used `run_log` from the guide. The audit JSON records the
exact bounded CTest selection (`-R`, `--no-tests=error`,
`--output-on-failure`, `--timeout 10`), and `faults.xml` and
`faults.log` contain the results.

```bash
out=/tmp/coring5-m5-attribution.sEe7Qi
old=/tmp/coring5-m5-tools.26DS3i
source "$old/run-log.sh"
profile="$old/verified-mixed/profile.json"
run_log "$out/layering.log" python3 tools/check_layering.py
M5_AUDIT_BUILD="$old/diagnostic" run_log "$out/replay.log" \
  timeout --kill-after=10s 35s bash tools/m5_audit.sh "$profile" "$out/replay"
run_log "$out/config.log" cmake --preset coring5-debug -B "$out/debug" \
  -DCORING5_BUILD_TESTS=ON -DCORING5_WERROR=ON \
  -DCMAKE_COMPILE_WARNING_AS_ERROR=ON -DCORING5_M5_ARENA_AUDIT=ON
run_log "$out/build.log" cmake --build "$out/debug" --parallel 8 --target \
  coringd coringctl coring5_unit_worker_fake coring5_it_reload coring5_unit_tls_ticket
M5_AUDIT_BUILD="$out/debug" run_log "$out/warm.log" \
  timeout --kill-after=10s 35s bash tools/m5_audit.sh "$profile" "$out/warm"
run_log "$out/isolated.log" timeout --kill-after=5s 25s python3 -B "$out/isolated.py" \
  "$out/isolated" "$out/replay/live/profile.json" "$old/diagnostic/src/coring5" "$out/replay/lock-probe.so"
run_log "$out/origin-build.log" cc -std=c11 -Wall -Wextra -Werror -O2 \
  -fno-optimize-sibling-calls -fPIC -shared -o "$out/origin-probe.so" "$out/origin_probe.c" -ldl -pthread
M5_EXPLICIT_EXIT_CLEANUP=1 run_log "$out/origin-run.log" \
  timeout --kill-after=5s 25s python3 -B "$out/isolated.py" \
  "$out/origins" "$out/replay/live/profile.json" "$old/diagnostic/src/coring5" "$out/origin-probe.so"
M5_EXPLICIT_EXIT_CLEANUP=1 run_log "$out/warm-isolated.log" \
  timeout --kill-after=5s 25s python3 -B "$out/isolated.py" \
  "$out/warm-isolated" "$out/replay/live/profile.json" "$out/debug/src/coring5" "$out/origin-probe.so"
run_log "$out/keyupdate-build-retry.log" cc -std=c11 -Wall -Wextra -Werror -O2 \
  -o "$out/keyupdate-peer" "$out/keyupdate.c" -lssl -lcrypto
run_log "$out/keyupdate.log" timeout --kill-after=5s 15s python3 -B "$out/keyupdate.py" \
  "$out/keyupdate" "$out/replay/live/profile.json" "$out/debug/src/coring5" \
  "$out/warm/lock-probe.so" "$out/keyupdate-peer"
run_log "$out/analysis.log" python3 -B "$out/analyze.py"
run_log "$out/final-analysis.log" python3 -B "$out/analyze.py" warm
run_log "$out/verify-evidence.log" python3 -B "$out/verify-evidence.py" "$out"
```

The remaining shared accesses fail Gate 1 regardless of waiting.
This pass did not collect futex/off-CPU correlation, classify once
fast paths, cover internal or outside-hook allocations and locks,
or trace live slow-write retries, failure alerts, RNG reseed, and
handshake or ticket rotation overlapping reload. The bounded cycles
cover one local P-256 leaf fixture. Production still needs pinned
build and provider approval, representative certificate and
algorithm coverage, approved sizing, retirement and work limits,
the complete exhaustion and reload matrix, and M5.5 off-host
mixed-load and stall evidence. No acceptance item was ticked.

#### M5.1 worker-local OpenSSL contexts (2026-11-28)

The scratch candidate reclaimed the worker provider blocks after libctx
retirement. It reduced the mixed audit from 14 cross-worker lock objects
(11 with TLS backend stacks on both workers) to two (one with backend
stacks on both workers). **Gate 1 still fails.** Both workers acquire
the process-global OBJ registry lock in full and resumed TLS. The
process-global thread-handler registry is also shared at attach/detach.
Control-side preparation of later generations uses several of the
same libctx locks as the worker. The measured fixture fit the existing
quotas. Production catalogue sizing, M5.1 qualification and M5.5
acceptance stay open pending the approved profile and run.

**Build and ownership.** The scratch-only patch makes one bounded
`OSSL_LIB_CTX` per worker and one `SSL_CTX_new_ex` per worker, certificate
entry and generation. Control creates the libctxs, reads and validates
each chain and private key, warms the leaf extension cache and publishes
the complete catalogue. The worker selects its copy by index, including
the SNI switch. It sets its thread default on first TLS use, seeds its RNG
before taking a slot charge and pins the libctx through
`OPENSSL_thread_stop()`. Ticket keys, rotation and listener/name/policy
binding use the existing shared publication. The catalogue pin survives a
delayed apply and the connection pin survives through `SSL_free` after
the final counted CQE. The control registry drops the libctx after both
the worker thread-state pin and all context copies are gone. Workers
collect foreign frees before unmapping. This retirement schedule needs
a subsequent control scope if the last pin drops after disable, as
exercised by the follow-up plaintext reload.

The reference daemon ID was `d71aef59ef66926a05b5b4962c5f6bf409a04193`
and the candidate ID was `ec21915d5f88710025a38c33549c2fde6bffb41d`.
The delayed-ack variant was `268dd5fa4b70d838a6945a9371f44742dcce1852`.
Startup and in-load maps matched libssl
`54cec09d68e60c16f4977527b25b3b7fdcf1d301` and libcrypto
`af70e52e88e4415d16a13eabeb62593d4fcc3ce7`. The process-default and
both worker libctxs enumerated only the built-in default provider 4.1.0
at preparation and under load, with no external provider module.
The mixed profile JSON and lock probe were byte-identical to the
verified reference (SHA-256
`c68569fd755a77b2c33ba5570077da4910c4c680d31c56d7da9b4a34469907da`
and `227228f749669a6cfd501f099cbe2c0c80f8c866a2e04134c2861f7a90b8a6d9`).
Both windows completed 9 full and 9 verified resumed connections plus
36 established HTTP requests, with zero misses, failures, resets or
stale events, zero live connections after drain and 512 free buffers.

| Mixed audit | Reference | Candidate |
| --- | ---: | ---: |
| Lock events / arena events | 25,973 / 63,494 | 29,538 / 93,733 |
| Worker read / write / once calls | 1,602 / 49 / 14,504 | 1,664 / 84 / 10,512 |
| Worker method-construction read / write calls | 62 / 35 | 124 / 70 |
| Ex-data worker calls / calls to cross-worker objects | 1,053 / 1,053 | 1,053 / 0 |
| Namemap worker calls / calls to cross-worker objects | 156 / 156 | 168 / 0 |
| Provider store worker calls / calls to cross-worker objects | 75 / 63 | 150 / 0 |
| Other method cache/store worker calls / calls to cross-worker objects | 10 / 5 | 20 / 0 |
| X509 store worker calls / calls to cross-worker objects | 21 / 21 | 21 / 0 |
| SSL_CTX ticket/session ID worker calls / calls to cross-worker objects | 84 / 63 | 84 / 0 |
| OBJ short-name / long-name worker read calls, all cross-worker | 132 / 90 | 132 / 90 |
| Thread-handler registry worker writes, all cross-worker | 6 | 6 |

The serial replay attributed method construction to cold full and
cold resumed use. The reference logged 85 acquisitions on first full
and 12 on first resumed, with zero thereafter across re-enables. The
candidate repeated 85 + 12 per exercised libctx, or 97 together if
the worker first saw a resumed ClientHello. Nine exercised libctxs
made 873 such acquisitions across the four cycles and shutdown
re-enable. Warm ex-data, namemap, OBJ, X509 issuer and ticket session-ID
locks still execute. The ticket stack is
`tls_construct_new_session_ticket → ssl_generate_session_id →
SSL_has_matching_session_id` despite cache-off. The X509 stack is
`ssl_add_cert_chain → X509_STORE_CTX_get1_issuer`. In the additional
four-generation interposed run, control took 768 ex-data, 1,032 provider
store, 60 method construction/cache and 36 namemap locks on objects also
used by a worker during the run, counted during the three TLS publishes.
The address/lifetime ledger distinguishes these worker/control objects
from the two objects shared by both workers.

The serial `cold-locks.log` separates calls with a worker handshake
stack in cold method-construction windows from later handshake windows.
The reference had 2 cold and 56 later windows. The candidate had 16
cold and 42 later windows. Accept, record I/O, teardown and attach
are outside this table.

| Worker handshake calls | Reference cold / later | Candidate cold / later |
| --- | ---: | ---: |
| OBJ short-name | 8 / 224 | 64 / 168 |
| OBJ long-name | 6 / 160 | 50 / 116 |
| Ex-data | 31 / 888 | 247 / 672 |
| Namemap | 21 / 248 | 181 / 184 |
| X509 store | 1 / 32 | 7 / 26 |
| SSL_CTX ticket/session ID | 0 / 16 | 0 / 16 |
| Provider store | 75 / 0 | 675 / 0 |
| Other method cache/store | 10 / 0 | 90 / 0 |

**Independent mapped-code probes.** GDB breakpoints on the return paths
of the mapped `get_default_context` and the two OBJ lock call sites
ran with four full and four resumed transactions per daemon. The
candidate recorded 324 worker returns of their own libctx and two
returns of the global default, both former-default values during the
initial switch. The reference recorded 812 worker returns of the
global default. The candidate's resolved stacks included BIO/SSL
ex-data creation and freeing, the implicit ticket IV RNG, and implicit
EVP fetch and namemap lookups. The probe also saw provider/method paths
checking the current default alongside explicit libctx use. The OBJ
probe recorded 44 short-name and 40 long-name entries per daemon,
with 32 and 24 reaching the same read lock from both workers in each
daemon. It saw these acquisitions in both full and resumed phases.
The residual stack starts at `EVP_PKEY_set_type_by_keymgmt →
evp_pkey_name2type → OBJ_{sn,ln}2nid → CRYPTO_THREAD_read_lock`.
Examples include hybrid KEM names and HMAC. The independent
thread-handler remove probe hit the same process-global write lock
once per worker, plus control on exit. The interposer also saw
registration through ERR thread-state initialization at attach.
GDB counts were 966 reference and 487 candidate with zero handler
errors. The attach followed startup, and covered chosen mapped
instructions, including locally bound OBJ calls. It does not cover
all inlined or hardwired context paths.

**Bytes and retirement.** All figures are charged bytes including arena
metadata and realloc overlap. Reservations were unchanged at 10 MiB
mapped per worker (10,484,992 B usable after slot metadata), 262,144 B
per slot and 16 MiB mapped for control (16,777,008 B usable).

| Profile | Reference control peak | Candidate control peak | Reference worker 0 / 1 peaks | Candidate worker 0 / 1 peaks | Reference / candidate max slot |
| --- | ---: | ---: | ---: | ---: | ---: |
| Mixed, one leaf | 1,082,096 | 2,270,480 | 544,240 / 399,568 | 410,432 / 544,864 | 111,344 / 111,344 |
| Four disable/re-enable cycles, one leaf | 1,082,096 | 2,294,688 | 117,152 / 128,672 | 128,832 / 128,832 | 111,952 / 112,112 |
| Four overlapping generations, default and SNI P-256 chains each with one intermediate | 1,456,624 | 3,049,040 | 263,360 / 185,104 | 195,824 / 263,552 | 111,568 / 111,568 |

In the one-leaf mixed run the two worker libctx destructors and their
control-backed owner records released 5,225 / 5,222 control blocks,
749,936 / 749,568 B, separate from 594 blocks / 87,408 B for the two
SSL_CTX/PEM copies in that generation. Across the fresh libctx lifetimes
in the serial replay, the same control destruction charge ranged from
749,568 to 752,048 B per worker. In the chain fixture the second through
fourth live generations added 758 blocks per generation in the reference
(107,056 / 107,024 / 107,040 B) and 1,516 in the candidate
(214,560 / 214,720 / 214,272 B across two workers). With four live
generations the candidate had 13,464,656 B largest free extent at the
control peak. The per-worker peaks reflect connection placement in
each run. Catalogue metadata outside the OpenSSL hooks and fixed
transport mappings are outside these charge figures.

The reference's same 92 slot-charged blocks / 11,440 B stayed mapped
through all four retirements and shutdown. The candidate made one set
per exercised worker libctx. In the mixed run each worker held exactly
92 blocks / 11,440 B after thread stop (88 / 10,864 B from cold full
and 4 / 576 B from resumed), then zero after deferred-free collection.
Per worker the 92 included 20 method-query blocks / 2,880 B
(`property.c:136`), 12 KEM blocks / 2,496 B (`evp/kem.c:302`),
24 property/implementation blocks / 2,320 B (`property.c:417,473`),
12 provider mapping blocks / 1,024 B (`core_algorithm.c:197`) and
24 method stack blocks / 2,720 B (`stack.c:194,228`). The serial
replay tracked 828 comparable blocks / 103,152 B over nine exercised
libctxs, including block-size variation from arena splitting. All
828 were allocated under slot 0 and survived the slot and worker
detach. Control freed them inside libctx destruction and the owning
arena collected every deferred free. The logs show ten successful
10 MiB `munmap` events including final shutdown. Before/after
`/proc/PID/maps` confirmed both mappings disappeared on each of
the four in-process retirements. The overlapping run separately
confirmed their disappearance with four certificate generations
retiring together. The control arena kept 5,209 process-lifetime blocks /
645,376 B after every one-leaf candidate retirement (reference
7,609 / 987,408 B). Its survivor ledger includes the default provider
and method caches, namemap storage and process-global registries.
The 92-block worker group did not move to that process-lifetime charge.
Private libctx/control copies were reclaimed, while the default
context and global state stayed mapped through the end markers.

**Checks and coverage.** Both isolated replays verified 29 full
and 25 resumed scripted transactions and four held full peers,
60 scripted responses and eight on the held peers. The overlap
check verified distinct leaf identities and trusted intermediate
chains, TLS 1.3/HTTP/1.1 ALPN, named-ticket resumption and a fifth
generation rejection. It held four HTTPS peers through disable
and served another verified response on each. Worker 1 applied
generation 2 after a synthetic 350 ms delay against a 120 ms ack
budget. Control reported `acked=false`, and the next handoff
completed with all older connections still pinned. The focused
CTest run passed 13 cases (four unit, seven FakeRing and two
real-ring reload), zero failures or skips. This includes cross-worker
resumption, ticket isolation, zero early-data allowance, preparation
timeout, and final-CQE teardown. The audit's 12-case subset
also passed. Layering passed for 117 files and the scratch
`coring5-debug` build passed with `CORING5_WERROR=ON`.

Marker reconciliation reported zero lost lock/arena events in the
mixed runs, both serial runs (44,946 / 105,552 reference,
91,503 / 294,031 candidate), and the interposed overlap replay
(41,366 / 92,269). The overlap memory-only runs reconcile 43,822
reference and 92,269 candidate arena events. The origin interposer
has no separate completeness counter for its stack rows. Every
candidate block present at thread stop had an origin stack and a
matched deferred-free/release event. The mixed audit exited 1 for
shared locks and incomplete coverage. The initial scratch compile
caught a shadowed probe argument under `-Werror` and passed after
renaming it. Early isolated attempts exceeded the 5 s startup or
3 s reload probe limits. The bounded final replay allowed 10 s for
startup and 12 s for control commands. These traces count lock
attempts. They leave futex/off-CPU correlation, once slow paths,
non-interposed allocation and locks, production exhaustion/fragmentation,
KeyUpdate and write-retry pressure outside this experiment. Even an
uncontended shared data-path acquisition fails Gate 1.

**Reproduction and next experiment.** Captures, per-address/phase
lock ledgers, per-block owner/source/release records, debugger probe
offsets and snapshots are under `/tmp/coring5-m5-worker.uf3eCJ`.
The reference artefacts and matching symbols are under
`/tmp/coring5-m5-attribution.sEe7Qi`. The scratch patch applies to
the existing worktree atop `7cdab224d2e78932dc4b6ac47a68bfdba207937c`.
`candidate.patch` SHA-256 is
`4534b2d62a58337c8f351bc66af418be0c5176113c531d82b4e5b73721435964`.
From the worktree, the wrapper stages the source under /tmp, runs
layering and the focused build/CTest, then captures the mixed,
lifetime, direct breakpoint and delayed-ack runs. It uses the
guide's `run_log`, the pinned verified profile and the previously
built reference. The per-run captures contain the exact CTest
selection and unabridged output.

```bash
lab=/tmp/coring5-m5-worker.uf3eCJ
replay=$(mktemp -d /tmp/coring5-m5-worker-replay.XXXXXX)
bash "$lab/reproduce.sh" "$replay"
source "$lab/run-log.sh"
run_log "$lab/verify-final.log" python3 -B "$lab/verify.py"
```

The smallest next build experiment is a pinned threaded OpenSSL
diagnostic with a lock-free immutable lookup for the fixed provider
names hitting the OBJ miss path, preserving synchronized dynamic
registration and testing both lookups independently. Keep the
thread-handler attach/detach probes active. Separately, the overlap
trace supports testing distinct control preparation and worker
execution ownership so warming a new generation can avoid changing
a live worker's libctx stores. Keep this candidate in scratch.
No gate was ticked.

#### M5.1 pinned OpenSSL OBJ lookup experiment (2026-11-28)

The scratch OpenSSL build removed the observed OBJ reader-lock
acquisitions on verified full and resumed TLS 1.3 handshakes with the
worker-local context candidate. The process-global thread-handler lock
and the control/worker libctx sharing remain. Gate 1, deployment
qualification and M5.5 remain open. No gate was ticked.

**Build identity.** Coring used the existing worktree atop
`7cdab224d2e78932dc4b6ac47a68bfdba207937c` with the worker-local
patch from the preceding experiment, SHA-256
`4534b2d62a58337c8f351bc66af418be0c5176113c531d82b4e5b73721435964`.
Both source-built variants ran the same diagnostic `coringd` build ID
`55984ccda0f6abcc41276581680fb9049861c0f2`. The delayed-apply binary ID
was `af3df7ee9731bc884e65c095d6a2410b72c8d0ed`. OpenSSL was pinned to
`openssl-4.1.0` commit `2f4e3a5fec05394068cfa7379890ab552483a8a6`
and configured for threaded shared `linux-x86_64` with GCC 16.2.1,
`-O2 -g`, and the same options for both builds. The packaged baseline
was CachyOS/Arch `openssl 4.1.0-1`. The source build is a controlled
comparison using this revision and its own configuration.

| Variant | Mapped libssl build ID | Mapped libcrypto build ID |
| --- | --- | --- |
| Packaged | `54cec09d68e60c16f4977527b25b3b7fdcf1d301` | `af70e52e88e4415d16a13eabeb62593d4fcc3ce7` |
| Pinned, unpatched | `c158bdd2d76f7ed6b980febb6ad8af36be93b622` | `8cef0cc6eb4a03c9537387b48c1673f1d252d7e5` |
| Pinned, OBJ patch | `c158bdd2d76f7ed6b980febb6ad8af36be93b622` | `cdbdc68801ee4ec3ab1ab4df663907ebe2de06ff` |

Startup and in-load maps agreed. In-daemon enumeration at preparation
and under load showed only built-in `default` 4.1.0 in the process
default and both worker contexts. Coring disabled automatic config
loading. No external provider module was mapped.

**Names, precedence and call sites.** In the matched serial replay,
nine full and nine resumed handshakes reached both workers in each
variant. Mapped-code breakpoints recorded 99 short-name and 90 long-name
entries in each build. The packaged and unpatched source builds
acquired the same process-global registry lock on the same paths.
All 126 acquisitions reached the registry retrieval and all 126
retrievals returned null.

| Exact spelling | Short-name table | Long-name table | Full short / long acquisitions, before → after | Resumed short / long acquisitions, before → after |
| --- | --- | --- | --- | --- |
| `X25519MLKEM768` | Registry miss | Registry miss | 18 / 18 → 0 / 0 | 18 / 18 → 0 / 0 |
| `ML-KEM-768` | Registry miss | Built-in `NID_ML_KEM_768` | 18 / 0 → 0 / 0 | 18 / 0 → 0 / 0 |
| `HMAC` | Built-in `NID_hmac` | Registry miss | 0 / 0 → 0 / 0 | 0 / 18 → 0 / 0 |
| `prime256v1` | Built-in `NID_X9_62_prime256v1` | No call | 0 / 0 → 0 / 0 | 0 / 0 → 0 / 0 |
| **Total** | | | **36 / 18 → 0 / 0** | **36 / 36 → 0 / 0** |

The hybrid name reaches `evp_pkey_name2type` via `int_ctx_new` in
`EVP_PKEY_CTX_new_from_name` at `tls_accept_ksgroup →
ssl_generate_param_group` and via `EVP_PKEY_CTX_new_from_pkey` at
`tls_construct_stoc_key_share → ssl_encapsulate`. The component name
takes the same EVP paths through `mlx_kem_set_params → load_keys →
load_slot` on peer key import and through `mlx_kem_encapsulate` on
server encapsulation. The resumed `HMAC` paths both come from
`tls_psk_do_binder`, once via `EVP_PKEY_new_raw_private_key_ex` and
once via `EVP_DigestSignInit_ex`. The short HMAC lookup returns the
built-in NID. `EVP_PKEY_type` maps it to `NID_undef`, so the legacy
name mapper then tries long. The full-handshake `prime256v1` lookup
is `find_sig_alg → ssl_get_EC_curve_nid → OBJ_txt2nid →
OBJ_txt2obj → OBJ_sn2nid`. These stacks are from the matched source
build with symbols. The earlier worker-local run's stacks are
preserved above.

**Patch and enforceable precondition.** Each public name API still
checks its immutable built-in table first, then initializes config
and the added-object registry on a miss. The only eligible fast
results are negative for the four exact spelling/table pairs in the
table. A lock-free acquire load checks a monotonic bitmask. The common
`add_object` writer publishes the matching short/long bits together
under the existing write lock, after all fallible hash inserts have
succeeded and before unlock. A reader seeing a clear bit can take
effect before publication. Once set, the corresponding lookup always
uses the existing locked registry path. This depends on the pinned
source's immutable successful registrations and terminal
`OPENSSL_cleanup` lifecycle. Providers and applications can register
these names at runtime. Unsupported atomic
backends retain the locked path. Other spellings, duplicate handling,
lookup precedence and built-in results follow the original paths.

Both builds passed the standalone checks for the four initial misses,
built-in hits, case sensitivity, unrelated unknown names, short-before-
long text lookup, duplicate rejection and idempotent direct
registration. Four concurrent readers raced two writers registering
both hybrid names and verified a single winning NID, monotonic
visibility and locked lookups after publication. `OBJ_create`,
`OBJ_add_object` and a first-use config autoload were tested. The
server's TLS configuration and negotiation inputs were the same for
both variants.

**Short paired audits.** The unchanged two-worker mix used one second
of warm-up and a three-second measured window. The client retained
its system OpenSSL 3.5.9 libraries in both runs. Each build completed
9 full and 9 explicitly resumed connections and 36 keep-alive
requests, with zero missed launches, failures, resets, rejected
connections or stale events, zero live connections after drain and
512 free provided buffers. The interposer's worker totals across the
whole capture, including warm-up, went from 132 short / 90 long OBJ
read-lock calls to zero. The two matched mapped-code baselines and the
candidate recorded 319, 319 and 193 breakpoint events respectively,
with zero handler errors and complete exit-marker reconciliation.
The exact sites include OBJ entry, the potentially local-bound
read-lock call and the return from registry retrieval, plus the
chosen thread-handler add/remove lock sites. Attach followed startup.
The lock interposer additionally covered startup, retirement and
shutdown. It counts attempts; the direct retrieval probe independently
confirms successful entry into the reader critical section. Neither
probe is a complete inventory of synchronization or once slow paths.

| Interposed capture | Pinned baseline lock / arena events | Pinned candidate lock / arena events |
| --- | --- | --- |
| Mixed smoke | 29,398 / 93,735 | 29,160 / 93,735 |
| Disable and re-enable replay | 91,361 / 294,487 | 90,744 / 293,933 |
| Four-generation overlap | 41,299 / 92,259 | 41,259 / 92,259 |

All six captures reconciled with zero lost events. In the mixed
capture the two workers shared OBJ `0x7fc72f1307a0` and the global
thread-handler registry `0x7fc72efffa50` on the unpatched build.
The candidate shared just the thread-handler object
`0x7f199afffa50` across both workers. The OBJ lock itself remains
available to control and other registry callers. The candidate's
overlap trace still counted 2,020 short and 110 long OBJ calls from
control, for example during provider signature algorithm registration
in `add_provider_sigalgs → OBJ_create`. Its overlap thread-handler
object `0x7fa16efffa50` was used by control and by each worker at
attach during ERR initialization (`ossl_init_thread_start →
init_thread_push_handlers`), and twice per worker at detach after
draining the final pinned peers (`OPENSSL_thread_stop →
init_thread_stop` and `init_thread_remove_handlers`). These are
distinct from the recurring handshake paths.

For each of generations 2–4, control preparation/publish touched
libctx objects also used by a worker during their observed lifetimes.
The candidate recorded 256 ex-data calls, 344 provider-store calls,
20 method construction/cache calls, 12 namemap calls and 24 RNG
calls per publish. Across the three publishes these were respectively
2, 8, 2, 2 and 4 distinct address/lifetime pairs. Control also made
three calls per publish on the process-global thread-handler object.
The per-address ledger includes the remaining stacks. Examples of
locks private to each worker include `X509_STORE_CTX_get1_issuer`
during chain construction in the mixed smoke. The ticket issue path
uses a per-worker `SSL_CTX` lock via `ssl_generate_session_id` and
`SSL_has_matching_session_id`. During overlap, four of those locks
saw 12 worker reads in total while serving the pinned peers, then
one control write each via `SSL_CTX_flush_sessions_ex` at collection.
The reload ledger tracks object sharing across phases. Concurrent
contention remains unmeasured.

**Lifecycle and checks.** TLS 1.3, HTTP/1.1 ALPN, hostname, chain and
actual client-reported ticket reuse were required by the smoke. The
mapped-code replay tied each resumed connection to its ticket-issuing
full connection and identified server workers by TID. The packaged,
unpatched source and patched source runs observed 8, 3 and 7
cross-worker resumptions out of nine. The named/default chain smoke
checked the distinct SNI leaf serials against a root with an
intermediate, named resumption, four retained certificate generations,
fifth-generation rejection and continued service on pinned sessions
through disable. Both variants recorded generation 2 `acked=false`
with the 350 ms worker delay and 120 ms budget, followed by successful
later generations. Each four-cycle replay verified 29 full and 25
resumed scripted transactions plus four pinned peers. Both builds
released and unmapped all worker arenas: two 10 MiB unmaps after the
mixed run, ten each across the four cycles and shutdown, and two
after four overlapping generations retired. In-process maps confirmed
the retired ranges disappeared. The mixed runs each had 92 blocks /
11,440 B per worker at thread stop and zero worker survivors at the
end marker. The control arena kept 5,207 process-lifetime blocks /
645,184 B in each run.

Layering passed for 117 files in the worktree and staged source.
The scratch `coring5-debug` build used `CORING5_WERROR=ON`;
each OpenSSL variant passed all 13 focused CTest cases, including
two real-ring reload cases, with zero skips or failures. Both mixed
audit wrappers exited 1 for shared locks and incomplete qualification
coverage. Standalone OBJ checks and all short TLS smokes passed.
Allocator and synchronization coverage, production profile approval
and M5.5 timing remain open. No long test, soak, fuzz or timing run
was used.

**Replay.** The scratch patch SHA-256 is
`7cbfb98f5b50be16ea6737566d2fb9161a414cf4478282acbf6b24e264234e82`.
Build and test logs, mapped IDs and hashes, breakpoints, raw traces,
per-address stack and arena ledgers, both scratch patches and exact
commands are under `/tmp/coring5-m5-obj.FybrvG`. The wrapper replays
the archived OpenSSL revision, applies the worker-local and OBJ
patches in scratch, and selects the libraries at runtime with
`LD_LIBRARY_PATH`. The existing short profile SHA-256 is
`c68569fd755a77b2c33ba5570077da4910c4c680d31c56d7da9b4a34469907da`.
Run from the current Coring worktree.

```bash
lab=/tmp/coring5-m5-obj.FybrvG
out=$(mktemp -d /tmp/coring5-m5-obj-replay.XXXXXX)
bash "$lab/reproduce.sh" "$out"
```

A fresh run of this wrapper exited 0 under
`/tmp/coring5-m5-obj-replay.0ePktX` and reproduced the per-path
OBJ counts, both remaining lock-sharing findings, cross-worker
resumption and all worker unmaps. Its separate build IDs and event
counts are in `verify.log` in that directory.

#### M5.1 OpenSSL context ownership during reload and retirement (2026-11-28)

The pinned OBJ build still shared live libctx stores between control and
workers. A scratch handoff isolated those stores in the sampled runs.
The process-global thread-handler write lock still serves both sides,
including a worker retirement path added by the handoff. Keep the patch
in scratch and leave the existing Gate 1 criteria, deployment
qualification and M5.5 open.

**Build and replay identity.** Both variants mapped libssl
`c158bdd2d76f7ed6b980febb6ad8af36be93b622` and patched libcrypto
`cdbdc68801ee4ec3ab1ab4df663907ebe2de06ff` from OpenSSL 4.1.0 commit
`2f4e3a5fec05394068cfa7379890ab552483a8a6`. The baseline was the archived
worker-local candidate plus the delayed-apply fixture, daemon build ID
`af3df7ee9731bc884e65c095d6a2410b72c8d0ed`. The ownership candidate
daemon ID was `70889de3edde25ab26c6cb415d0d85a5d5581383`. Startup and
in-load maps agreed. In-process enumeration found built-in `default`
4.1.0 in the process default and worker contexts. The ownership
candidate enumerated each new private context on control before offer
and again on its worker at first use. The mapped OpenSSL objects were limited to libssl and
libcrypto.
The ownership patch SHA-256 is
`27dbd539a22df2efdbc785d29de5d9028b1fc84bf5757a14f4d88415eae23bab`.

**Live overlap and object attribution.** The original four-peer case
and a paired extension used the 350 ms worker-1 delay and 120 ms ack
budget. Both variants reported generation 2 `acked=false` and
generations 3 and 4 `acked=true`. The extension used separately signed
leaf serials for each of the four generations, alternated default and
named SNI, and verified the existing peers' serials and response
bodies after each publish. It sent requests and a fresh full handshake
while control prepared replacements. A mismatched key was rejected
before publish and the old peer and its ticket still worked. The
fifth concurrent generation was rejected. All four peers served
through disable. A later disable/re-enable retained an old peer while
both its original TLS session and a fresh named TLS session and ticket
worked. The extension finished with zero live connections, zero stale
events and 512 returned provided buffers in both variants.

The per-object `ownership.json` ledgers include initialization,
destruction, owner pointer, worker index, phase, TID, lock mode and
symbolicated stacks on both sides. The exact parent for each
libctx/SSL_CTX lock comes from the constructor or scoped thread-default
context, with SSL_CTX-to-libctx links retained through collection.
Each object lifetime is keyed by address and rwlock-init record.
Destruction ends the lifetime even when a subsequent allocation
reuses the address. The baseline four-cycle trace reused 180 lock
addresses, 27 of which had control and worker calls over the combined
lifetimes. The candidate extension reused 12 addresses. For example
`0x7f969ce65da0` had init/destroy records 129177/373397 in the
second-generation context and 409565/560891 in the later context,
with no calls on the latter lifetime. Counts below require both sides
on the same lifetime.

The original overlap baseline had 26 libctx locks used by both roles
(two root, two ex-data, ten method stores and stores' construction
locks, four RNG, two provider stores, two namemaps and four provider
instance locks) plus four SSL_CTX locks. The extended baseline had
52 libctx locks plus eight SSL_CTX locks over the additional
disable/re-enable contexts. Control paths include `SSL_CTX_new_ex`,
certificate/key decode, `OSSL_PROVIDER_do_all` in diagnostic stats,
and `OSSL_LIB_CTX_free` at retirement. Worker paths include
`SSL_new`, provider fetch and name mapping, RNG, full and resumed
handshake, and `SSL_free` during reap. The separate SSL_CTX locks
had worker reads from `SSL_has_matching_session_id` and control
writes via `SSL_CTX_flush_sessions_ex` at retirement.

An earlier, slower interposer captured simultaneous read holds on
worker 0's live ex-data lock `0x7fd0a5c8c0e0` (init record 13827),
during generation 2 preparation. Control reached `get_and_lock`
from `X509_STORE_new → SSL_CTX_new_ex` and worker 0 reached it from
`EVP_PKEY_free → ssl3_free → SSL_free` during reap, in the context
created at startup. The logged intervals overlap by 35,500 ns,
including probe overhead. This was a read/read overlap. The faster
paired extension observed zero overlapping holds or attempts on a
private lock in either variant. The baseline four-cycle case
observed one overlapping attempt on the global thread-handler lock.
These are traced observations, with no uninstrumented contention or
latency claim.

**Scratch ownership change.** Control creates one private libctx per
worker per prepared certificate generation, shares it across that
worker's default and SNI entries within the generation, and completes
parsing, provider setup, PEM loading and key validation before posting
the existing apply messages. After restoring its default context and
calling `OPENSSL_thread_stop_ex` for the candidate, control publishes
`Offered` with release ordering. The designated worker takes it with an
acquire/release compare-exchange before provider enumeration, RNG or
`SSL_new`. Per-operation default-context scopes keep implicit
OpenSSL calls on the pinned generation during overlap. The worker
keeps at most four entries and the existing transport pin through final
counted CQE and reap. Once the catalogue can issue no more pins and
all set pins have drained, control requests return. The worker
clears context-specific thread state after reap, releases the
ownership flag after clearing its local pointer.
Control acquires the returned flag before destroying the catalogue,
SSL_CTXs and libctxs. Control can reclaim an untouched offer. Full worker detach can return all of that
worker's contexts after `OPENSSL_thread_stop`. Whole-catalogue
destruction stays on control. The trace found zero ownership-order
violations on the objects used by both sides.

| Case | Private objects used by both roles without a handoff, baseline → candidate | Candidate objects used sequentially across handoffs | Probe events, baseline → candidate | Arena events, baseline → candidate |
| --- | ---: | ---: | ---: | ---: |
| Short mixed | 28 → 0 | 28 | 56,063 → 59,561 | 93,735 → 93,711 |
| Original delayed ack | 30 → 0 | 69 | 74,974 → 158,686 | 92,259 → 204,019 |
| Extended delayed ack | 60 → 0 | 124 | 126,429 → 253,068 | 162,909 → 330,840 |
| Four disable/re-enable cycles | 139 → 0 | 126 | 194,629 → 198,745 | 294,487 → 294,011 |

All timed rwlock attempts reconciled with successful results and
unlocks. All eight lock and arena end markers reconciled with zero
event loss. The interposer covered libcrypto's dynamically linked
rwlock initialization/destruction/read/write/unlock, mutex and once
calls from process startup through shutdown. It logged attempts,
return values and intervals for rwlocks. Compiled-in synchronization,
internal allocator paths and once slow-path attribution still need
the Gate 1 coverage. A separate matched mapped-code replay recorded
99 short and 90 long OBJ entries and four thread-handler remove
sites per build, with zero OBJ registry lock-site hits, zero probe
errors and complete exit markers. The interposer also recorded zero
worker OBJ reader-lock calls in all eight paired traces.

In the extended replay, all libcrypto rwlock acquisitions by
control / workers, including private objects, were as follows.
The per-phase ledgers also give mode, owner and per-site counts.

| Phase | Baseline control / workers | Candidate control / workers |
| --- | ---: | ---: |
| Startup | 12,139 / 2 | 12,141 / 2 |
| Bad material | 323 / 47 | 4,500 / 147 |
| Publish 2 | 1,235 / 135 | 9,587 / 38 |
| Publish 3 | 1,235 / 38 | 9,587 / 138 |
| Publish 4 | 1,235 / 38 | 9,587 / 38 |
| Disable with four peers | 1 / 0 | 1 / 0 |
| Collect four retired generations | 185 / 0 | 209 / 0 |
| Re-enable with old peer live | 1,235 / 1 | 9,587 / 1 |
| Disable after re-enable | 97 / 4 | 105 / 5 |
| Final collect | 1 / 0 | 1 / 0 |

For each publish 2–4 and the re-enable with a live peer, 656 baseline
control acquisitions touched the existing libctxs also used by
workers. These comprised 256 ex-data, 344 provider, 20 method,
12 namemap and 24 RNG.
On the candidate those control acquisitions on a worker-owned libctx
were zero. The candidate repeats cold provider and RNG preparation
in new context copies, explaining much of the higher control count.
Warm or cold worker counts within a publish vary with which TID gets
the concurrent connection.

**Separate thread-handler registry.** Each variant had one
process-global lock, initialized by `create_global_tevent_register`.
Control / worker write counts were 11 / 6 → 13 / 6 in mixed,
24 / 6 → 38 / 6 in original overlap, 39 / 15 → 61 / 16 in the
extension, and 40 / 30 → 50 / 30 in the four-cycle replay. The
extension counted seven control and five worker registrations
through `ERR_new → ossl_err_get_state_int → ossl_init_thread_start →
init_thread_push_handlers` in both variants. Stop and removal during
full detach accounted for five worker writes each in both. Disable
alone leaves a live peer's handler list attached. Idle workers can
detach earlier, and re-enable recreates the list only on workers that
detached. Control `OPENSSL_thread_stop` can attempt removal even
when the serialized control scope installed no handlers. Provider
destruction calls `ossl_init_thread_deregister` (4 → 13 control
writes in the extension). The candidate added 12 control scoped
stops before offer, one libctx cleanup stop on the rejected material
path, and one worker scoped stop via `collect_openssl_worker_context`
during the later disable, while the worker still had a TLS pool.
The registry stays shared even when the private libctxs transfer
exclusively.

**Capacity and checks.** Charged arena peaks below are bytes, with
the maximum across the two workers and maximum per-slot charge.
The same configured budgets applied to both variants (16 MiB control
reservation, 10 MiB per worker, 256 KiB per session, four catalogues).
The ledgers include per-worker peaks and free extents. All end
markers had zero worker survivors and the reported hook counters
showed zero allocation failures. The process-lifetime control
residue was 5,207 blocks and 645,104–645,440 B across the captures.

| Case | Control peak, baseline → candidate | Worker peak, baseline → candidate | Slot peak, baseline → candidate | 10 MiB worker unmaps per variant |
| --- | ---: | ---: | ---: | ---: |
| Short mixed | 2,267,888 → 2,255,920 | 604,016 → 471,616 | 110,336 → 110,336 | 2 |
| Original delayed ack | 3,032,784 → 7,524,976 | 327,104 → 298,640 | 110,720 → 110,912 | 2 |
| Extended delayed ack | 3,032,704 → 7,524,912 | 260,832 → 299,600 | 110,720 → 122,256 | 5 |
| Four disable/re-enable cycles | 2,292,496 → 2,292,048 | 127,824 → 127,664 | 111,104 → 110,944 | 10 |

Retirement maps confirmed disappearance of the retired ranges, and
the allocation ledger paired every unmap with its original
reservation and zero live blocks. Both one-second-warmup,
three-second mixed smokes completed 9 full, 9 explicitly resumed and
36 keep-alive requests, with zero missed launches, failures, resets
or pressure deltas. The direct replay correlated full and resumed
peers by issuing ticket and TID and saw 5/9 versus 3/9 cross-worker
resumptions. The four-cycle case verified 29 full and 25 resumed
transactions plus four pinned peers per variant.

Layering passed for 117 files in the worktree and staged source.
The affected targets built with the `coring5-debug` preset under
`/tmp` and `CORING5_WERROR=ON`. Both variants passed 13 selected
CTest cases with zero failures or skips, including two real-ring
reload cases and the FakeRing final-CQE, late receive, fragmented
handshake and alert cases. The first scratch build failed for a
missing `<algorithm>` include and was corrected. The slow
diagnostic trace caused the extended candidate re-enable to miss
the old peer's retirement deadline and return `EPIPE`, at both
1 s and 3 s drain settings. An arena-only replay passed at 3 s.
The final paired extension passed at the original 1 s deadline
with cached executable ranges in the stack probe. M5.5 still
requires the approved profile and timing run.

**Remaining conflict and smallest experiment.** On this pinned
backend `RAND_get0_public/private` installs thread-local children.
Control can prepare the libctx's shared RNG state but cannot prepare
the worker's children. The prototype repeats that bounded, fallible
work at the worker's first accept in each generation, outside
`ApplyConfig`. A prepublish guarantee for that step would require
worker-side preparation. `OSSL_LIB_CTX_set0_default` also returns the
prior context while discarding the TLS setter's result, so a
production version would need a checked switch before implicit
context calls. Finally, `OPENSSL_thread_stop_ex` runs on the calling
thread and acquires the global registry write lock while dispatching
its handlers. Control cannot perform the worker's cleanup and
moving it to a worker retirement poll keeps a shared lock in the
loop. The scratch return protocol can leave an otherwise drained
generation pending collection until a subsequent control pass.
The next pinned-only experiment is to isolate the core
`index == NULL` handlers used by ERR, RAND and RCU in thread-local
storage. First prove their ordering and cleanup, and preserve global
registration and cross-thread deregistration for provider-indexed
callbacks. Then replay the same attach, scoped stop, full detach
and provider destruction cases. Keep I5, I7 and the synchronization
acceptance criterion in their current form.

**Reproduce.** Exact commands and logs, mapped IDs and SHA-256s,
per-phase and per-lifetime ledgers, the source patch, and both probe
implementations are under `/tmp/coring5-m5-ownership.KR8foJ`.
The wrapper uses the pinned libraries from the preceding scratch lab
and the same short profile SHA-256
`c68569fd755a77b2c33ba5570077da4910c4c680d31c56d7da9b4a34469907da`.
Run from the Coring worktree.

```bash
lab=/tmp/coring5-m5-ownership.KR8foJ
out=$(mktemp -d /tmp/coring5-m5-ownership-replay.XXXXXX)
bash "$lab/reproduce.sh" "$out"
```

The complete wrapper exited 0 in
`/tmp/coring5-m5-ownership-replay.5Y5BnA`. Its rebuilt daemon ID was
`6f071090d432f4dc039ebf8b74cf5a2be4668d87`. Two simultaneous baseline
ex-data read holds were observed in publish 4 on
`0x7ffac9c8c0e0` (init record 13827), and the candidate again had
zero private lock overlaps or handoff violations. The replay
recorded 59 → 0 private objects used by both roles without a
handoff in the extended case, and 5/9 → 2/9 cross-worker resumptions
in the direct case. All paired smoke and verification counts are in
its `verify.log`.

### M5.6 Add TLS to HTTP/1.1 upstreams

Build on the OpenSSL ownership and fixed-arena model qualified by M5.1. M5 closes after upstream TLS acceptance and M5.1/M5.5 qualification on an approved profile that exercises both TLS hops.

- **Historical open item, now [M5.11](#m5-11).** Define explicit TLS opt-in for HTTP/1.1 upstreams. Preserve plaintext behavior for existing configs. Require a trust policy and a verified backend identity, independent of the downstream HTTP Host. Set outbound SNI for DNS identities and define HTTP/1.1 ALPN behavior. Validate and prepare TLS policy on control before publication. Keep client certificates and early data outside this scope.
- **Historical open item, now [M5.11](#m5-11).** Add a bounded client-mode TLS session. Reuse the sans-I/O TLS engine and TCP transport where their interfaces fit. Keep upstream protocol handling in the reverse proxy. Include the handshake in the upstream connect budget, count all queued I/O, and hold transport resources through final CQE and reap. Fail certificate, identity, negotiation and handshake errors without falling back to plaintext.
- **Historical open item, now [M5.12](#m5-12).** Scope worker-local idle socket reuse to the backend and its effective TLS policy, including backend identity and trust generation. Keep in-flight connections pinned to their prepared policy across reload. Prevent new requests under a changed policy from claiming old idle sockets. Verify that rejected TLS config leaves the previous generation serving.
- **Historical open item, now [M5.12](#m5-12).** Verify HTTPS-to-HTTPS proxying, cold connections and warm socket reuse, wrong-name and untrusted-chain rejection, handshake timeout, and trust-policy reload with active and idle upstream sockets. Use focused FakeRing and real-ring checks for counted I/O, deadlines and teardown.
- **Historical open item, now [M5.13](#m5-13).** Qualify both TLS hops together on the pinned deployment build under representative mixed traffic. Include downstream handshakes with cold upstream connects and reuse of established upstream sockets. Verify fixed arena and slot bounds, zero data-path system-heap allocation or shared locks, bounded reclamation, and the approved worker-loop stall budget.

### TLS transport reuse

- [x] Extract the socket-facing part of `http1conn/TlsTransport` into a common TCP TLS adapter in `net/`. Keep `TlsSession` and OpenSSL in `tls/`. The adapter moves plaintext bytes and owns handshake progress, ciphertext I/O, bounded buffers, backpressure and TLS shutdown. Keep HTTP/1 parsing and delivery in `http1conn`, and migrate HTTP/1 as the first caller.
- **Historical open item, now [M8.01](#m8-01).** Use the same TCP adapter for HTTPS in M8. Select HTTP/1.1 or HTTP/2 through ALPN on listeners that enable both. Use the adapter for L4 listeners if TLS termination is added. L4 passthrough continues to forward ciphertext directly.
- **Historical open item, now [M10.01](#m10-01).** For M10, integrate TLS 1.3 through the QUIC backend. QUIC carries the handshake in CRYPTO frames and protects its own packets. Reuse certificate preparation, SNI policy and control-side ticket rotation where supported by the backend. Keep TCP and QUIC ticket scopes separate, negotiate `h3` through ALPN, and leave early data disabled. [RFC 9001](https://www.rfc-editor.org/rfc/rfc9001.html#section-4) · [RFC 9114](https://www.rfc-editor.org/rfc/rfc9114.html#section-3.2)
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
