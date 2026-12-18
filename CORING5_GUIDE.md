# Coring5 build and operations guide

Coring5 is a Linux TCP relay and HTTP/1.1 server and reverse proxy with inbound
TLS termination. It also has a TCP echo listener for testing. This guide uses
unprivileged loopback listeners and a private control socket.

## TLS status

An HTTP/1 listener with a `tls` binding serves HTTPS with TLS 1.3. It selects
HTTP/1.1 when the client offers it, accepts an absent ALPN extension, and
rejects offers that exclude HTTP/1.1. Omit `tls` on plaintext listeners.
Coring uses the linked OpenSSL's defaults for TLS 1.3 cipher suites and
groups, with automatic OpenSSL config loading disabled. The TOML schema
exposes certificate and capacity settings. TLS version, ALPN, cipher suites,
groups and ticket policy have no TOML overrides. Client certificate
authentication, stateful session caching and early data are disabled.

TLS 1.3 session tickets are automatic on TLS listeners. Workers share
rotating keys, and each ticket is scoped to the stable listener ID and the
exact SNI offer (ASCII case-insensitive, with a distinct scope for absent
SNI). Tickets expire after one hour. Keys issue for one hour and can decrypt
for one more hour to renew still-valid tickets. Coring encrypts tickets with
AES-256-CBC and authenticates them with HMAC-SHA-256. A successful config
reload, including a route-only reload, invalidates existing tickets on all
TLS listeners. Clients with invalid or expired tickets perform a full
handshake, while established connections keep their negotiated TLS state.

```toml
[runtime]
tls_sessions_per_worker = 16

[[listener]]
name = "web-tls"
address = "127.0.0.1:18443"
protocol = "http1"
tls = "edge"

[[certificate_set]]
name = "edge"
cert_file = "/etc/coring/default-chain.pem"
key_file = "/etc/coring/default-key.pem"

[[certificate_set.sni]]
name = "www.example.com"
cert_file = "/etc/coring/www-chain.pem"
key_file = "/etc/coring/www-key.pem"
```

Each set requires a default PEM certificate chain and matching unencrypted
private key. Put the leaf first in the chain. Optional SNI entries match exact
DNS names without regard to ASCII case. Absent or unmatched SNI uses the
default. HTTP Host routing is independent of SNI certificate selection.
Relative file paths resolve from the daemon's working directory.
`coringd --check-config` loads every declared pair.

