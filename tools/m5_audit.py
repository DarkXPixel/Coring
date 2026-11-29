"""Collect M5 diagnostic evidence and enforce the available audit gates."""
import argparse
from bisect import bisect_right
from collections import Counter, defaultdict
import hashlib
import itertools
import json
import os
import re
import signal
from pathlib import Path
import subprocess
import sys
import xml.etree.ElementTree as ET

from m5_mixed_run import run, save


ARENA_FIELDS = (
    "capacity_bytes", "live_charged_bytes", "live_blocks", "peak_charged_bytes",
    "peak_slot_bytes", "free_bytes_at_peak", "largest_free_at_peak", "free_blocks_at_peak",
    "free_bytes", "largest_free", "free_blocks", "structural_scan_node_bound", "slot_limit_bytes",
)
FAULT_TESTS = (
    "OpenSslWorkerArena.DeferredForeignFreeKeepsRetiredArenaReusable",
    "OpenSslWorkerArena.GrowingReallocExhaustionPreservesDataAndCharge",
    "Reload.TlsEnableCommitsOnlyAfterWorkerPreparation",
    "Reload.TlsPolicyChangeDuringTicketRotation",
    "TlsTickets.CrossWorkerRotationRenewsAndExpiresOnDelayedWorker",
    "TlsTickets.InvalidTicketsAndDisallowedIdentitiesFallBack",
    "WorkerTlsRingTest.HandshakeTimeoutRetainsSlotThroughLateReceive",
    "WorkerTlsRingTest.FragmentedHandshakeShortSendAndDrain",
    "WorkerTlsRingTest.SqFullAfterFragmentShedsWithoutCountingRecv",
    "WorkerTlsRingTest.FatalAlertDrainsBeforeReap",
    "WorkerTlsRetireTest.DisableRetainsPoolAndCertificateThroughFinalCqe",
    "WorkerTlsRetireTest.ReenableReusesPoolWhileOlderSessionDrains",
)
UNCOVERED = (
    "C/C++ and aligned allocation outside OpenSSL hooks, libc-internal allocation, "
    "provider-private allocator APIs and memory syscalls",
    "non-interposed lock paths, once slow-path attribution, and futex/off-CPU correlation",
    "worker-loop TLS and allocator call/byte totals, transport queue peaks and write retry under pressure",
    "KeyUpdate, error and retry phase coverage with allocation and synchronization probes",
    "live charged worker/slot/control exhaustion and repeated retirement/reuse on the target",
    "approved provider build, certificate catalogue, arena headroom, work limits and retirement policy",
)


def event_loss(end, observed):
    if len(end) != 1:
        return {"complete": False, "expected": None, "observed": observed}
    attempted, cap, writes = end[0]
    return {"complete": attempted == observed and attempted <= cap and writes == 0,
            "expected": attempted, "observed": observed,
            "over_capacity": max(0, attempted - cap), "write_errors": writes,
            "missing_events": max(0, attempted - observed)}


