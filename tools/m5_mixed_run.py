"""Fixed-rate TLS 1.3 workload and Coring worker-loop measurement."""
import argparse
import concurrent.futures
import hashlib
import http.client
import io
import json
import math
import os
from pathlib import Path
import re
import signal
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time
import tomllib


def run(args, timeout, **kwargs):
    return subprocess.run(args, check=True, timeout=timeout, text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **kwargs).stdout


def save(path, data):
    path.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n")


def histograms(text, workers):
    header, *rows = text.splitlines()
    if header != f"loop-histograms-v1 {workers} 48" or len(rows) != workers:
        raise ValueError("invalid histogram header or missing worker")
    samples = {}
    for row in rows:
        worker, accepts, *buckets = map(int, row.split())
        if (worker not in range(workers) or worker in samples or len(buckets) != 48
                or any(not 0 <= v < 2**64 for v in [accepts, *buckets])):
            raise ValueError(f"invalid histogram row for worker {worker}")
        samples[worker] = (accepts, buckets)
    return samples


def window(before, after):
    result = {}
    for worker, (accepts, buckets) in before.items():
        end_accepts, end_buckets = after[worker]
        deltas = [y - x for x, y in zip(buckets, end_buckets, strict=True)]
        total = sum(deltas)
        reset = end_accepts < accepts or min(deltas) < 0
        upper = None
        if not reset and total:
            target = int(float(total) * 0.999)
            seen = 0
            for bucket, count in enumerate(deltas):
                seen += count
                if seen > target:
                    upper = 0 if bucket == 0 else 1 << bucket
                    break
        result[worker] = {
            "samples": None if reset else total, "bucket_deltas": deltas,
            "counter_reset": reset, "missing_samples": not reset and not total,
            "p999_upper_bound_ns": upper, "accepts": end_accepts - accepts,
        }
    return result


def smoke(out, diagnostic=False):
    host = "www.coring.test"
    # Follow the guide's local CA and P-256 server certificate recipe.
    key = ["-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-noenc"]
    commands = [
        ["req", "-x509", *key, "-days", "2", "-subj", "/CN=Coring local test CA",
         "-addext", "basicConstraints=critical,CA:TRUE",
         "-addext", "keyUsage=critical,keyCertSign,cRLSign",
         "-keyout", "ca.key", "-out", "ca.pem"],
        ["req", "-new", *key, "-subj", f"/CN={host}", "-addext",
         f"subjectAltName=DNS:{host}", "-addext", "extendedKeyUsage=serverAuth",
         "-keyout", "leaf.key", "-out", "leaf.csr"],
        ["x509", "-req", "-in", "leaf.csr", "-copy_extensions", "copy",
         "-CA", "ca.pem", "-CAkey", "ca.key", "-days", "2", "-out", "leaf.pem"],
    ]
    (out / "certificates.log").write_text(
        "".join(run(["openssl", *cmd], 5, cwd=out) for cmd in commands))
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]
    fixtures = [("/small", b"a" * 1024, 90), ("/large", b"b" * 65536, 10)]
    web = out / "www"
    web.mkdir()
    for path, payload, _ in fixtures:
        (web / path.lstrip("/")).write_bytes(payload)
    routes = "".join(f"""
[[route_set.vhost.location]]
path = "{path}"
match = "exact"
action = "static_file"
root = {json.dumps(str(web))}
""" for path, _, _ in fixtures)
    config = out / "coring.toml"
    config.write_text(f"""
[runtime]
workers = 2
max_connections_per_worker = 128
tls_sessions_per_worker = 32
buffer_count = 256
relay_memory_mib = 16

[[listener]]
name = "https"
address = "127.0.0.1:{port}"
protocol = "http1"
tls = "edge"
route = "web"

[[certificate_set]]
name = "edge"
cert_file = {json.dumps(str(out / "leaf.pem"))}
key_file = {json.dumps(str(out / "leaf.key"))}

[[route_set]]
name = "web"
[[route_set.vhost]]
default = true
{routes}""")
    return {
        "loopback_smoke": True, "config": str(config), "address": "127.0.0.1", "port": port,
        "hostname": host, "ca": str(out / "ca.pem"), "workers": 2,
        "buffers_per_worker": 256, "warmup_seconds": 1, "measure_seconds": 3,
        "timeout_seconds": 3, "start_timeout_seconds": 8, "drain_timeout_seconds": 5,
        "keep_connections": 8, "launch_slack_seconds": 0.150 if diagnostic else 0.050,
        "rates": ({"full": 3, "resumed": 3, "keepalive": 12} if diagnostic
                  else {"full": 20, "resumed": 20, "keepalive": 80}),
        "concurrency": {"full": 8, "resumed": 8, "keepalive": 8},
        "responses": [{"path": path, "sha256": hashlib.sha256(payload).hexdigest(),
                       "bytes": len(payload), "weight": weight}
                      for path, payload, weight in fixtures],
    }


