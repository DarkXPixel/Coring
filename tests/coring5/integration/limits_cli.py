"""Run with the directory containing coringd and coringctl on a real-ring host."""
import errno
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time

binaries = Path(sys.argv[1]).resolve()


def command(path, name="limits"):
    return [binaries / "coringctl", "--socket", path, name]


def wait_until(predicate):
    end = time.monotonic() + 4
    while not predicate():
        assert time.monotonic() < end
        time.sleep(0.01)


def check_peer(path, mode):
    with socket.socket(socket.AF_UNIX) as server:
        server.bind(str(path))
        server.listen()
        server.settimeout(3)
        start = time.monotonic()
        with subprocess.Popen(command(path), stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE) as cli:
            with server.accept()[0] as peer:
                peer.settimeout(3)
                assert peer.recv(7, socket.MSG_WAITALL) == b"limits\n"
                prefix = b"limits_version=1 observation=sampled\n"
                if mode == "fragment":
                    for part in (prefix[:4], prefix[4:], b"limits_", b"end=1\n"):
                        peer.sendall(part)
                        time.sleep(0.01)
                elif mode == "truncated":
                    peer.sendall(prefix)
                elif mode == "oversize":
                    try:
                        peer.sendall(prefix + b"x" * (16 << 20))
                    except (BrokenPipeError, ConnectionResetError):
                        pass
                elif mode == "trickle":
                    peer.sendall(prefix)
                    while cli.poll() is None and time.monotonic() - start < 1.6:
                        try:
                            peer.sendall(b"x")
                        except (BrokenPipeError, ConnectionResetError):
                            break
                        time.sleep(0.07)
                else:
                    cli.wait(timeout=1.6)
            out, err = cli.communicate(timeout=2)
            elapsed = time.monotonic() - start
            if mode == "fragment":
                assert cli.returncode == 0 and out == prefix + b"limits_end=1\n"
            else:
                assert cli.returncode == 1 and not out and b"unavailable" in err, (out[:80], err)
                if mode in ("trickle", "stall"):
                    assert b"timeout" in err and 0.9 <= elapsed < 1.5, (err, elapsed)
            print(mode, round(elapsed, 3), cli.returncode, err.decode().strip())


def blocked_reload(config, control, text, held):
    config.unlink()
    os.mkfifo(config)
    with subprocess.Popen(command(control, "reload"), stdout=subprocess.PIPE) as reload:
        writer = None

        def connected():
            nonlocal writer
            try:
                writer = os.open(config, os.O_WRONLY | os.O_NONBLOCK)
                return True
            except OSError as error:
                if error.errno != errno.ENXIO:
                    raise
                return False

        wait_until(connected)
        try:
            start = time.monotonic()
            result = subprocess.run(command(control), capture_output=True, timeout=1.5)
            elapsed = time.monotonic() - start
            assert result.returncode == 1 and not result.stdout
            assert b"timeout" in result.stderr and 0.9 <= elapsed < 1.5, result
            assert reload.poll() is None
            held.sendall(b"ok")
            assert held.recv(2, socket.MSG_WAITALL) == b"ok"
            print("FIFO still blocked, service intact", elapsed, result.stderr.decode().strip())
        finally:
            os.write(writer, text.encode())
            os.close(writer)
        report = reload.communicate(timeout=5)[0]
        assert b"OK generation=2" in report and b"acked=true" in report, report
    assert b"published_generation=2 " in subprocess.check_output(command(control), timeout=2)


def live(root, allowed, pin=None):
    config = root / "config"
    control = root / "control"
    with socket.socket() as reserve:
        reserve.bind(("127.0.0.1", 0))
        port = reserve.getsockname()[1]
    text = "[runtime]\nmax_connections_per_worker=4\nbuffer_count=32\n"
    if pin is not None:
        text += f"cpus=[{pin}]\n"
    text += f"[[listener]]\nname='l'\naddress='127.0.0.1:{port}'\n"
    config.write_text(text)
    with subprocess.Popen([binaries / "coringd", "--config", config, "--control", control],
                          preexec_fn=lambda: os.sched_setaffinity(0, allowed)) as daemon:
        try:
            wait_until(control.exists)
            report = subprocess.check_output(command(control), text=True, timeout=2)
            line = next(row for row in report.splitlines() if row.startswith("worker="))
            expected = str(pin) if pin is not None else str(allowed[0])
            if pin is None and len(allowed) == 2:
                expected += ("-" if allowed[1] == allowed[0] + 1 else ",") + str(allowed[1])
            assert f"effective_cpus={expected} " in line, line
            policy = "inherited" if pin is None else f"pinned configured_cpu={pin}"
            assert f"cpu_policy={policy} " in line, line
            assert "buffers_capacity=32 " in line and "buffers_free=" not in line
            assert "buffers_selected_undispatched=unavailable" in line
            assert "buffers_kernel_available=unavailable" in line
            print(line)
            if len(allowed) == 1:
                with socket.create_connection(("127.0.0.1", port), timeout=2) as held:
                    blocked_reload(config, control, text, held)
        finally:
            daemon.terminate()
            assert daemon.wait(8) == 0


with tempfile.TemporaryDirectory(prefix="c5-limits-") as directory:
    root = Path(directory)
    for mode in ("fragment", "truncated", "oversize", "trickle", "stall"):
        check_peer(root / mode, mode)
    cpus = sorted(os.sched_getaffinity(0))[:2]
    assert len(cpus) == 2, "requires at least two allowed CPUs"
    for idx, (allowed, pin) in enumerate(((cpus[:1], None), (cpus, None), (cpus, cpus[1]))):
        case = root / str(idx)
        case.mkdir()
        live(case, allowed, pin)