def summarize(trace, lock_path):
    owners = {}
    live = defaultdict(dict)
    slots = defaultdict(dict)
    arenas, hooks, scans, providers, retired = [], [], [], [], []
    reclaims = {}
    installed = 0
    arena_end, lock_end = [], []
    lock_count, arena_count = 0, 0
    controls, unknown, mismatches = set(), set(), []
    locks = defaultdict(Counter)
    provider_ends = []
    tracked, release_events, deferred_events = set(), {}, {}
    with trace.open() as log, lock_path.open("w") as raw_locks:
        for event, line in enumerate(log, 1):
            words = line.split()
            if not words:
                continue
            kind, *fields = words
            if kind == "M5_OWNER":
                worker, tid, arena = fields
                owners[arena] = {"worker": int(worker), "tid": int(tid)}
            elif kind == "M5_SLOT":
                arena_count += 1
                op, arena, slot = fields
                if op == "claim":
                    slots[arena][slot] = event
                else:
                    slots[arena].pop(slot, None)
            elif kind == "M5_BLOCK":
                arena_count += 1
                op, arena, address, slot, charged, requested, file, source_line = fields
                blocks = live[arena]
                if op == "release":
                    block = blocks.pop(address, None)
                    if block is None:
                        mismatches.append(f"unknown release at trace line {event}")
                    else:
                        key = (arena, address, block["born_event"])
                        if key in tracked:
                            release_events[key] = event
                        else:
                            deferred_events.pop(key, None)
                    continue
                site = {"file": file, "line": int(source_line)}
                block = {"address": address, "slot": int(slot), "charge_bytes": int(charged),
                         "requested_bytes": int(requested), "last_event": event}
                if op == "resize":
                    if address not in blocks:
                        mismatches.append(f"unknown resize at trace line {event}")
                    else:
                        blocks[address].update(block, realloc_site=site)
                    continue
                if address in blocks:
                    mismatches.append(f"duplicate charge at trace line {event}")
                blocks[address] = dict(block, born_event=event, allocation_site=site,
                                       slot_claim_event=slots[arena].get(slot))
            elif kind == "M5_DEFER":
                arena_count += 1
                arena, address, tid, file, source_line = fields
                block = live[arena].get(address)
                if block is None:
                    # Growing realloc is published after the old block is released.
                    mismatches.append(f"unknown deferred free at trace line {event}")
                else:
                    key = (arena, address, block["born_event"])
                    deferred_events[key] = {"event": event, "tid": int(tid),
                                            "file": file, "line": int(source_line)}
            elif kind == "M5_ARENA":
                stage, arena, *values = fields
                row = dict(zip(ARENA_FIELDS, map(int, values), strict=True))
                arenas.append(dict(row, stage=stage, arena=arena, event=event, **owners.get(arena, {})))
                if stage not in ("thread_stop", "generation_retired"):
                    continue
                retained = []
                for block in live[arena].values():
                    block = dict(block, slot_claim_still_active=bool(
                        block["slot_claim_event"] is not None
                        and slots[arena].get(str(block["slot"])) == block["slot_claim_event"]))
                    if block["allocation_site"]["file"] == "-" or block["allocation_site"]["line"] <= 0:
                        unknown.add((arena, block["born_event"]))
                    retained.append(block)
                    tracked.add((arena, block["address"], block["born_event"]))
                retired.append({"stage": stage, "arena": arena, **owners[arena],
                                "event": event, "blocks": retained})
                if (len(retained) != row["live_blocks"]
                        or sum(b["charge_bytes"] for b in retained) != row["live_charged_bytes"]):
                    mismatches.append(f"retained inventory disagrees with arena at trace line {event}")
            elif kind == "M5_SCAN":
                stage, arena, *values = fields
                alloc_calls, alloc_nodes, alloc_max, alloc_ns, check_calls, check_nodes, check_max, check_ns = (
                    map(int, values))
                scans.append({"stage": stage, "arena": arena, **owners.get(arena, {}),
                              "allocate": dict(calls=alloc_calls, visited_nodes=alloc_nodes,
                                               max_nodes=alloc_max, max_ns=alloc_ns),
                              "contiguous_check": dict(calls=check_calls, visited_nodes=check_nodes,
                                                       max_nodes=check_max, max_ns=check_ns)})
            elif kind == "M5_HOOK":
                stage, tid, arena, *values = fields
                hooks.append(dict(zip(("malloc", "realloc", "free", "failed", "deferred"),
                                      map(int, values), strict=True),
                                  stage=stage, tid=int(tid), arena=arena))
            elif kind == "M5_RECLAIM":
                worker, ok, *_ = fields
                reclaims[int(worker)] = bool(int(ok))
            elif kind == "M5_HOOKS_INSTALLED":
                installed += 1
            elif kind == "M5_PROVIDER":
                stage, name, version = fields
                providers.append(dict(stage=stage, name=name, version=version))
            elif kind == "M5_PROVIDER_END":
                provider_ends.append(fields)
            elif kind == "M5_ARENA_END":
                arena_end.append(list(map(int, fields)))
            elif kind == "M5_LOCK":
                lock_count += 1
                raw_locks.write(line)
                source, tid, op, address, *stack = fields
                if source == "control":
                    controls.add(op)
                else:
                    locks[address][(tid, op, tuple(stack))] += 1
            elif kind == "M5_LOCK_END":
                lock_end.append(list(map(int, fields)))

    still_live = {(arena, row["born_event"]) for arena, blocks in live.items()
                  for row in blocks.values()}
    for row in retired:
        for block in row["blocks"]:
            key = (row["arena"], block["address"], block["born_event"])
            block["deferred_free"] = deferred_events.get(key)
            block["release_event"] = release_events.get(key)
            block["still_live_at_last_event"] = (key[0], key[2]) in still_live

    worker_tids = {str(owner["tid"]) for owner in owners.values()}
    shared = {}
    worker_locks = Counter()
    for address, calls in locks.items():
        workers = {tid for tid, op, _ in calls if tid in worker_tids and op != "once"}
        for (tid, op, _), count in calls.items():
            if tid in worker_tids:
                worker_locks[op] += count
        if len(workers) > 1:
            shared[address] = [dict(tid=int(tid), operation=op, stack=stack, count=count)
                               for (tid, op, stack), count in sorted(calls.items())]
    return {
        "owners": owners, "arena_snapshots": arenas, "scan_work": scans, "hooks": hooks,
        "retained": retired, "reclaimed": reclaims, "provider_samples": providers,
        "provider_enumeration_status": provider_ends, "hooks_installed_markers": installed,
        "positive_lock_controls": sorted(controls), "worker_libcrypto_lock_calls": worker_locks,
        "shared_lock_objects": shared, "inventory_mismatches": mismatches,
        "unattributed_retained_blocks": len(unknown),
        "arena_event_loss": event_loss(arena_end, arena_count),
        "lock_event_loss": event_loss(lock_end, lock_count),
    }