def positive(value):
    return isinstance(value, (int, float)) and math.isfinite(value) and value > 0


def validate(p):
    for name in ("workers", "buffers_per_worker", "keep_connections", "port"):
        if not isinstance(p[name], int) or p[name] <= 0:
            raise ValueError(f"{name} must be a positive integer")
    for name in ("measure_seconds", "timeout_seconds", "start_timeout_seconds",
                 "drain_timeout_seconds", "launch_slack_seconds"):
        if not positive(p[name]):
            raise ValueError(f"{name} must be finite and positive")
    if p["warmup_seconds"] != 0 and not positive(p["warmup_seconds"]):
        raise ValueError("invalid warmup_seconds")
    for stream in ("full", "resumed", "keepalive"):
        if not positive(p["rates"][stream]) or int(p["rates"][stream] * p["measure_seconds"]) < 1:
            raise ValueError(f"measurement must offer work for {stream}")
        limit = p["concurrency"][stream]
        if not isinstance(limit, int) or limit <= 0:
            raise ValueError(f"invalid concurrency for {stream}")
    if p["concurrency"]["keepalive"] != p["keep_connections"]:
        raise ValueError("keepalive concurrency must equal keep_connections")
    for key in ("hostname", "address"):
        if not p[key] or not p[key].isascii() or any(c.isspace() for c in p[key]):
            raise ValueError(f"invalid {key}")
    responses = p["responses"]
    if not responses or sum(row["weight"] for row in responses) != 100:
        raise ValueError("response weights must add to 100")
    for row in responses:
        if (not isinstance(row["weight"], int) or row["weight"] <= 0
                or not isinstance(row["bytes"], int) or row["bytes"] < 0
                or not re.fullmatch(r"[a-f0-9]{64}", row["sha256"])
                or not re.fullmatch(r"/[!-~]*", row["path"])):
            raise ValueError("invalid response expectation")
    if p.get("stall_limit_ns") is not None and not positive(p["stall_limit_ns"]):
        raise ValueError("invalid stall_limit_ns")


class DeadlineReader:
    """Keep one absolute deadline across HTTPResponse's buffered reads."""
    def __init__(self, sock, deadline):
        self.sock = sock
        self.deadline = deadline

    def makefile(self, mode):
        class Reader(io.RawIOBase):
            def readable(self):
                return True

            def readinto(reader, buffer):
                set_timeout(self.sock, self.deadline)
                return self.sock.recv_into(buffer)

        return io.BufferedReader(Reader())


def set_timeout(sock, deadline):
    left = deadline - time.monotonic()
    if left <= 0:
        raise TimeoutError("TLS work deadline expired")
    sock.settimeout(left)