Reload reopens the PEM files and keeps the sockets of retained listeners.
A kept listener can change its certificate set or switch between plaintext
and TLS for new connections. Existing connections keep the transport and
certificate set selected at accept. The first TLS listener is published only
after certificate and worker resource preparation succeeds. Preparation and
config delivery each have a `reload_ack_timeout_ms` budget. Reload and
status show `tls_generation`, with zero indicating an empty catalogue.
[M5 TLS implementation plan](TODO.md#m5-tls-implementation-plan)

Set the restart-only `[runtime] tls_sessions_per_worker` to 1–64 within the
startup HTTP/1 pool capacity. The default is 0, which disallows TLS listeners.
To enable TLS by reload from a configuration with no HTTP/1 listeners, size
`[runtime.pools].http1` at startup. Each worker shares one TLS pool across its
TLS listeners and reserves it on first enable. OpenSSL reserves 256 KiB
per slot plus 2 MiB per TLS worker and a separate 16 MiB control budget.
Each slot also reserves 32 KiB of ciphertext output, 16 KiB each for
plaintext writes and ciphertext sends, and at least 32 KiB of ciphertext
input. The input reservation grows to fit `[runtime] buffer_size`. Each
TLS worker also reserves a shared 16 KiB plaintext read scratch buffer.
HTTPS accepts shed load when the slots or worker arenas are exhausted.
Handshake and close-alert waits use
`[limits] header_timeout_ms`. Ciphertext write stalls use
`[limits] idle_timeout_ms`.

The bounded OpenSSL 4.1.0 loopback run exercised 32 TLS slots per worker
with 16 KiB receives. That profile reserves a 10 MiB OpenSSL arena and
3,162,112 bytes of transport buffers per worker, plus slot metadata and
the rest of the worker pools. Keep the checked-in deployment at zero
TLS slots pending qualification of the production build. The local run
observed shared libcrypto locks and retained worker arena blocks after
retirement. The follow-up exhaustion check verified that a full control
arena rejects the reload and keeps the current HTTPS service available.
[M5.1 qualification results](TODO.md#bounded-openssl-qualification-run-2026-11-25) · [Control-arena exhaustion check](TODO.md#control-arena-exhaustion-on-reload)

Removing the last TLS binding on a worker starts a drain bounded by
`[runtime] drain_timeout_ms`. Existing sessions can continue until that
deadline, when any remaining sessions enter counted close. Their transport
buffers stay mapped through the final completion and reap. Re-enabling TLS
during drain reuses the pool and preserves the older sessions' deadlines.
OpenSSL worker backing storage is reclaimed after thread teardown once all
blocks have been freed. The allocator hooks stay installed for the process.

## Prerequisites

- Linux 6.1 or newer with `io_uring_setup`, `io_uring_enter` and `io_uring_register` permitted. Check `uname -r` and, when present, `sysctl kernel.io_uring_disabled`.
- A C++23 compiler and standard library with `std::expected`, `std::format` and C++23 ranges algorithms. Use GCC 14 or newer for the daemon and test presets. Use Clang with a recent C++ standard library, libFuzzer and the sanitizer runtimes for the fuzz targets.
- CMake 3.30 or newer, Ninja, pkg-config, liburing and OpenSSL 3.0 or newer development files, toml++ headers and GoogleTest development files. Python 3 runs the layering, Exchange model, CPU-selection and TCP load tools. The local examples use curl, and the optional network and HTTP throughput comparisons use iperf3 and oha.
- Budget file descriptors for listeners, worker internals, accepted clients, upstream/file fds and idle HTTP upstreams. Verify `ulimit -n` and the service manager's equivalent. A worker with an HTTP/1 pool can park up to 64 upstream sockets. If ring or buffer registration fails, check the log and the process's memlock limit.

## Build and test under /tmp

Run these commands in Bash from the repository root.

```bash
set -e
out=$(mktemp -d /tmp/coring5.XXXXXX)

# Capture everything, print up to 60 lines, and preserve the command's status.
run_log() {
  local log=$1 rc=0
  shift
  "$@" >"$log" 2>&1 || rc=$?
  tail -n 60 "$log"
  return "$rc"
}

for mode in debug release; do
  run_log "$out/config-$mode.log" cmake --preset "coring5-$mode" -B "$out/$mode" \
    -DCORING5_BUILD_TESTS=ON -DCORING5_WERROR=ON
  run_log "$out/build-$mode.log" cmake --build "$out/$mode" --parallel 4
  run_log "$out/test-$mode.log" ctest --test-dir "$out/$mode" --no-tests=error \
    --output-on-failure --timeout 120
done
python3 tools/check_layering.py
python3 tools/exchange_model.py
```

The executables are under `$out/release/src/coring5/`. Release uses LTO. The sanitizer and fuzz presets disable it. The Coring5 warning policy enables `-Werror` on production targets and selected test targets. To treat warnings as errors on all CMake targets, add `-DCMAKE_COMPILE_WARNING_AS_ERROR=ON`. Set `--parallel` to fit available memory. `ctest -L unit` includes the FakeRing suite and `ctest -L uring` selects real-ring tests. Check the summary for skipped tests even if CTest exits successfully.

### Focused M5 checks

With `out` and `run_log` from above, run the TLS gate independently of the
full test suite.

```bash
run_log "$out/config-m5.log" cmake --preset coring5-debug -B "$out/debug" \
  -DCORING5_BUILD_TESTS=ON -DCORING5_WERROR=ON -DCMAKE_COMPILE_WARNING_AS_ERROR=ON
run_log "$out/build-m5.log" cmake --build "$out/debug" --parallel 4 --target \
  coringd coringctl coring5_unit_tls_ticket coring5_unit_worker_fake \
  coring5_unit_config coring5_it_reload
run_log "$out/test-m5.log" ctest --test-dir "$out/debug" \
  -R '^(TlsTickets|Worker.*Tls.*|WorkerRingTest|OpenSslWorkerArena|Config|Reload)\.' \
  --no-tests=error --output-on-failure --timeout 15
run_log "$out/layering-m5.log" python3 tools/check_layering.py
```

### Sanitizers and fuzzing

```bash
for mode in asan tsan; do
  run_log "$out/config-$mode.log" cmake --preset "coring5-$mode" -B "$out/$mode"
  run_log "$out/build-$mode.log" cmake --build "$out/$mode" --parallel 4
  run_log "$out/test-$mode.log" ctest --test-dir "$out/$mode" --no-tests=error \
    --output-on-failure --timeout 120
done

run_log "$out/config-fuzz.log" cmake --preset coring5-fuzz -B "$out/fuzz"
run_log "$out/build-fuzz.log" cmake --build "$out/fuzz" --parallel 4 --target \
  fuzz_http1_head fuzz_http1_body fuzz_config fuzz_endpoint

for target in fuzz_http1_head fuzz_http1_body fuzz_config fuzz_endpoint; do
  mkdir -p "$out/corpus/$target" "$out/artifacts/$target"
  run_log "$out/$target.log" "$out/fuzz/tests/coring5/fuzz/$target" \
    -max_total_time=30 -artifact_prefix="$out/artifacts/$target/" "$out/corpus/$target"
done
```

The `asan` preset combines ASan and UBSan. TSan uses its own build. The fuzz preset enables coverage, ASan and UBSan in the implementation as well as in the harness. Use a seed corpus of valid messages and `-max_total_time=3600` for the HTTP head and body acceptance runs. To replay a saved artifact, pass its filename to the corresponding fuzzer. For corpus files registered by CMake, use `ctest --test-dir "$out/fuzz" -L fuzz-replay --output-on-failure`.

## Run a local HTTP service

Select the binaries and create a private test directory. Run the demo and client commands in the same shell so they share the paths and process IDs.

```bash
bin="$out/release/src/coring5"
demo=$(mktemp -d /tmp/coring5-demo.XXXXXX)
cfg="$demo/coring.toml"
sock="$demo/control.sock"
mkdir "$demo/www"
printf 'hello from disk\n' >"$demo/www/file.txt"
printf 'hello from the origin\n' >"$demo/www/api"
cat >"$cfg" <<EOF
[runtime]
workers = 1
max_connections_per_worker = 512

[limits]
max_request_body_bytes = 10485760

[access_log]
path = "$demo/access.log"
rotate_bytes = 1048576
rotate_files = 3

[[upstream]]
name = "origin"
backends = ["127.0.0.1:18081"]
policy = "round_robin"

[[listener]]
name = "demo"
address = "127.0.0.1:18080"
protocol = "http1"
route = "demo"

[[route_set]]
name = "demo"

[[route_set.vhost]]
default = true

[[route_set.vhost.location]]
path = "/"
match = "exact"
action = "respond"
status = 200
body = "hello from Coring5"

[[route_set.vhost.location]]
path = "/go"
match = "exact"
action = "redirect"
status = 302
target = "/"

[[route_set.vhost.location]]
path = "/file.txt"
match = "exact"
action = "static_file"
root = "$demo/www"

[[route_set.vhost.location]]
path = "/api"
match = "prefix"
action = "reverse_proxy"
upstream = "origin"
EOF

"$bin/coringd" --config "$cfg" --check-config
python3 -m http.server 18081 --bind 127.0.0.1 --directory "$demo/www" \
  >"$demo/origin.log" 2>&1 &
origin_pid=$!
"$bin/coringd" --config "$cfg" --control "$sock" >"$demo/daemon.log" 2>&1 &
daemon_pid=$!
```

Run the client commands after startup. A successful `ping` returns `PONG`. If the socket is still coming up, retry `ctl ping`. If the daemon exits, check `$demo/daemon.log`.

```bash
ctl() { "$bin/coringctl" --socket "$sock" "$@"; }

ctl ping
ctl status
curl --fail http://127.0.0.1:18080/
curl -i http://127.0.0.1:18080/go
curl -I http://127.0.0.1:18080/file.txt
curl -i -H 'Range: bytes=0-4' http://127.0.0.1:18080/file.txt
curl --fail http://127.0.0.1:18080/api
ctl stats
```

The expected responses are 200 with the inline body, 302 with `Location: /`, a HEAD response, a 206 for the byte range, and the origin's body. To test conditional requests, copy `ETag` from the HEAD reply to an `If-None-Match` header or copy `Last-Modified` to `If-Modified-Since`. An unchanged file returns 304. `If-None-Match` takes precedence when both conditional headers are present. [HTTP Semantics](https://www.rfc-editor.org/rfc/rfc9110.html#section-13.1.3)

`coringd --config FILE [--control PATH] [--check-config]` requires a config path. `--check-config` validates TOML, configuration relationships and PEM material before binding listeners, opening static roots, or opening the log sink. A successful check prints `configuration OK`. Start the daemon to verify operating-system resources and permissions. The default control socket for both binaries is `/run/coring/control.sock`. Give the daemon a writable parent directory and each instance a distinct path. The Unix socket has mode 0660. The server also checks peer credentials and accepts the daemon user or root.

`coringctl [--socket PATH] ping|status|stats|reload|shutdown` sends one command. `status` reports workers, generation and listener count. `stats` prints aggregated counters and gauges, including access-log and trailer metrics. `shutdown` acknowledges the stop request. Wait for the process to exit to confirm the drain and log flush have finished.

## Run a local HTTPS service

Use the Debug binaries from the focused M5 build above. Run this Bash block
with an available loopback port of 18443. It generates a two-day test CA and
two P-256 server certificates in a private directory. Pass the CA to the local
clients explicitly so certificate and hostname verification stay enabled.

```bash
(
set -euo pipefail
umask 077
bin="$out/debug/src/coring5"
demo=$(mktemp -d /tmp/coring5-https.XXXXXX)
cfg="$demo/coring.toml"
sock="$demo/control.sock"
ctl() { "$bin/coringctl" --socket "$sock" "$@"; }
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -noenc -days 2 \
  -subj '/CN=Coring local test CA' -addext 'basicConstraints=critical,CA:TRUE' \
  -addext 'keyUsage=critical,keyCertSign,cRLSign' \
  -keyout "$demo/ca.key" -out "$demo/ca.pem"
for host in coring.test www.coring.test; do
  openssl req -new -newkey ec -pkeyopt ec_paramgen_curve:P-256 -noenc \
    -subj "/CN=$host" -addext "subjectAltName=DNS:$host" \
    -addext 'extendedKeyUsage=serverAuth' \
    -keyout "$demo/$host.key" -out "$demo/$host.csr"
  openssl x509 -req -in "$demo/$host.csr" -copy_extensions copy \
    -CA "$demo/ca.pem" -CAkey "$demo/ca.key" -days 2 -out "$demo/$host.pem"
done
cat >"$cfg" <<EOF
[runtime]
workers = 1
max_connections_per_worker = 128
tls_sessions_per_worker = 16
buffer_count = 256
relay_memory_mib = 16

[[listener]]
name = "https"
address = "127.0.0.1:18443"
protocol = "http1"
tls = "edge"
route = "web"

[[certificate_set]]
name = "edge"
cert_file = "$demo/coring.test.pem"
key_file = "$demo/coring.test.key"

[[certificate_set.sni]]
name = "www.coring.test"
cert_file = "$demo/www.coring.test.pem"
key_file = "$demo/www.coring.test.key"

[[route_set]]
name = "web"
[[route_set.vhost]]
default = true
[[route_set.vhost.location]]
path = "/"
action = "respond"
body = "hello over TLS"
EOF
"$bin/coringd" --config "$cfg" --check-config
"$bin/coringd" --config "$cfg" --control "$sock" >"$demo/daemon.log" 2>&1 &
daemon_pid=$!
trap 'kill -TERM "$daemon_pid" 2>/dev/null || true; wait "$daemon_pid" || true' EXIT
for attempt in {1..50}; do
  if ctl ping 2>/dev/null; then break; fi
  sleep .1
done
ctl status
curl --fail --silent --show-error --noproxy '*' --max-time 5 \
  --cacert "$demo/ca.pem" --resolve www.coring.test:18443:127.0.0.1 \
  https://www.coring.test:18443/
printf '\n'

client=(-connect 127.0.0.1:18443 -servername www.coring.test
  -verify_hostname www.coring.test -CAfile "$demo/ca.pem" -verify_return_error
  -tls1_3 -alpn http/1.1 -ign_eof)
request() { printf 'GET / HTTP/1.1\r\nHost: www.coring.test\r\nConnection: close\r\n\r\n'; }
request | timeout 5 openssl s_client "${client[@]}" -sess_out "$demo/session.pem" \
  >"$demo/full.log" 2>&1
request | timeout 5 openssl s_client "${client[@]}" -sess_in "$demo/session.pem" \
  >"$demo/resumed.log" 2>&1
grep -E 'New, TLSv1.3|Reused, TLSv1.3|ALPN protocol|Verify return code' \
  "$demo/full.log" "$demo/resumed.log"
ctl shutdown
wait "$daemon_pid"
trap - EXIT
printf 'Demo logs and local test credentials are in %s\n' "$demo"
)
```

The first connection should report `New, TLSv1.3` with ALPN `http/1.1`.
The second should report `Reused, TLSv1.3`. The HTTP response gives the
client time to receive the post-handshake ticket before closing. If
`testssl.sh` is installed, run it before `ctl shutdown` with the test CA
in the scanner's trust inputs. The scanner flags the example leaf's
missing revocation URL. The M5.5 scan used a private CA with a signed CRL
served on loopback. [Bounded TLS policy scan](TODO.md#bounded-tls-policy-scan)

On 2026-11-25, this demo passed with OpenSSL 4.1.0, as did all 34 focused
CTest cases, including seven real-ring cases, with zero skips. Two live
workers kept their listener sockets and an established HTTPS connection
through certificate rotation and rejection of a mismatched key. Across
1,872 full handshakes, failures were zero. The short Release loopback run
with client TCP_NODELAY enabled measured medians of 1,543 full and 1,789
resumed handshakes/s per worker core. The subsequent testssl.sh 3.2.5
scan passed the TLS 1.3 policy checks. [M5.5 acceptance results and workload](TODO.md#m55-record-milestone-acceptance)

M5 handshakes stay inline on the worker. The measured
`coring_loop_ns_p999_upper_bound_max` of 2,097,152 ns (2.10 ms) is the
regression reference for that loopback workload. Production still needs
an agreed stall budget, representative measurements and M5.1 allocator and
provider qualification. Reconsider a helper thread if the deployment
exceeds its budget and profiles attribute the stalls to handshake work.
kTLS stays optional and unimplemented. [Stall-budget decision](TODO.md#stall-budget-decision)

### Mixed HTTPS and OpenSSL audit smoke

Run from the repository root in Bash with Python 3.11 or newer, OpenSSL
CLI, a C compiler and binutils. Use a fresh scratch directory and the
`run_log` function from [Build and test under /tmp](#build-and-test-under-tmp).
The second build enables arena diagnostics for the audit. The timing
trial uses the first build.

```bash
out=$(mktemp -d /tmp/coring5-m5.XXXXXX)
run_log "$out/config.log" cmake --preset coring5-debug -B "$out/debug" \
  -DCORING5_BUILD_TESTS=ON -DCORING5_WERROR=ON -DCMAKE_COMPILE_WARNING_AS_ERROR=ON
run_log "$out/build.log" cmake --build "$out/debug" --parallel 4 --target \
  coringd coringctl
run_log "$out/audit-config.log" cmake --preset coring5-debug -B "$out/diagnostic" \
  -DCORING5_BUILD_TESTS=ON -DCORING5_WERROR=ON -DCMAKE_COMPILE_WARNING_AS_ERROR=ON \
  -DCORING5_M5_ARENA_AUDIT=ON
run_log "$out/audit-build.log" cmake --build "$out/diagnostic" --parallel 4 --target \
  coringd coringctl coring5_unit_worker_fake coring5_it_reload coring5_unit_tls_ticket
M5_BIN="$out/debug/src/coring5" run_log "$out/mixed.log" \
  timeout --kill-after=8s 30s bash tools/m5_mixed_run.sh smoke "$out/mixed"
audit_status=0
M5_AUDIT_BUILD="$out/diagnostic" run_log "$out/audit.log" \
  timeout --kill-after=10s 35s bash tools/m5_audit.sh \
  "$out/mixed/profile.json" "$out/audit" || audit_status=$?
printf 'Artifacts in %s (audit exit %s)\n' "$out" "$audit_status"
test "$audit_status" -eq 0
```

The timing smoke uses two workers and requests both 1 KiB and 64 KiB
static responses. It warms up for one second, then offers 20 full and
20 explicitly resumed connections/s and 80 requests/s over eight
established connections for three seconds. It checks the CA, hostname,
TLS version, ALPN, reuse, the HTTP status and body digest, both TLS close
alerts, and full daemon drain. The audit replays the same TOML, CA and
responses at lower rates. It exits nonzero while required coverage is
missing or a criterion fails. Read `audit/audit.json` for the recorded
blockers, `audit/locks.log` for object addresses and module-relative PCs,
and `audit/live/daemon.log` for raw arena events.

Use `coringctl --socket "$sock" loop-histograms` to read the current
per-worker counters. The `loop-histograms-v1` header declares the worker
and bucket counts. Rows contain the zero-based worker index, cumulative
accepts and 48 noncumulative bucket counts since process start, one
count per bucket. Scrapes read the single-writer shards sequentially.
The runner records the time bracket for each boundary scrape, subtracts
like buckets and requires a nonempty window on every worker. It reports
the maximum window p99.9 and the cumulative in-load
`coring_loop_ns_p999_upper_bound_max` separately. The window measures
worker loop work, including scheduling delays.

Both runners take a profile and an empty output directory. The mixed
runner accepts a TOML profile or a captured `profile.json`. Set
`M5_CONFIG` or `config` for custom profiles. Supply `address` (numeric
listener IP), `port`, `hostname`, `ca`, `workers`,
`buffers_per_worker`, `keep_connections`, `warmup_seconds`,
`measure_seconds`, `timeout_seconds`, `start_timeout_seconds`,
`drain_timeout_seconds` and `launch_slack_seconds`. Set the `full`,
`resumed` and `keepalive` rates and in-flight limits under `[rates]`
and `[concurrency]`. Each `[[responses]]` entry gives `path`, `bytes`,
`sha256` and an integer `weight`, with weights totaling 100. Optional
`daemon_affinity`, `stall_limit_ns` and `mapped_artifacts` control
process placement, both stall comparisons and equality with the captured
ELF identity manifest. The audit accepts `diagnostic_overrides` for
a diagnostic manifest and rates, `expected_providers` for name/version
checks, and `M5_AUDIT_LIVE_TIMEOUT_SECONDS` for its live run deadline.
The custom runner uses a local generator and a fixed pool of established
connections. A profile with `qualification = true` fails while off-host
coordination, measured KeyUpdate, connection replenishment and release
provider attestation remain unavailable. [Production gates](TODO.md#qualification-checks-and-pass-criteria)

## Configuration reference

| Section | Fields and behavior |
| --- | --- |
| `[runtime]` | Restart-only. Defaults are `workers=1`, unpinned workers without `cpus`, and `max_connections_per_worker=10000`. Supply at least one CPU ID per worker when pinning. `buffer_count=1024` must be a power of two in 2–32768. `buffer_size=16384` accepts 512–1048576 bytes. `ring_sq_entries=2048` and `ring_cq_entries=8192` must be powers of two. SQ accepts 2–32768 and CQ accepts SQ–65536. `tick_ms=50` accepts 1–1000 ms. `drain_timeout_ms=10000` and `reload_ack_timeout_ms=5000` set shutdown and reload wait budgets. |
| Memory and pools | `runtime.relay_memory_mib=256` per worker backs L4 queues and HTTP Exchange bodies. `runtime.http1_stage_bytes=0` fixes the HTTP/1 stage budget at the startup `max_head_bytes + buffer_size`. An explicit budget must be at least that sum and at most 8 MiB. `[runtime.pools]` accepts `echo`, `l4` and `http1` reservations within the per-worker connection budget. A value of zero uses automatic sizing. The parser also reserves `http2` and `http3` pool keys for future adapters. |
| `[limits]` | Reloadable. Defaults in ms are `idle_timeout_ms=60000`, `header_timeout_ms=10000`, `connect_timeout_ms=3000` and `keepalive_timeout_ms=60000`. The first three must be at least `tick_ms`. Size defaults are `max_head_bytes=16384`, `max_headers=100` (HTTP/1 head parser ceiling 128), `max_uri_bytes=8192`, `queue_high_watermark=262144`, `queue_low_watermark=65536`. Keep low below high and high at least `buffer_size`. The startup stage budget caps future head-limit increases. HTTP/1 copies limits when head parsing begins, including buffered pipelined requests. The same copy applies to body framing, trailers, both Exchange streams and the proxy response. Established timers keep their deadline across reload. `max_requests=1000` limits HTTP requests per client connection. `max_request_body_bytes=0` and `max_requests=0` mean unlimited for their respective settings. |
| `[[listener]]` | Unique `name`, numeric `address` (for example `[::1]:18080`), and `protocol` of `echo` (default), `l4` (alias `tcp`) or `http1`. A positive `max_connections` contributes to the shared per-protocol pool budget on each worker. An explicit `[runtime.pools]` entry sets that pool's capacity and must cover the summed contributions. With automatic sizing, protocols with unspecified contributions divide the remaining budget. All listeners of a protocol draw from the same pool, so a listener can use more slots than its contribution while the pool has space. L4 requires `upstream`. HTTP/1 uses `route` to select a route set and can name a certificate set with `tls`. See [TLS status](#tls-status) before binding a set. |
| `[[certificate_set]]` | Up to 32 sets with unique, case-sensitive `name` values. Each requires `cert_file` and `key_file` for its default certificate. Up to 16 `[[certificate_set.sni]]` entries per set can name alternate certificate pairs. |
| `[[upstream]]` | Unique `name`, 1–64 concrete numeric `backends` with nonzero ports, and `policy`. The default is `round_robin` (alias `rr`). Use `least_conn` (alias `least_connections`) for least-connections selection. `connect_timeout_ms=0` inherits the global connect timeout. Positive overrides must be at least `tick_ms`. `max_fails=3` and `eject_time_ms=10000` govern passive connect-failure ejection. Set `max_fails=0` to disable ejection. |
| `[[route_set]]` | Unique `name`, with one or more `[[route_set.vhost]]` tables. A vhost declares `hosts` (exact names and `*.example.com`-style patterns), `default = true`, or both. Exact host wins, then longest matching wildcard suffix, then the default. Each vhost has one or more `[[route_set.vhost.location]]` entries with a canonical absolute `path`, an `action` from the table below, and `match = "prefix"` (default) or `"exact"`. Exact paths win over the longest segment prefix. Query strings are excluded from route lookup. A configured route miss returns 404. An HTTP listener without a route returns 501. |
| `[access_log]` | Optional and restart-only. Requires `path`. `rotate_bytes` and `rotate_files` both default to zero for append-only mode. Set both to positive values for rotation. |

For CPU pinning, run `python3 tools/coring5_cpus.py 4` and copy its output under `[runtime]`. Use `--node 0` to restrict the selection to a NUMA node. Run it under the service's effective affinity mask so the choices are available at startup.

| HTTP action | Fields and behavior |
| --- | --- |
| `respond` | Optional `status` (200–599, default 200) and `body` (default empty, up to 1 MiB). Status 204 and 304 require an empty body. |
| `redirect` | Required `target` sets the Location header and accepts up to 8192 printable ASCII bytes without spaces. `status` is 301, 302 (default), 303, 307 or 308. |
| `static_file` | `root` is an absolute directory path. The full request path maps beneath the root, including the location prefix. Optional `index` and `try_files` select a directory index or fallback file. Coring reads fresh metadata from the selected regular file's fd and supports GET, HEAD, single byte ranges, weak ETag and Last-Modified validators. |
| `reverse_proxy` | `upstream` names a backend group. The proxy forwards the original target, strips hop-by-hop fields, regenerates forwarding and framing headers, and streams through bounded queues. HTTP/1.1 upstream sockets can be reused after complete uploads and persistent, self-delimited responses. The worker probes cached sockets before reuse. An idempotent request can be retried once on transient failure within the connect budget before any upstream write succeeds. A bodyless HTTP/1.1 GET with `Connection: Upgrade`, a single `Upgrade: websocket`, and no `Expect`, `Content-Length` or `Transfer-Encoding` switches both directions to raw bytes after a matching upstream 101. Other protocol upgrades and CONNECT are unsupported. |

HTTP/1 client pipelining is serial. The server accepts Content-Length and chunked request bodies, validates and drops request trailers, and supports `Expect: 100-continue`. For chunked upstream responses, an HTTP/1.1 client can opt into permitted response trailers with `Connection: TE` and `TE: trailers`. The proxy regenerates these fields for the upstream hop and tracks forwarded, dropped and rejected trailers in stats. An early final response closes the client connection after the response. See [the shipped reverse-proxy example](deploy/coring.example.toml) for a single-route configuration.

### Limit inventory and live capacity

A valid file describes policy and the resources startup would request. `coringd --check-config` validates the shape, exact integer and string types, arithmetic, candidate endpoint conflicts, explicit CPU choices against the caller's affinity and PEM preparation in a separate control arena. Its success response is `configuration OK`. String and enum defaults apply only to absent keys. IP literals and filesystem paths must be free of embedded NUL bytes. Startup performs actual affinity changes, ring creation, allocation, bind/listen and root and log opens. Reload additionally checks the worker's startup capacities and the peak required alongside active and retiring resources. Prepare can reject an otherwise valid candidate while the current generation continues serving.

| Setting or resource | Scope, unit and class | Default and effective bound | Enforcement, update and observable failure |
| --- | --- | --- | --- |
| `runtime.workers`, `runtime.cpus` | Process count and CPU IDs, implementation and OS | 1 worker in 1–1024. An empty list inherits affinity. A supplied list must cover every worker, IDs are 0–4095 and the first N are used. The calling or service process supplies the allowed CPU mask. | Startup-only. Config rejects count, shape and ID errors. Startup can fail on affinity or thread creation. `limits` separates startup policy from the independently observed OS affinity mask. [Loader](src/coring5/config/Loader.cpp) · [Daemon](src/coring5/runtime/Daemon.cpp) · [WorkerGroup](src/coring5/runtime/WorkerGroup.cpp) |
| `runtime.max_connections_per_worker`, `runtime.pools.*`, `listener.max_connections` | Slots per worker and protocol, policy bounded by representation | Total default 10,000, in 1–2²⁰. Explicit pool and listener values allow 0–2²⁰. Zero means derive for a pool or unspecified for a listener. The validated total and listener sums fit the provisioned pools. HTTP/2 and HTTP/3 reservations have no serving admission. | Pool sizes are startup-only. Listener sizing contributions may change within those pools on reload. Connection admission uses shared live pool slots and sheds at exhaustion. `limits` reports sizing contributions, overrides, and per-worker physical capacity and occupancy. [Loader](src/coring5/config/Loader.cpp) · [ConnPools](include/coring5/runtime/ConnPools.hpp) · [Worker](src/coring5/runtime/Worker.cpp) |
| `[[listener]]`, TCP backlog and delivery | Configured process count, slots per worker, kernel socket resources | Zero configured by default. Each worker provisions 1024 physical slots. Listener port 0 lets the kernel allocate an endpoint. Nonzero ports use the 16-bit TCP field. Requested backlog is 4096, subject to the kernel limit. Reload has one delivery lane per worker and one pending attempt. | Prepared updates use concrete slots. Candidate peak includes still-owned slots plus new handles after reuse. Port conflicts from active and retiring sockets are checked at preparation. `limits` shows active, retiring, prepared and free slots and the reservation-time peak where available. [Capacity](include/coring5/base/Capacity.hpp) · [ListenOptions](include/coring5/net/ListenSocket.hpp) · [ConfigManager](src/coring5/runtime/ConfigManager.cpp) · [Mailbox](include/coring5/runtime/Mailbox.hpp) |
| File descriptors and memlock | Process, OS allowance and current occupancy | FD soft/hard ceiling comes from `RLIMIT_NOFILE`. Reload protects observed descriptors, listener accept credits, configured per-worker serving obligations and control/sink reserve. Candidate FD demand includes additional sockets, roots and TLS preparation. Memlock comes from `RLIMIT_MEMLOCK`. | Runtime-derived. Reload rejects unfunded preparation before acquiring candidate FDs. OS bind, open, registration and allocation errors remain possible. `limits` shows the observation and each protected term. [FD budget](src/coring5/runtime/ConfigManager.cpp) · [Serving FD ceiling](src/coring5/runtime/WorkerGroup.cpp) |
| `runtime.ring_sq_entries`, `runtime.ring_cq_entries` | Entries per worker, kernel and startup policy | 2048/8192 by default, both powers of two. SQ is 2–32768, CQ is SQ–65536. Two entries support the worker's initial mailbox and tick. | Startup-only. Coring verifies the resulting counts and reports setup failure with the requests and errno. Kernel features and resources also affect startup. `limits` reports requested and provisioned entries. [Ring](src/coring5/io/Ring.cpp) · [Worker](src/coring5/runtime/Worker.cpp) |
| `runtime.buffer_count`, `runtime.buffer_size` | Provided buffers and bytes per worker, kernel and policy | 1024 × 16 KiB by default. Counts are powers of two in 2–32768, bytes in 512–1 MiB. Buffer ID/group fields are 16-bit; the supported count is a separate bound. | Startup-only. Registration or slab allocation can fail. Receive depletion has existing retry or shed behavior. `limits` shows count, size, worker-held leases and returns awaiting publication. `stats` retains pressure counters. [BufferRing](src/coring5/io/BufferRing.cpp) |
| `runtime.relay_memory_mib` | MiB of backing budget per worker, policy | 256 MiB in 1–65536. Count is floor(bytes / `buffer_size`), at least four and below the reserved 32-bit null index. Provisioned with an L4 or HTTP/1 pool. A worker reports the actual chunk count and bytes per chunk. | Startup-only. The shared chunk pool can exhaust under load even when a configured watermark fits. L4 pauses under pressure when free chunks are below 1/8 capacity. `limits` reports occupancy and peak. [Worker](src/coring5/runtime/Worker.cpp) · [ChunkPool](include/coring5/mem/ChunkPool.hpp) |
| `runtime.http1_stage_bytes` and Exchange slots | Bytes and slots per worker, startup policy and implementation | Zero derives the budget from the first `max_head_bytes + buffer_size`, normally 32768. Explicit budgets cover that sum and stay within 8 MiB. Route scratch uses this budget. Physical stage chunks use `max(budget, 8320)` bytes for maximum-size Location output. Count is five per HTTP/1 slot; one Exchange slot per HTTP/1 slot. | Startup-only capacity. Reload must fit the startup budget. Allocation or insufficient free slots has the existing shed semantics. `limits` distinguishes the stage budget, physical chunk size, scratch and occupancy. [Loader](src/coring5/config/Loader.cpp) · [Worker](src/coring5/runtime/Worker.cpp) · [ServerSession](src/coring5/proto/http1session/ServerSession.cpp) |
| HTTP/1 `max_head_bytes`, `max_headers`, `max_uri_bytes` | Bytes and fields per head or trailer block, policy and fixed parser limits | Defaults 16384, 100 and 8192. Head is 256 up to the available stage budget minus `buffer_size`. Header count is 1–128. URI is 1–UINT32_MAX bytes within the head. Parser independently limits Connection tokens to eight and chunk extensions to 1024 bytes. | Request-scoped. Oversized downstream head or field count returns 431, URI returns 414, invalid upstream head fails at the gateway. Trailer handling follows framing and forwarding policy. `limits` reports published policy and the workers' applied generation. [Parser](src/coring5/proto/http1/Parser.cpp) · [ChunkedDecoder](include/coring5/proto/http1/ChunkedDecoder.hpp) |
| `max_requests`, `max_request_body_bytes` | Requests per connection and bytes per request, policy bounded by representation | 1000 and 0, with 0 meaning unlimited for each. Count accepts through UINT32_MAX and the session counter saturates there. Body accepts through INT64_MAX from TOML; length framing is independently uint64. Streamed response bodies have no total configurable byte ceiling. | Request-scoped. A lower connection count stops the next request once reached. Oversize request body returns 413 where a final response is still possible, otherwise the exchange is aborted. [ServerSession](src/coring5/proto/http1session/ServerSession.cpp) |
| `queue_high_watermark`, `queue_low_watermark` | Bytes per direction, policy | Default 262144/65536, with `0 <= low < high` and `high >= buffer_size`. For a provisioned L4 pool the maximum high is UINT32_MAX minus `buffer_size - 1`. One outstanding completion can add a full buffer to a queue that was just below high. | Both Exchange streams capture the request's pair of watermarks. L4 applies the latest pair to pause and resume, including retries after ENOBUFS. An already armed receive retains its full completion credit after a decrease. A shared chunk shortage remains possible. `limits` reports policy and chunk occupancy. [BodyStream](include/coring5/http/BodyStream.hpp) · [L4Conn](src/coring5/proto/l4/L4Conn.cpp) · [ChunkQueue](src/coring5/mem/ChunkQueue.cpp) |
| TLS transport slots and arenas | Slots and bytes per worker/session, fixed ceiling and live resources | `tls_sessions_per_worker=0` by default, through min(64, startup HTTP/1 slots). TLS listeners require a positive count. Wire bytes per slot are max(32 KiB, buffer_size) plus 64 KiB, plus one 16 KiB scratch per worker. OpenSSL budgets are 16 MiB control, 2 MiB plus 256 KiB per worker slot, and a 256 KiB quota per session, including allocator accounting. | Startup ceiling, transport backing prepared on enable. Withdrawal makes remaining slots ineligible while old sessions retire. Admission or allocation can reject at exhaustion. `limits` reports provisioned slots, occupancy and eligibility. It cannot infer an allocatable contiguous extent from the arena budget. [TLS preparation](src/coring5/runtime/TlsConfig.cpp) · [TLS transport](src/coring5/net/TlsTransport.cpp) |
| Certificate sets, SNI entries and catalogues | Counts, bytes and generation records, implementation | None by default. Up to 32 sets, 16 names per set, set names 1–64 ASCII bytes and exact DNS SNI names (253 bytes total, 63 per label). TLS catalogues share the process generation limit below. A generation record can remain while an individual set is pinned after catalogue release. | Prepared reload. Config rejects counts and invalid names. PEM, arena or retained-generation failures reject the candidate. `limits` shows published material counts and a separate control-owned count of tracked records and sets. [CertificateLoader](src/coring5/config/CertificateLoader.cpp) · [TLS preparation](src/coring5/runtime/TlsConfig.cpp) |
| Configuration generation retention | Records and reserved bytes per process | Four records total across the published configuration, the candidate and retiring generations. Combined 64 MiB reservation for configuration and prepared C++ storage. The existing TLS arenas and FD budget fund their backing separately. | Prepare rejects at exhaustion before publication. Retry after control can collect an eligible record. The reservation charges each generation conservatively, including shared backing. [Generation retention](src/coring5/runtime/ConfigGenerations.cpp) |
| Upstreams and idle reuse | Backends per upstream, slots per worker/backend, policy and implementation | No upstreams by default. Each group has 1–64 backends. `max_fails=3` in 0–UINT32_MAX, with 0 disabling ejection. Idle cache holds up to 64 per worker and four per backend. L4 dialer uses at most three attempts in one budget. HTTP may retry an eligible unsent request once. | Prepared upstream changes apply to future selections. Existing endpoint leases, failure/ejection state and idle eviction follow the upstream epoch. An unparkable idle socket closes. `stats` exposes dial pressure and `limits` reports idle occupancy. [UpstreamPool](src/coring5/upstream/UpstreamPool.cpp) · [IdleUpstreams](src/coring5/net/IdleUpstreams.cpp) |
| Timeouts and timer wheel | Milliseconds and internal ticks, policy and representation | Runtime defaults tick/drain/reload-ACK 50/10000/5000 ms, respective ranges 1–1000, 0–UINT32_MAX and 1–UINT32_MAX. Limits defaults idle/header/connect/keepalive 60000/10000/3000/60000. Idle/header/connect are at least tick and all are at most UINT32_MAX. Keepalive zero disables HTTP upstream reuse and schedules downstream idle expiration at the wheel's next eligible tick. Upstream connect override zero inherits; ejection time defaults to 10000 and accepts 1–UINT32_MAX. The 1024 wheel buckets are not the timeout range. | Runtime waits are startup-only. L4 preserves established absolute idle and per-direction write-stall deadlines across reload. Qualifying byte progress starts the next applicable interval using the current policy. HTTP/1 carries the captured request interval and any existing absolute write expiry into TLS. Only positive wire progress renews that stall using the captured interval. Handshake, keepalive and shutdown have distinct waits. The wheel rounds up, with 64-bit expiry ticks across multiple laps. [Loader](src/coring5/config/Loader.cpp) · [TimerWheel](src/coring5/io/TimerWheel.cpp) · [FailStop](include/coring5/io/FailStop.hpp) |
| TOML, IDs, OpTag and wire widths | Encoding, fixed representation | Signed 64-bit TOML integers, field-specific narrowing, 16-bit worker ID and TCP port, 32-bit listener/upstream IDs and 64-bit snapshot generation. OpTag packs 32-bit generation, 20-bit index, 5-bit kind, 4-bit pool and 3-bit aux. Chunk size line accepts at most 16 hex digits and checks total uint64 length. | No configurable width. Syntax/type, arithmetic or representation rejection names the affected field. Prepare rejects an exhausted listener, upstream or generation ID before publication. Zero is reserved and the running generation continues serving. [Types](include/coring5/base/Types.hpp) · [OpTag](include/coring5/io/OpTag.hpp) · [ChunkedDecoder](src/coring5/proto/http1/ChunkedDecoder.cpp) |
| Route response, files and access log | Status, bytes, count and OS path widths | Respond 200 by default, allowed 200–599 and 1 MiB body (empty for 204/304). Redirect 302 by default, allowed 301/302/303/307/308 and 1–8192 visible ASCII bytes for target. Explicit `try_files` has 1–8 entries. Paths obey `NAME_MAX` and `PATH_MAX`, with suffix space for rotated logs. Log off by default. Rotation accepts paired positive threshold and archive count 1–255, or both zero. Queue is 4096 records per worker. | Routes are prepared updates, log settings startup-only. File permissions and resource availability are startup or request-time checks. Rotation preserves whole records and queue saturation drops records to the existing stats counter. [Routes](src/coring5/config/RouteLoader.cpp) · [AccessLogWriter](src/coring5/obs/AccessLogWriter.cpp) |
| HTTP virtual hosts | DNS and representation, bytes per name and label | 1–253 total, 1–63 per label. Configuration checks the suffix of a wildcard. Lookup removes an optional 16-bit port and one trailing dot before checking DNS widths. All 253 bytes of the lowercase lookup array are usable. A bracketed IPv6 literal instead needs a NUL-free address shorter than `INET6_ADDRSTRLEN` for the terminator. | Fixed. Invalid patterns reject configuration. Invalid authorities fail lookup before fallback. Prepared routes apply to future requests. [RouteLoader](src/coring5/config/RouteLoader.cpp) · [Routes](src/coring5/config/Routes.cpp) |
| Access record | Fixed representation per logged request | Method 8 bytes and target 96 bytes, each with a separate length and no terminator. Duration saturates at UINT32_MAX microseconds. | Logging keeps the leading bytes of a longer field. The writer escapes bytes after capture. These widths do not constrain HTTP admission. [AccessRecord](include/coring5/obs/AccessLog.hpp) · [Capture](src/coring5/proto/http1conn/Http1Conn.cpp) · [Writer](src/coring5/obs/AccessLogWriter.cpp) |

Run `coringctl --socket PATH limits` to see policy, startup allocations and sampled headroom. The published configuration, individual worker observations and FD enumeration are independent samples. The capacity fields in each worker record form one sample with its applied generation and age. An age above three configured ticks is marked stale. A candidate row, when present, gives new and reused slots and requested FDs. Its reservation-time worker peak is reported only after that worker has observed the attempt. The FD calculation in the sampled row includes existing observations and zero new candidate FDs. It is an estimate using the same protection formula as Prepare, with bounded diagnostic enumeration. A control-plane busy state or unavailable source is explicit. Provisioned TLS storage can be ineligible for admission, and freed TLS generation records can require control-side collection. No sample grants a reservation. The existing `status` and `stats` responses remain available. [Limits renderer](src/coring5/runtime/Limits.cpp)

`cpu_policy` reports inherited or pinned affinity, with `configured_cpu` for pinning. Control separately queries each live thread for `effective_cpus`, its allowed CPU set at query time. This field carries no execution CPU measurement. A busy control plane, missing worker or failed query yields `unavailable`. For provided buffers, `buffers_worker_leased` counts dispatched leases and `buffers_returned_unpublished` counts returns awaiting publication. The kernel can already have selected other buffers whose CQEs await dispatch. Both `buffers_selected_undispatched` and `buffers_kernel_available` are unavailable. Subtracting the observed counts from capacity cannot establish receive credit.

`generation_retention` reports the active generation, pending delivery, occupied records, reservation credits, releases and retention rejections. An aborted attempt can have the same number as a successful retry. The record's state identifies the published snapshot. A pending attempt keeps its owners through terminal handoff. Snapshot and route loans keep their private backing reserved until control collects it. A weak reference can acquire a live loan until its last strong reference is gone. Prepare copies externally owned route data into independent storage and can share already verified backing. The TLS catalogue row counts TLS owners in the shared table. Byte credits represent the bounded reservation, with separate TLS arena and FD budgets.

After workers join, `generation_retention=closed` ends runtime accounting and identifies the administrative snapshot. The manager and in-process borrowers may continue to hold ordinary configuration data until their final loan is released. `released_records` counts records collected before accounting closed.

The [limits client](src/coring5/apps/coringctl/main.cpp) uses one 1000 ms monotonic deadline from connect through request transmission, synchronous dispatch and response EOF. Partial I/O and interruptions consume the same budget. It prints a complete versioned response ending in `limits_end=1` up to 16 MiB. On timeout, busy socket, truncation or overflow it reports unavailability on stderr and exits nonzero without printing a partial sample. A CLI-triggered reload can block the synchronous daemon dispatcher. During that block the daemon may return neither a snapshot nor a busy response. The client times out independently and serving workers continue to process traffic. Responsive reload transactions belong to [M6.03](TODO.md#m6-03). Run the separate [CLI regression](tests/coring5/integration/limits_cli.py) with the build's `src/coring5` directory as its argument.

### Directory indexes and SPA fallback

`index` defaults to `"index.html"` and accepts one literal filename. With `try_files` omitted, a directory request such as `/`, `/docs` or `/docs/` serves that directory's index. A missing file returns 404. An existing directory without a usable index returns 403.

```toml
[[route_set.vhost.location]]
path = "/"
action = "static_file"
root = "/srv/app/dist"
index = "index.html"
try_files = ["$uri", "$uri/", "/index.html"]
```

`try_files` accepts one to eight strings in lookup order. `$uri` probes for a regular file at the decoded request path, without the query. `$uri/` probes for the index in that directory. Literal candidates start with `/` and are relative to the pinned root. A literal ending in `/` probes for its directory's index. Use literal names without URL escapes, query strings, fragments or dot segments. In the example, an existing asset or directory index wins. A missing client-side route falls through to `/index.html` within the same route. If all candidates miss, the response is 404.

Every candidate stays beneath the pinned root. Lookup rejects symlinks and mount crossings and stops on containment failures. Reload applies the new lookup policy to subsequent requests. A lookup already in progress uses the root and policy it started with.

Focused filesystem, configuration and FakeRing tests cover this lookup path. [Verification record](TODO.md#bounded-closeout-verification)

## Reload, access logs and shutdown

- Save the full updated TOML at the original path and run `"$bin/coringd" --config "$cfg" --check-config`. Use `ctl reload` or send SIGHUP with `kill -HUP "$daemon_pid"`. SIGHUP writes the reload result to the daemon log. Limits, listeners, routes and upstreams can change within startup capacity. Kept HTTP connections select current routes between requests. Runtime or access-log settings require a restart. Parse, validation and preparation errors leave the old configuration serving. Check for `acked=true` and use `ctl status` to check the published generation. With `acked=false`, the wait timed out and workers can still apply the update. A worker apply error can leave a partially applied configuration even when status shows the new generation.
- `[access_log]` records HTTP/1 requests. Set `path` to a regular file in an existing writable directory. Omit both rotation settings or set both to zero for append-only logging. Set positive `rotate_bytes` and `rotate_files` (1–255) to rotate before a new record would exceed the limit. An oversized record gets its own file. `.1` is the newest archive. The writer keeps the fd open and owns rotation. With rotation enabled the log path must be free of a trailing symlink.
- Log rows are tab-separated. Fields are request-start Unix ms, elapsed µs, listener ID, ingress and egress byte counts, status, method and request target. Method and target are bounded, and the writer percent-escapes control/non-ASCII bytes and percent signs. A full worker log ring drops records and increments `coring_access_log_dropped_total`. Check `coring_access_log_sink_errno` for writer failures.
- `ctl shutdown`, SIGTERM and SIGINT stop accepts and drain active work up to `drain_timeout_ms`, then cancel outstanding I/O and reap connections. The writer flushes queued access records after producers stop. In the demo, run `ctl shutdown`, then `wait "$daemon_pid"` and stop the Python backend with `kill "$origin_pid"`. A log sink failure makes the daemon exit with status 1.
- For a systemd deployment, review the supplied unit. Install the binaries with `cmake --install "$out/release" --prefix /usr/local` and point both start commands at `/usr/local/sbin/coringd`. Set the config path and give the service user access to static roots, the socket directory and a writable log directory under the unit's filesystem restrictions. Keep `TimeoutStopSec` longer than the configured drain budget to allow for cleanup and the final log flush. [Supplied systemd unit](deploy/coringd.service)

## L4 relay and benchmarks

The following standalone configuration proxies a TCP echo backend. Save it as a separate file and start a second daemon using a different control socket.

```toml
[runtime]
workers = 2
max_connections_per_worker = 512
buffer_count = 256

[[listener]]
name = "relay"
protocol = "l4"
address = "127.0.0.1:19000"
upstream = "echo"

[[listener]]
name = "backend"
protocol = "echo"
address = "127.0.0.1:19001"

[[upstream]]
name = "echo"
backends = ["127.0.0.1:19001"]
```

The benchmark harness runs directly with Python. The CMake integration targets for focused checks are `coring5_it_echo`, `coring5_it_l4`, `coring5_it_http1_handlers` and `coring5_it_reload`. Use a Release build for measurements.

```bash
# One request/response per TCP connection through the relay.
python3 bench/coring5/tcp_load.py 19000 --connections 1000000 --clients 16 --bytes 3
# Keep one TCP connection open per load process for the direct echo benchmark.
python3 bench/coring5/tcp_load.py 19001 --seconds 20 --clients 16 --bytes 1024
# HTTP keep-alive benchmark against the demo server.
oha -z 30s -c 64 http://127.0.0.1:18080/
```

For the churn run, record `ls /proc/<daemon-pid>/fd` before and after traffic with admin clients disconnected. Query `stats` after quiescence and verify that live connections, relay chunks in use and stale events are zero. Benchmark echo with one, two and four workers using the same client processes and payload. Pin clients to different cores from workers for each run. Record throughput, load, metrics and the host configuration.

For a bandwidth comparison, run `iperf3 -s -B 127.0.0.1 -p 5201`, change the relay upstream to `127.0.0.1:5201`, and reload. Compare `iperf3 -c 127.0.0.1 -p 5201 -t 20 -P 4` directly with `iperf3 -c 127.0.0.1 -p 19000 -t 20 -P 4` through the relay. Use the same run length, parallelism and CPU placement. To compare HTTP with nginx, use the same inline body, pinned worker count, keep-alive settings, client concurrency, warmup and measurement duration for both.

M3 physical-link throughput acceptance is deferred because the audit setup has one host. The recorded loopback measurements characterize that host. The physical-link check needs endpoints on a representative link and a direct baseline over the same network path. [Milestone status and measurements](TODO.md)

## Troubleshooting and invariants

| Symptom | Check |
| --- | --- |
| Worker startup fails at `io_uring` with `EPERM` or tests skip | Check kernel, seccomp, `kernel.io_uring_disabled` and process permissions. Run real-ring checks on a permitted host. |
| Cannot pin to CPU | Compare `[runtime].cpus` with the effective affinity mask and cpuset. |
| Bind or socket failure | Check port occupancy, numeric addresses, control socket parent permissions and whether another instance is using the path. |
| 404 or 501 | Check the listener's route binding, Host and path selection. For static files, confirm the full path beneath the root and the daemon user's permissions. |
| 502, 503, 504 or early connection close | Check the origin, upstream framing and timeout metrics. Inspect connection rejections, accept errors, `coring_nobufs_total`, `coring_sq_full_total`, `coring_cq_overflow_total` and `coring_relay_shed_total` for capacity pressure. |
| Config check passes and reload fails | Check restart-only settings, startup pool/stage sizes, bind and directory access, worker ACK status and the running generation. |
| `coring_stale_events_total` grows | Own-operation completions must resolve to live generation handles. Capture the workload and worker stats for a lifecycle regression. |

For I/O changes, verify that every successfully queued operation is counted, closing waits for all completions, reaping follows the CQE batch, and pool slots and buffer leases return to their initial counts after drain. Keep data-path memory bounded by fixed pools and queue watermarks, arm deadlines for waits, and run both FakeRing schedules and real-ring tests. Keep configuration preparation on the control thread and preserve the sans-I/O module boundaries.