def fault_checks(build, out):
    junit = out / "faults.xml"
    command = ["ctest", "--test-dir", str(build), "-R", "^(" + "|".join(
        name.replace(".", r"\.") for name in FAULT_TESTS) + ")$",
        "--no-tests=error", "--output-on-failure", "--timeout", "10",
        "--output-junit", str(junit), "--verbose"]
    # Fault positive controls use the arena diagnostics from the same build.
    # Interpose only the live diagnostic daemon to keep CTest discovery untouched.
    with (out / "faults.log").open("w") as log:
        result = subprocess.run(command, stdout=log, stderr=log, timeout=20, check=False)
    cases = {case.attrib["name"]: (
        "skipped" if case.find("skipped") is not None else case.attrib["status"])
             for case in ET.parse(junit).iter("testcase")} if junit.exists() else {}
    trace = defaultdict(list)
    active = {}
    with (out / "faults.log").open() as log:
        for line in log:
            if match := re.search(r"Start (\d+): (\S+)", line):
                number, name = match.groups()
                active[number] = name
            elif match := re.match(r"(\d+): M5_HOOK thread_stop \S+ \S+ (.*)", line):
                number, values = match.groups()
                if number in active:
                    trace[active[number]].append(list(map(int, values.split())))
    exhaustion = trace["OpenSslWorkerArena.GrowingReallocExhaustionPreservesDataAndCharge"]
    realloc_failures = sum(row[3] for row in exhaustion if row[1])
    return {"command": command, "exit_status": result.returncode, "cases": cases,
            "growing_realloc_positive_control_hook_failures": realloc_failures,
            "complete": result.returncode == 0 and set(cases) == set(FAULT_TESTS)
            and all(status == "run" for status in cases.values()) and realloc_failures > 0}


def symbolicate(report, mapped, timeout):
    paths = {Path(path).name: path for path in mapped}
    frames = {frame for calls in report["shared_lock_objects"].values()
              for call in calls for frame in call["stack"]}
    locs = {}
    for module, group in itertools.groupby(sorted(frames), key=lambda s: s.split("+")[0]):
        group = list(group)
        if module not in paths:
            continue
        # PCs identify the return address. Resolve the call instruction itself.
        offsets = [int(frame.rsplit("+", 1)[1], 16) - 1 for frame in group]
        binary = paths[module]
        lines = run(["addr2line", "-f", "-C", "-e", binary], timeout,
                    input="\n".join(map(hex, offsets)) + "\n").splitlines()
        source = [lines[i:i+2] for i in range(0, len(lines), 2)]
        exports = []
        if any(site.startswith("??:") for _, site in source):
            for row in run(["readelf", "--dyn-syms", "--wide", binary], timeout).splitlines():
                fields = row.split()
                if (len(fields) >= 8 and fields[3] in {"FUNC", "IFUNC"}
                        and fields[6] != "UND" and int(fields[2]) > 0):
                    start = int(fields[1], 16)
                    exports.append((start, start + int(fields[2]), fields[7].split("@")[0]))
            exports.sort()
        for frame, offset, (name, site) in zip(group, offsets, source, strict=True):
            if site.startswith("??:"):
                # addr2line can return the nearest exported symbol on stripped
                # builds. Require the PC to fall within the ELF symbol itself.
                i = bisect_right(exports, offset, key=lambda row: row[0]) - 1
                name = exports[i][2] if i >= 0 and offset < exports[i][1] else "??"
            locs[frame] = [name, site]
    return locs