class Traffic:
    def __init__(self, profile):
        self.p = profile
        self.context = ssl.create_default_context(cafile=profile["ca"])
        self.context.minimum_version = self.context.maximum_version = ssl.TLSVersion.TLSv1_3
        self.context.set_alpn_protocols(["http/1.1"])
        self.session = None
        self.idle = []
        self.responses = [
            row for row in profile["responses"] for _ in range(row["weight"])]
        self.address = socket.getaddrinfo(profile["address"], profile["port"],
                                          type=socket.SOCK_STREAM,
                                          flags=socket.AI_NUMERICHOST)[0]

    def connect(self, session, deadline):
        family, kind, proto, _, address = self.address
        with socket.socket(family, kind, proto) as tcp:
            tcp.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            set_timeout(tcp, deadline)
            tcp.connect(address)
            tls = self.context.wrap_socket(tcp, server_hostname=self.p["hostname"],
                                           session=session, do_handshake_on_connect=False)
        try:
            set_timeout(tls, deadline)
            tls.do_handshake()
            if tls.version() != "TLSv1.3" or tls.selected_alpn_protocol() != "http/1.1":
                raise ValueError("unexpected TLS version or ALPN")
            if not tls.getpeercert() or tls.session_reused != (session is not None):
                raise ValueError("unexpected trust or TLS resumption result")
        except BaseException:
            tls.close()
            raise
        return tls

    def request(self, tls, index, close, deadline):
        # Coprime stride distributes weighted responses without network-dependent randomness.
        row = self.responses[(index * 37) % len(self.responses)]
        mode = "close" if close else "keep-alive"
        set_timeout(tls, deadline)
        tls.sendall(f'GET {row["path"]} HTTP/1.1\r\nHost: {self.p["hostname"]}\r\n'
                    f'Connection: {mode}\r\n\r\n'.encode("ascii"))
        with http.client.HTTPResponse(DeadlineReader(tls, deadline), method="GET") as reply:
            reply.begin()
            if reply.status != 200 or reply.will_close != close:
                raise ValueError(f"unexpected HTTP status or connection mode: {reply.status}")
            payload = reply.read(row["bytes"] + 1)
            if (len(payload) != row["bytes"]
                    or hashlib.sha256(payload).hexdigest() != row["sha256"]
                    or reply.read(1)):
                raise ValueError("response body mismatch")

    def close_tls(self, tls, deadline):
        set_timeout(tls, deadline)
        with tls.unwrap() as tcp:
            # Keep TCP open until Coring consumes our close_notify and closes.
            set_timeout(tcp, deadline)
            if tcp.recv(1):
                raise ValueError("unexpected bytes after TLS shutdown")

    def seed(self):
        deadline = time.monotonic() + self.p["timeout_seconds"]
        with self.connect(None, deadline) as tls:
            self.request(tls, 0, True, deadline)
            session = tls.session
            if not session.has_ticket:
                raise ValueError("no TLS 1.3 resumption ticket was issued")
            self.session = session
            self.close_tls(tls, deadline)
        for index in range(self.p["keep_connections"]):
            deadline = time.monotonic() + self.p["timeout_seconds"]
            tls = self.connect(None, deadline)
            self.idle.append(tls)
            self.request(tls, index, False, deadline)

    def job(self, stream, index, tls, deadline):
        if tls is not None:
            self.request(tls, index, False, deadline)
            return False
        session = self.session if stream == "resumed" else None
        with self.connect(session, deadline) as peer:
            self.request(peer, index, True, deadline)
            reused = peer.session_reused
            self.close_tls(peer, deadline)
            return reused

    def drain(self):
        failures = []
        # Close all peers concurrently so cleanup is bounded by one deadline.
        def close(tls):
            with tls:
                self.close_tls(tls, time.monotonic() + self.p["timeout_seconds"])

        peers, self.idle = self.idle, []
        if peers:
            with concurrent.futures.ThreadPoolExecutor(max_workers=len(peers)) as pool:
                for future in [pool.submit(close, peer) for peer in peers]:
                    try:
                        future.result()
                    except (OSError, ValueError) as error:
                        failures.append(str(error))
        return failures


class MissedLaunch(Exception):
    pass


