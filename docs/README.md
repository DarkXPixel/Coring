# Coring5 documentation

Coring5 is the rewrite of the Coring4 prototype: a thread-per-core, `io_uring`
based multi-protocol proxy in C++23. This directory is the source of truth for
its design; the code under `include/coring5` and `src/coring5` implements it.

| Document                                     | What it answers                                                        |
| -------------------------------------------- | ---------------------------------------------------------------------- |
| [ARCHITECTURE.md](ARCHITECTURE.md)           | Modules, layering, threading, data path, memory, error model           |
| [INVARIANTS.md](INVARIANTS.md)               | The rules (I1–I10) every change must respect, and how each is enforced |
| [CONFIG_AND_RELOAD.md](CONFIG_AND_RELOAD.md) | Config schema, hot-reload protocol, ordering and failure behaviour     |
| [ROADMAP.md](ROADMAP.md)                     | Tiers, milestones M0–M10, acceptance criteria, risks                   |
| [EXCHANGE.md](EXCHANGE.md)                   | Implemented HTTP/1 Exchange, BodyStream and trailers, plus the M7 endpoint and translation contract |
| [TESTING.md](TESTING.md)                     | Unit / integration / fault-injection / fuzz strategy, how to run it    |
| [BENCHMARKING.md](BENCHMARKING.md)           | Methodology, tools, scenarios, regression gating                       |
| [PERFORMANCE.md](PERFORMANCE.md)             | Reproducible profiles, baseline integrity and regression gates          |
| [SECURITY.md](SECURITY.md)                   | Trust boundaries, abuse resistance and per-protocol qualification       |
| [OPERATIONS.md](OPERATIONS.md)               | Build, run, systemd, containers, kernel requirements, metrics          |
| [MIGRATION.md](MIGRATION.md)                 | Audit of the Coring4 code and where each piece goes                    |
| [adr/](adr/)                                 | Architecture decision records (why, not just what)                     |

## Status

| Area | Implemented behavior and open gate |
| --- | --- |
| M0–M2 | Worker-owned rings, provided buffers, handles and normal close accounting, daemon, Unix-socket CLI, metric shards and access-log writer. M5.03 owns the forced-shutdown proof. |
| M3–M4 | TCP forwarding, strict HTTP/1.1 framing, routes, respond/redirect/file/proxy handlers, bounded Exchange/BodyStreams and plaintext idle upstream reuse. |
| M5 | Open. HTTP/1 ingress can use TLS 1.3, prepared certificate sets, bounded BIOs and rotating tickets. Scaling, backend qualification, upstream TLS and retirement remain open. |
| M6–M10 | Listener and route reload already have implementations. Full diff/ACK/retirement, multiplexed Exchange, H2, UDP, QUIC/H3 and the mixed release qualification are planned. |

The roadmap distinguishes implementation, passing checks, deployment qualification and release. The backlog records current defects, original results and their limitations. [Roadmap](ROADMAP.md) · [M0–M5 audit](../TODO.md#m0m5-technical-audit)

## Quick start

Build the daemon and CLI under `/tmp`. The local service guide starts the upstream, checks the configuration and exercises an HTTP route through the proxy. It also includes an HTTPS example with peer verification. [Build and test](../CORING5_GUIDE.md#build-and-test-under-tmp) · [Local HTTP service](../CORING5_GUIDE.md#run-a-local-http-service) · [Local HTTPS service](../CORING5_GUIDE.md#run-a-local-https-service)

Legacy Coring4 targets can be enabled with `-DCORING_BUILD_LEGACY=ON`. The default is `OFF`.

## Verified so far

The original skeleton verification recorded the following results. Current milestone evidence and remaining deployment gates are tracked in the [implementation record](../TODO.md#milestone-status).

- 56 tests pass under a normal build, ASan+UBSan, and TSan: 44 Coring5 unit
  tests (`-L unit`), 11 Coring5 integration tests (`-L uring`), and the
  pre-existing `routing_test`.
- The three libFuzzer targets ran ~29 M executions in total without a finding.
- An end-to-end run of `coringd` + `coringctl` (ping, status, echo, reload via
  `coringctl` and via `SIGHUP`, rejected bad config, SIGTERM drain) behaved as
  specified in CONFIG_AND_RELOAD.md.
- The skeleton verification predated performance measurements. Later L4 and HTTP/1 results include loopback, churn and keep-alive comparisons with their original workloads. [Historical measurements](../TODO.md#audit-verification-2026-11-23)