def run_live(cmd, env, log, timeout):
    with subprocess.Popen(cmd, env=env, stdout=log, stderr=log, start_new_session=True) as child:
        try:
            return child.wait(timeout=timeout)
        finally:
            if child.poll() is None:
                os.killpg(child.pid, signal.SIGTERM)
                try:
                    child.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    os.killpg(child.pid, signal.SIGKILL)
                    child.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profile", help="mixed TOML, captured smoke JSON, or smoke")
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    out = args.out.resolve()
    os.umask(0o077)
    out.mkdir(mode=0o700, parents=True, exist_ok=True)
    if any(out.iterdir()):
        parser.error("output directory must be empty")
    build = Path(os.environ["M5_AUDIT_BUILD"]).resolve()
    cache = (build / "CMakeCache.txt").read_text()
    if "CORING5_M5_ARENA_AUDIT:BOOL=ON" not in cache.splitlines():
        parser.error("M5_AUDIT_BUILD must point to a diagnostic build")
    preload = out / "lock-probe.so"
    tools = Path(__file__).resolve().parent
    source = tools / "m5_lock_probe.c"
    compiler = os.environ.get("CC", "cc")
    compile_probe = [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                     "-fno-optimize-sibling-calls", "-fPIC", "-shared", "-o",
                     str(preload), str(source), "-ldl", "-pthread"]
    (out / "probe-build.log").write_text(run(compile_probe, 15))
    env = dict(os.environ, M5_BIN=str(build / "src/coring5"),
               M5_DIAGNOSTIC_PRELOAD=str(preload))
    live = out / "live"
    cmd = [sys.executable, "-B", str(tools / "m5_mixed_run.py"), args.profile, str(live)]
    timeout = float(os.environ.get("M5_AUDIT_LIVE_TIMEOUT_SECONDS", "45"))
    if not 0 < timeout < float("inf"):
        parser.error("invalid diagnostic live timeout")
    with (out / "live.log").open("w") as log:
        status = run_live(cmd, env, log, timeout)
    report = summarize(live / "daemon.log", out / "locks.log")
    mapped = json.loads((live / "mapped-artifacts.json").read_text())
    symbols = report["shared_lock_symbols"] = symbolicate(report, mapped, 10)
    data_path_workers = {}
    worker_tids = {worker["tid"] for worker in report["owners"].values()}
    for address, calls in report["shared_lock_objects"].items():
        tids = sorted({call["tid"] for call in calls
                       if call["tid"] in worker_tids and call["operation"] != "once"
                       and any("OpenSslBackend::" in symbols.get(pc, ("",))[0]
                               for pc in call["stack"])})
        if len(tids) > 1:
            data_path_workers[address] = tids
    report["shared_backend_lock_objects"] = data_path_workers
    report["fault_tests"] = fault_checks(build, out)
    report["live_exit_status"] = status
    report["uncovered_required_paths"] = UNCOVERED
    report["probe_compile_command"] = compile_probe
    report["probe_sha256"] = hashlib.sha256(preload.read_bytes()).hexdigest()
    report["probe_source_sha256"] = hashlib.sha256(source.read_bytes()).hexdigest()
    report["compiler_version"] = run([compiler, "--version"], 5).splitlines()[0]
    report["live_command"] = cmd
    reasons = ["required coverage remains incomplete"]
    profile = json.loads((live / "profile.json").read_text())
    expected_workers = profile["workers"]
    worker_hooks = [row for row in report["hooks"] if row["stage"] == "thread_stop"]
    if (len(report["owners"]) != expected_workers or status
            or len(worker_hooks) != expected_workers or not all(row["malloc"] for row in worker_hooks)
            or report["hooks_installed_markers"] != 1):
        reasons.append("live allocator/traffic control incomplete")
    if any(row["failed"] for row in report["hooks"]):
        reasons.append("normal-load hook failures")
    if report["positive_lock_controls"] != ["mutex", "once", "read", "write"]:
        reasons.append("lock positive control missing")
    if not report["lock_event_loss"]["complete"] or not report["arena_event_loss"]["complete"]:
        reasons.append("diagnostic events lost or end markers missing")
    if report["inventory_mismatches"] or report["unattributed_retained_blocks"]:
        reasons.append("unattributed or inconsistent retained allocations")
    if (len(report["reclaimed"]) != expected_workers or not all(report["reclaimed"].values())):
        reasons.append("worker arenas did not reclaim after final generation retirement")
    if not report["fault_tests"]["complete"]:
        reasons.append("fault or lifecycle fixture failed or skipped")
    provider_status = report["provider_enumeration_status"]
    provider_samples = report["provider_samples"]
    if (["prepared", "1"] not in provider_status or provider_status.count(["stats", "1"]) < 3
            or any(status != "1" for _, status in provider_status) or not provider_samples):
        reasons.append("provider enumeration incomplete")
    observed_providers = {row["name"]: row["version"] for row in provider_samples}
    if ("expected_providers" in profile and observed_providers != profile["expected_providers"]
            or profile.get("loopback_smoke") and set(observed_providers) != {"default"}):
        reasons.append("unexpected in-daemon provider identity")
    if report["shared_lock_objects"]:
        reasons.append("shared libcrypto locks observed across worker threads")
    report["failed_criteria"] = reasons
    save(out / "audit.json", report)
    print(f"FAIL: {'; '.join(reasons)}")
    return 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError, KeyError, RuntimeError, subprocess.SubprocessError) as error:
        print(f"m5 audit: {error}", file=sys.stderr)
        if isinstance(error, subprocess.CalledProcessError) and error.stdout:
            print(error.stdout, file=sys.stderr)
        sys.exit(1)