class Load:
    def __init__(self, traffic, seconds):
        self.traffic = traffic
        self.p = traffic.p
        self.seconds = seconds
        self.counts = {}
        self.stop = threading.Event()
        self.ready = threading.Event()
        self.pool = concurrent.futures.ThreadPoolExecutor(max_workers=3)
        self.tasks = []

    def __enter__(self):
        for stream in ("full", "resumed", "keepalive"):
            self.tasks.append(self.pool.submit(self.drive, stream))
        return self

    def launch(self):
        self.start = time.monotonic()
        self.end = self.start + self.seconds
        self.ready.set()

    def __exit__(self, exc_type, *_):
        if exc_type is not None:
            self.stop.set()
            self.ready.set()
        self.pool.shutdown(wait=True)
        if exc_type is None:
            for task in self.tasks:
                task.result()

    def drive(self, stream):
        self.ready.wait()
        if self.stop.is_set():
            return
        rate = self.p["rates"][stream]
        limit = self.p["concurrency"][stream]
        offered = int(rate * self.seconds)
        counts = self.counts[stream] = dict(
            offered=offered, offered_per_second=rate, started=0, completed=0,
            completed_in_window=0, missed=0, failed=0, reused=0, resets=0, errors=[])
        active = {}

        def reap():
            for future, tls in list(active.items()):
                if not future.done():
                    continue
                del active[future]
                try:
                    reused, done = future.result()
                    counts["started"] += 1
                    counts["completed"] += 1
                    counts["completed_in_window"] += done < self.end
                    counts["reused"] += reused
                    if tls is not None:
                        self.traffic.idle.append(tls)
                except MissedLaunch:
                    counts["missed"] += 1
                    if tls is not None:
                        self.traffic.idle.append(tls)
                except Exception as error:
                    counts["started"] += 1
                    counts["failed"] += 1
                    counts["resets"] += isinstance(error, ConnectionResetError)
                    if len(counts["errors"]) < 8:
                        counts["errors"].append(f"{type(error).__name__}: {error}")
                    if tls is not None:
                        tls.close()

        def work(number, peer, scheduled):
            now = time.monotonic()
            if (self.stop.is_set() or now >= self.end
                    or now - scheduled > self.p["launch_slack_seconds"]):
                raise MissedLaunch
            deadline = now + self.p["timeout_seconds"]
            return self.traffic.job(stream, number, peer, deadline), time.monotonic()

        with concurrent.futures.ThreadPoolExecutor(max_workers=limit) as pool:
            for index in range(offered):
                scheduled = self.start + index / rate
                if self.stop.wait(max(0, scheduled - time.monotonic())):
                    counts["missed"] += offered - index
                    break
                reap()
                now = time.monotonic()
                if (now >= self.end or now - scheduled > self.p["launch_slack_seconds"]
                        or len(active) >= limit
                        or (stream == "keepalive" and not self.traffic.idle)):
                    counts["missed"] += 1
                    continue
                peer = self.traffic.idle.pop(0) if stream == "keepalive" else None
                active[pool.submit(work, index, peer, scheduled)] = peer
            concurrent.futures.wait(active)
            reap()
        counts["achieved_per_second"] = counts["completed_in_window"] / self.seconds
        counts["completed_per_second_offered_window"] = counts["completed"] / self.seconds
        if stream != "keepalive":
            counts["achieved_per_second_per_worker_core"] = (
                counts["achieved_per_second"] / self.p["workers"])


PRESSURE = ("connections_rejected_total", "accept_errors_total", "stale_events_total",
            "sq_full_total", "cq_overflow_total", "nobufs_total")


def sha256(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def mapped_artifacts(pid, out, timeout):
    maps = Path(f"/proc/{pid}/maps").read_text()
    (out / "maps.txt").write_text(maps)
    paths = {Path(f"/proc/{pid}/exe").resolve(strict=True)}
    paths.update(Path(parts[5]) for row in maps.splitlines()
                 if len(parts := row.split(maxsplit=5)) == 6 and parts[5].startswith("/")
                 and (Path(parts[5]).name.startswith(("libssl.so", "libcrypto.so"))
                      or "/ossl-modules/" in parts[5]))
    artifacts = {}
    for path in sorted(paths):
        match = re.search(r"Build ID: (\w+)", run(["readelf", "-n", path], timeout))
        artifacts[str(path)] = {"sha256": sha256(path), "build_id": match[1] if match else None}
    return artifacts


def scrape(ctl, out, stage):
    for command in ("status", "stats"):
        (out / f"{stage}.{command}").write_text(ctl(command))
    metrics = (out / f"{stage}.stats").read_text().splitlines()
    return {line.split()[0]: int(line.split()[1]) for line in metrics
            if len(line.split()) == 2}


def trial(p, out, socket_path):
    timeout = p["timeout_seconds"]
    binary = Path(os.environ["M5_BIN"]).resolve()
    config_path = p.get("config") if p.get("loopback_smoke") else os.environ.get("M5_CONFIG", p.get("config"))
    if not config_path:
        raise ValueError("set M5_CONFIG or specify config in the profile")
    config = Path(config_path).resolve()
    opts = [binary / "coringd", "--config", config]
    inputs = [config, Path(p["ca"]).resolve(), binary / "coringctl"]
    if p.get("loopback_smoke"):
        fixture_root = config.parent
        inputs.extend(fixture_root / path for path in ("leaf.pem", "www/small", "www/large"))
    save(out / "inputs.json", {str(path): sha256(path) for path in inputs})
    (out / "check-config.log").write_text(run([*opts, "--check-config"], timeout))
    affinity = p.get("daemon_affinity")
    if affinity:
        opts = ["taskset", "-c", affinity, *opts]
    traffic = Traffic(p)
    env = os.environ.copy()
    if preload := env.pop("M5_DIAGNOSTIC_PRELOAD", None):
        env["LD_PRELOAD"] = preload
    elif env.get("LD_PRELOAD"):
        raise ValueError("LD_PRELOAD must be unset for a timing trial")

    def ctl(command):
        return run([binary / "coringctl", "--socket", socket_path, command], timeout)

    with (out / "daemon.log").open("w") as log:
        daemon = subprocess.Popen([*opts, "--control", socket_path],
                                  stdout=log, stderr=log, env=env)
        try:
            deadline = time.monotonic() + p["start_timeout_seconds"]
            while True:
                try:
                    if ctl("ping").strip() == "PONG":
                        break
                except subprocess.CalledProcessError:
                    pass
                if daemon.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError("daemon failed to become ready; see daemon.log")
                time.sleep(0.025)
            artifacts = mapped_artifacts(daemon.pid, out, timeout)
            save(out / "mapped-artifacts.json", artifacts)
            if "mapped_artifacts" in p and p["mapped_artifacts"] != artifacts:
                raise ValueError("mapped artifact IDs or hashes differ from the profile")
            traffic.seed()
            if p["warmup_seconds"]:
                with Load(traffic, p["warmup_seconds"]) as warmup:
                    warmup.launch()
                save(out / "warmup.json", warmup.counts)
            initial = scrape(ctl, out, "before")

            def capture(name):
                start = time.monotonic_ns()
                data = ctl("loop-histograms")
                end = time.monotonic_ns()
                (out / f"{name}.histograms").write_text(data)
                return histograms(data, p["workers"]), [start, end]

            with Load(traffic, p["measure_seconds"]) as measure:
                first, first_ns = capture("before")
                measure.launch()
                time.sleep(max(0, measure.start + measure.seconds / 2 - time.monotonic()))
                in_load = scrape(ctl, out, "in-load")
                if time.monotonic() >= measure.end:
                    raise RuntimeError("in-load stats did not finish within offered window")
                (out / "in-load.maps").write_text(Path(f"/proc/{daemon.pid}/maps").read_text())
                time.sleep(max(0, measure.end - time.monotonic()))
                last, last_ns = capture("end")
            close_errors = traffic.drain()
            deadline = time.monotonic() + p["drain_timeout_seconds"]
            expected_buffers = p["workers"] * p["buffers_per_worker"]
            while True:
                drained = scrape(ctl, out, "drained")
                if (drained["coring_connections_live"] == 0
                        and drained["coring_buffers_free"] == expected_buffers):
                    break
                if time.monotonic() >= deadline:
                    break
                time.sleep(0.025)
            ctl("shutdown")
            if daemon.wait(timeout=p["drain_timeout_seconds"]):
                raise RuntimeError("daemon exited unsuccessfully")

            workers = window(first, last)
            valid = [row["p999_upper_bound_ns"] for row in workers.values()
                     if row["p999_upper_bound_ns"] is not None]
            maximum = max(valid) if len(valid) == p["workers"] else None
            cumulative = in_load["coring_loop_ns_p999_upper_bound_max"]
            resets = []
            pressure = {}
            for name in (*PRESSURE, 'closes_total{reason="reset"}'):
                key = "coring_" + name
                values = [(stage.get(key, 0) if name.startswith("closes_total") else stage[key])
                          for stage in (initial, in_load, drained)]
                if values != sorted(values):
                    resets.append(key)
                pressure[key] = values[-1] - values[0]
            errors = list(close_errors)
            if not preload:
                with (out / "daemon.log").open() as daemon_log:
                    if any(line.startswith("M5_HOOKS_INSTALLED") for line in daemon_log):
                        errors.append("timing run used an arena diagnostic build")
            if maximum is None:
                errors.append("missing worker samples or histogram/accept counter reset")
            if in_load["coring_workers"] != p["workers"]:
                errors.append("wrong worker count")
            if resets or any(pressure.values()) or any(initial["coring_" + x] for x in PRESSURE):
                errors.append("unexpected daemon pressure, connection reset, or counter reset")
            if drained["coring_connections_live"] or drained["coring_buffers_free"] != expected_buffers:
                errors.append("daemon did not drain or return all provided buffers")
            for name, streams in [("warmup", warmup.counts if p["warmup_seconds"] else {}),
                                  ("measurement", measure.counts)]:
                for stream, counts in streams.items():
                    if (counts["missed"] or counts["failed"]
                            or counts["completed"] != counts["offered"]
                            or (stream == "resumed" and counts["reused"] != counts["completed"])):
                        errors.append(f"invalid {name} {stream} stream")
            limit = p.get("stall_limit_ns")
            if limit is not None and (maximum is None or max(maximum, cumulative) > limit):
                errors.append("worker-loop stall limit exceeded or unavailable")
            if p.get("qualification", False):
                errors.append("qualification requires off-host traffic, KeyUpdate, replenishment "
                              "within offered rates and verified in-daemon provider identity")
            report = {
                "streams": measure.counts, "workers": workers, "phase_errors": errors,
                "window_p999_upper_bound_ns_max": maximum,
                "cumulative_in_load_p999_upper_bound_ns_max": cumulative,
                "stall_limit_ns": limit, "pressure_and_reset_deltas": pressure,
                "counter_resets": resets, "expected_free_buffers": expected_buffers,
                "drained_live": drained["coring_connections_live"],
                "drained_free_buffers": drained["coring_buffers_free"],
                "measure_seconds": measure.seconds,
                "offered_window_monotonic_ns": [int(t * 1e9) for t in (measure.start, measure.end)],
                "histogram_scrape_monotonic_ns": [first_ns, last_ns],
                "generator_ssl": ssl.OPENSSL_VERSION,
                "diagnostic_preload": bool(preload),
            }
            save(out / "result.json", report)
            print(f"window={maximum} ns cumulative={cumulative} ns; "
                  f"{'FAIL: ' + '; '.join(errors) if errors else 'PASS'}")
            return int(bool(errors))
        finally:
            try:
                traffic.drain()
            finally:
                if daemon.poll() is None:
                    daemon.terminate()
                    try:
                        daemon.wait(timeout=p["drain_timeout_seconds"])
                    except subprocess.TimeoutExpired:
                        daemon.kill()
                        daemon.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profile", help="TOML profile, captured smoke JSON, or smoke")
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    out = args.out.resolve()
    out.mkdir(mode=0o700, parents=True, exist_ok=True)
    if any(out.iterdir()):
        parser.error("output directory must be empty")
    os.umask(0o077)
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    if args.profile == "smoke":
        profile = smoke(out, diagnostic=bool(os.getenv("M5_DIAGNOSTIC_PRELOAD")))
    else:
        path = Path(args.profile)
        profile = (json.loads(path.read_text()) if path.suffix == ".json"
                   else tomllib.loads(path.read_text()))
        if os.getenv("M5_DIAGNOSTIC_PRELOAD"):
            if profile.get("loopback_smoke"):
                profile["launch_slack_seconds"] = 0.15
                profile["rates"] = {"full": 3, "resumed": 3, "keepalive": 12}
            profile.update(profile.get("diagnostic_overrides", {}))
    validate(profile)
    save(out / "profile.json", profile)
    with tempfile.TemporaryDirectory(prefix="m5-") as root:
        return trial(profile, out, Path(root) / "ctl.sock")


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError, KeyError, RuntimeError, subprocess.SubprocessError) as error:
        print(f"m5 mixed run: {error}", file=sys.stderr)
        if isinstance(error, subprocess.CalledProcessError) and error.stdout:
            print(error.stdout, file=sys.stderr)
        sys.exit(1)
