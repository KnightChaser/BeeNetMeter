#!/usr/bin/env python3
"""Acceptance integration test suite for BeeNetMeter v0.1.0 (T02-T16).

Uses only the Python 3 standard library. Run with root or
``CAP_BPF`` + ``CAP_PERFMON``:

    sudo python3 tests/integration.py --binary ./build/src/beenetmeter
"""

import argparse
import json
import os
import select
import shutil
import signal
import subprocess
import sys
import time
from typing import Dict, List, Optional, Tuple

MIB = 1024 * 1024
WORKLOAD = os.path.join(os.path.dirname(os.path.abspath(__file__)), "tcp_workload.py")


class MonitorSession:
    """Manages one ``beenetmeter`` subprocess running in NDJSON mode.

    Attributes:
        binary: Absolute path to the ``beenetmeter`` executable.
        args: Full command-line invocation passed to ``subprocess.Popen``.
        proc: Running or completed subprocess handle.
        stderr_lines: Collected stderr lines for diagnostics.
    """

    def __init__(
        self,
        binary: str,
        extra_args: Optional[List[str]] = None,
        env_overrides: Optional[Dict[str, str]] = None,
    ) -> None:
        """Start a new ``beenetmeter`` monitoring session.

        Args:
            binary: Path to the ``beenetmeter`` executable.
            extra_args: Optional extra CLI flags appended after defaults.
            env_overrides: Optional environment variable overrides.
        """
        self.binary = binary
        self.args = [binary, "--interval", "200", "--top", "0", "--json"]
        if extra_args:
            self.args.extend(extra_args)
        env = os.environ.copy()
        if env_overrides:
            env.update(env_overrides)
        self.proc = subprocess.Popen(
            self.args,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
            env=env,
        )
        self.stderr_lines: List[str] = []

    def wait_ready(self, timeout: float = 10.0) -> str:
        """Block until the monitor reports readiness on stderr.

        Args:
            timeout: Maximum wait duration in seconds.

        Returns:
            The readiness diagnostic line emitted by ``beenetmeter``.

        Raises:
            RuntimeError: If the monitor exits or times out before becoming ready.
        """
        assert self.proc.stderr is not None
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            remaining = max(0.05, deadline - time.monotonic())
            rlist, _, _ = select.select([self.proc.stderr], [], [], remaining)
            if not rlist:
                if self.proc.poll() is not None:
                    break
                continue
            line = self.proc.stderr.readline()
            if not line:
                break
            self.stderr_lines.append(line.rstrip("\n"))
            if "beenetmeter: ready" in line:
                return line.rstrip("\n")
        stderr_dump = "\n".join(self.stderr_lines)
        self.abort()
        raise RuntimeError(f"monitor failed to become ready (rc={self.proc.poll()}):\n{stderr_dump}")

    def stop_and_collect(
        self,
        sig: int = signal.SIGTERM,
        timeout: float = 10.0,
    ) -> Tuple[int, List[dict], str]:
        """Signal the monitor to exit and parse emitted NDJSON snapshots.

        Args:
            sig: Termination signal to send if still running.
            timeout: Maximum wait duration for graceful shutdown.

        Returns:
            Tuple of ``(exit_code, snapshots, stderr_text)``.
        """
        if self.proc.poll() is None:
            self.proc.send_signal(sig)
        stdout_text, stderr_text = self.proc.communicate(timeout=timeout)
        exit_code = self.proc.returncode
        self.stderr_lines.extend([line for line in stderr_text.splitlines() if line])
        snapshots = [json.loads(line) for line in stdout_text.splitlines() if line.strip()]
        return exit_code, snapshots, "\n".join(self.stderr_lines)

    def wait_and_collect(self, timeout: float = 15.0) -> Tuple[int, List[dict], str]:
        """Wait for self-termination (e.g. ``--duration``) and parse snapshots.

        Args:
            timeout: Maximum wait duration in seconds.

        Returns:
            Tuple of ``(exit_code, snapshots, stderr_text)``.
        """
        stdout_text, stderr_text = self.proc.communicate(timeout=timeout)
        exit_code = self.proc.returncode
        self.stderr_lines.extend([line for line in stderr_text.splitlines() if line])
        snapshots = [json.loads(line) for line in stdout_text.splitlines() if line.strip()]
        return exit_code, snapshots, "\n".join(self.stderr_lines)

    def abort(self) -> None:
        """Forcefully kill the subprocess if it is still running."""
        if self.proc.poll() is None:
            self.proc.kill()
            try:
                self.proc.communicate(timeout=3)
            except Exception:
                pass


def prog_map(snap: dict) -> Dict[str, dict]:
    """Index a snapshot's ``programs`` list by ``comm`` name.

    Args:
        snap: Parsed NDJSON snapshot object.

    Returns:
        Dictionary mapping each ``comm`` string to its program row dictionary.
    """
    return {entry["comm"]: entry for entry in snap["programs"]}


def start_workload(args: List[str], stdin_pipe: bool = False) -> subprocess.Popen:
    """Launch ``tcp_workload.py`` as a subprocess.

    Args:
        args: Workload subcommand and flags.
        stdin_pipe: Whether to connect stdin to a pipe for barrier synchronization.

    Returns:
        Started ``subprocess.Popen`` handle.
    """
    return subprocess.Popen(
        [sys.executable, WORKLOAD] + args,
        stdin=subprocess.PIPE if stdin_pipe else subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )


def read_json_line(proc: subprocess.Popen, timeout: float = 20.0) -> dict:
    """Read and decode a single JSON line from a workload's stdout.

    Args:
        proc: Running workload subprocess.
        timeout: Maximum wait duration in seconds.

    Returns:
        Decoded JSON dictionary.

    Raises:
        RuntimeError: On timeout or premature process exit.
    """
    assert proc.stdout is not None
    rlist, _, _ = select.select([proc.stdout], [], [], timeout)
    if not rlist:
        proc.kill()
        raise RuntimeError("timed out waiting for workload JSON output")
    line = proc.stdout.readline()
    if not line:
        stderr = proc.stderr.read() if proc.stderr else ""
        raise RuntimeError(f"workload exited unexpectedly: {stderr}")
    return json.loads(line)


def finish_workload(proc: subprocess.Popen, timeout: float = 30.0) -> dict:
    """Wait for a workload subprocess to finish and return its final JSON result.

    Args:
        proc: Running workload subprocess.
        timeout: Maximum wait duration in seconds.

    Returns:
        Last decoded JSON object printed to stdout.

    Raises:
        RuntimeError: If the workload exits with a nonzero status.
    """
    out, err = proc.communicate(timeout=timeout)
    if proc.returncode != 0:
        raise RuntimeError(f"workload failed (rc={proc.returncode}): stdout={out} stderr={err}")
    lines = [line for line in out.splitlines() if line.strip()]
    return json.loads(lines[-1])


def check_no_leaked_bpf(timeout: float = 2.0) -> None:
    """Verify no project-owned BPF links, programs, maps, or bpffs pins remain.

    Allows a brief window for the kernel's asynchronous RCU deferred-free of
    unreferenced BPF objects after the last FD closes.

    Args:
        timeout: Maximum polling window in seconds for RCU teardown.

    Raises:
        AssertionError: If a pinned entry exists or any BPF object persists.
    """
    markers = ("on_tcp_sendmsg", "on_tcp_recvmsg", "traffic_map", "diag_map")
    bpffs_markers = markers + ("beenetmeter",)

    if os.path.isdir("/sys/fs/bpf"):
        try:
            for entry in os.listdir("/sys/fs/bpf"):
                for marker in bpffs_markers:
                    if marker in entry:
                        raise AssertionError(f"leaked pinned BPF object in /sys/fs/bpf: {entry}")
        except PermissionError:
            pass

    if not shutil.which("bpftool"):
        return

    deadline = time.monotonic() + timeout
    last_hit = ""
    while True:
        found = ""
        for subcommand in (["link", "show"], ["prog", "show"], ["map", "show"]):
            res = subprocess.run(["bpftool", *subcommand], capture_output=True, text=True, timeout=5)
            if res.returncode != 0:
                continue
            for line in res.stdout.splitlines():
                if any(marker in line for marker in markers):
                    found = f"`bpftool {' '.join(subcommand)}`: {line}"
                    break
            if found:
                break

        if not found:
            return

        last_hit = found
        if time.monotonic() >= deadline:
            raise AssertionError(f"leaked BPF object persisted after {timeout:.1f}s in {last_hit}")
        time.sleep(0.05)


def run_pair_transfer(
    host: str,
    srv_comm: str,
    cli_comm: str,
    cli_send: int,
    cli_recv: int,
) -> Tuple[dict, dict]:
    """Run one matched server/client loopback TCP byte transfer.

    Args:
        host: Loopback address (``127.0.0.1`` or ``::1``).
        srv_comm: Server process ``comm`` name.
        cli_comm: Client process ``comm`` name.
        cli_send: Bytes sent from client to server.
        cli_recv: Bytes sent from server to client.

    Returns:
        Tuple of ``(server_result, client_result)`` JSON dictionaries.
    """
    srv = start_workload(
        [
            "server",
            "--comm", srv_comm,
            "--host", host,
            "--accept-count", "1",
            "--recv-bytes", str(cli_send),
            "--send-bytes", str(cli_recv),
        ]
    )
    ready = read_json_line(srv)
    port = ready["port"]
    cli = start_workload(
        [
            "client",
            "--comm", cli_comm,
            "--host", host,
            "--port", str(port),
            "--send-bytes", str(cli_send),
            "--recv-bytes", str(cli_recv),
        ]
    )
    cli_res = finish_workload(cli)
    srv_res = finish_workload(srv)
    return srv_res, cli_res


def assert_exact_pair(
    snap: dict,
    srv_comm: str,
    cli_comm: str,
    cli_send: int,
    cli_recv: int,
) -> None:
    """Assert exact TX/RX byte counts for both client and server names.

    Args:
        snap: Parsed NDJSON snapshot object.
        srv_comm: Expected server ``comm`` name.
        cli_comm: Expected client ``comm`` name.
        cli_send: Expected client TX / server RX bytes.
        cli_recv: Expected client RX / server TX bytes.

    Raises:
        AssertionError: If either name is missing or any counter differs.
    """
    programs = prog_map(snap)
    assert srv_comm in programs, f"missing server comm {srv_comm} in {list(programs.keys())}"
    assert cli_comm in programs, f"missing client comm {cli_comm} in {list(programs.keys())}"
    assert programs[cli_comm]["tx_bytes"] == cli_send, (
        f"{cli_comm} tx={programs[cli_comm]['tx_bytes']} != {cli_send}"
    )
    assert programs[cli_comm]["rx_bytes"] == cli_recv, (
        f"{cli_comm} rx={programs[cli_comm]['rx_bytes']} != {cli_recv}"
    )
    assert programs[srv_comm]["rx_bytes"] == cli_send, (
        f"{srv_comm} rx={programs[srv_comm]['rx_bytes']} != {cli_send}"
    )
    assert programs[srv_comm]["tx_bytes"] == cli_recv, (
        f"{srv_comm} tx={programs[srv_comm]['tx_bytes']} != {cli_recv}"
    )


def test_t02_attach_and_readiness(binary: str) -> str:
    """T02: Verify both hooks attach, readiness is logged, and snapshot 0 has null interval."""
    mon = MonitorSession(binary)
    ready = mon.wait_ready()
    time.sleep(0.25)
    rc, snapshots, stderr = mon.stop_and_collect(signal.SIGINT)
    assert rc == 0, f"expected exit 0, got {rc}: {stderr}"
    assert snapshots, "expected at least one JSON snapshot"
    assert snapshots[0]["interval_ms"] is None, f"first snapshot interval_ms should be null: {snapshots[0]}"
    assert snapshots[-1]["accounting_failures"] == 0
    return f"ready='{ready}', snapshots={len(snapshots)}"


def test_t03_ipv4(binary: str) -> str:
    """T03: Verify exact IPv4 loopback TX/RX accounting."""
    mon = MonitorSession(binary)
    mon.wait_ready()
    try:
        server_comm, client_comm = "bnmsv4_03", "bnmcl4_03"
        run_pair_transfer("127.0.0.1", server_comm, client_comm, 8 * MIB, 2 * MIB)
        time.sleep(0.2)
    finally:
        rc, snapshots, stderr = mon.stop_and_collect()
    assert rc == 0, f"rc={rc}, stderr={stderr}"
    assert_exact_pair(snapshots[-1], server_comm, client_comm, 8 * MIB, 2 * MIB)
    return f"exact IPv4 {client_comm} TX=8MiB RX=2MiB, {server_comm} RX=8MiB TX=2MiB"


def test_t04_ipv6(binary: str) -> str:
    """T04: Verify exact IPv6 (``::1``) loopback TX/RX accounting."""
    mon = MonitorSession(binary)
    mon.wait_ready()
    try:
        server_comm, client_comm = "bnmsv6_04", "bnmcl6_04"
        run_pair_transfer("::1", server_comm, client_comm, 8 * MIB, 2 * MIB)
        time.sleep(0.2)
    finally:
        rc, snapshots, stderr = mon.stop_and_collect()
    assert rc == 0, f"rc={rc}, stderr={stderr}"
    assert_exact_pair(snapshots[-1], server_comm, client_comm, 8 * MIB, 2 * MIB)
    return f"exact IPv6 {client_comm} TX=8MiB RX=2MiB, {server_comm} RX=8MiB TX=2MiB"


def test_t05_name_isolation(binary: str) -> str:
    """T05: Verify distinct process names maintain independent counters."""
    mon = MonitorSession(binary)
    mon.wait_ready()
    try:
        run_pair_transfer("127.0.0.1", "bnms_a05", "bnmc_a05", 3 * MIB, 1 * MIB)
        run_pair_transfer("127.0.0.1", "bnms_b05", "bnmc_b05", 5 * MIB, 2 * MIB)
        time.sleep(0.2)
    finally:
        rc, snapshots, stderr = mon.stop_and_collect()
    assert rc == 0, f"rc={rc}, stderr={stderr}"
    assert_exact_pair(snapshots[-1], "bnms_a05", "bnmc_a05", 3 * MIB, 1 * MIB)
    assert_exact_pair(snapshots[-1], "bnms_b05", "bnmc_b05", 5 * MIB, 2 * MIB)
    return "two distinct client/server pairs kept completely separate"


def test_t06_name_aggregation(binary: str) -> str:
    """T06: Verify multiple processes sharing one leader ``comm`` combine into one row."""
    mon = MonitorSession(binary)
    mon.wait_ready()
    try:
        srv = start_workload(["server", "--comm", "bnms_06", "--accept-count", "3", "--recv-bytes", str(2 * MIB)])
        port = read_json_line(srv)["port"]
        for _ in range(3):
            cli = start_workload(["client", "--comm", "bnmc_06", "--port", str(port), "--send-bytes", str(2 * MIB)])
            finish_workload(cli)
        finish_workload(srv)
        time.sleep(0.2)
    finally:
        rc, snapshots, stderr = mon.stop_and_collect()
    assert rc == 0, f"rc={rc}, stderr={stderr}"
    programs = prog_map(snapshots[-1])
    rows = [entry for entry in snapshots[-1]["programs"] if entry["comm"] == "bnmc_06"]
    assert len(rows) == 1, f"expected 1 row for bnmc_06, got {len(rows)}"
    assert programs["bnmc_06"]["tx_bytes"] == 6 * MIB
    assert programs["bnms_06"]["rx_bytes"] == 6 * MIB
    return "3 sequential processes aggregated to 1 row: TX=6MiB"


def test_t07_termination_and_restart(binary: str) -> str:
    """T07: Verify counters persist across process exit and subsequent same-name restart."""
    mon = MonitorSession(binary)
    mon.wait_ready()
    try:
        # Phase 1: bnm_ff07 sends 123 MiB and exits.
        run_pair_transfer("127.0.0.1", "bnm_sv07", "bnm_ff07", 123 * MIB, 0)
        # Phase 2: different name bnm_cu07 sends 5 MiB.
        run_pair_transfer("127.0.0.1", "bnm_sv07", "bnm_cu07", 5 * MIB, 0)
        # Phase 3: new bnm_ff07 process sends 3 MiB.
        run_pair_transfer("127.0.0.1", "bnm_sv07", "bnm_ff07", 3 * MIB, 0)
        time.sleep(0.2)
    finally:
        rc, snapshots, stderr = mon.stop_and_collect()
    assert rc == 0, f"rc={rc}, stderr={stderr}"
    programs = prog_map(snapshots[-1])
    assert programs["bnm_ff07"]["tx_bytes"] == 126 * MIB, f"bnm_ff07 tx={programs['bnm_ff07']['tx_bytes']}"
    assert programs["bnm_cu07"]["tx_bytes"] == 5 * MIB, f"bnm_cu07 tx={programs['bnm_cu07']['tx_bytes']}"
    assert programs["bnm_sv07"]["rx_bytes"] == 131 * MIB, f"bnm_sv07 rx={programs['bnm_sv07']['rx_bytes']}"
    return "bnm_ff07=126MiB (123+3), bnm_cu07=5MiB, bnm_sv07 RX=131MiB"


def test_t08_thread_aggregation(binary: str) -> str:
    """T08: Verify worker threads with distinct names attribute bytes to leader ``comm``."""
    mon = MonitorSession(binary)
    mon.wait_ready()
    try:
        nthreads = 4
        per_thread = 1 * MIB
        srv = start_workload(["server", "--comm", "bnms_08", "--accept-count", str(nthreads), "--recv-bytes", str(per_thread)])
        port = read_json_line(srv)["port"]
        cli = start_workload(
            [
                "threaded-client",
                "--comm", "bnmldr_08",
                "--worker-prefix", "bnmwk_",
                "--port", str(port),
                "--threads", str(nthreads),
                "--send-bytes", str(per_thread),
            ]
        )
        res = finish_workload(cli)
        finish_workload(srv)
        time.sleep(0.2)
    finally:
        rc, snapshots, stderr = mon.stop_and_collect()
    assert rc == 0, f"rc={rc}, stderr={stderr}"
    programs = prog_map(snapshots[-1])
    assert programs["bnmldr_08"]["tx_bytes"] == nthreads * per_thread
    for worker in res["workers"]:
        assert worker["thread_comm"] not in programs, f"worker comm {worker['thread_comm']} leaked into map"
    return f"{nthreads} worker threads attributed solely to leader bnmldr_08 ({nthreads}MiB)"


def test_t09_concurrent_insert_and_update(binary: str) -> str:
    """T09: Verify concurrent same-name first insertions and updates lose zero bytes."""
    mon = MonitorSession(binary)
    mon.wait_ready()
    try:
        nprocs = 8
        per_proc = 2 * MIB
        srv = start_workload(["server", "--comm", "bnms_09", "--accept-count", str(nprocs), "--recv-bytes", str(per_proc)])
        port = read_json_line(srv)["port"]
        clients = [
            start_workload(
                [
                    "client",
                    "--comm", "bnmc_09",
                    "--port", str(port),
                    "--send-bytes", str(per_proc),
                    "--wait-stdin",
                ],
                stdin_pipe=True,
            )
            for _ in range(nprocs)
        ]
        # Give all workers time to set comm and block on stdin, then release simultaneously.
        time.sleep(0.25)
        for client in clients:
            assert client.stdin is not None
            client.stdin.write("go\n")
            client.stdin.flush()
        for client in clients:
            finish_workload(client)
        finish_workload(srv)
        time.sleep(0.2)
    finally:
        rc, snapshots, stderr = mon.stop_and_collect()
    assert rc == 0, f"rc={rc}, stderr={stderr}"
    programs = prog_map(snapshots[-1])
    expected = nprocs * per_proc
    assert programs["bnmc_09"]["tx_bytes"] == expected, f"got {programs['bnmc_09']['tx_bytes']} != {expected}"
    assert programs["bnms_09"]["rx_bytes"] == expected
    assert snapshots[-1]["accounting_failures"] == 0
    return f"{nprocs} concurrent writers produced exact TX={expected} B with 0 failures"


def test_t10_live_rates_and_idle(binary: str) -> str:
    """T10: Verify null initial interval, positive active rate, and zero idle rate."""
    mon = MonitorSession(binary)
    mon.wait_ready()
    try:
        time.sleep(0.25)
        run_pair_transfer("127.0.0.1", "bnms_10", "bnmc_10", 4 * MIB, 0)
        time.sleep(0.75)
    finally:
        rc, snapshots, stderr = mon.stop_and_collect()
    assert rc == 0, f"rc={rc}, stderr={stderr}"
    assert len(snapshots) >= 3, f"expected >= 3 snapshots, got {len(snapshots)}"
    assert snapshots[0]["interval_ms"] is None, f"first snapshot interval_ms should be null: {snapshots[0]}"

    saw_positive_rate = False
    for snap in snapshots[1:]:
        programs = prog_map(snap)
        if "bnmc_10" in programs:
            rate = programs["bnmc_10"]["tx_bytes_per_sec"]
            assert rate is not None and rate >= 0, f"invalid rate: {rate}"
            if rate > 0:
                saw_positive_rate = True
    assert saw_positive_rate, "expected at least one snapshot with bnmc_10 tx_bytes_per_sec > 0"

    last_programs = prog_map(snapshots[-1])
    assert last_programs["bnmc_10"]["tx_bytes"] == 4 * MIB
    assert last_programs["bnmc_10"]["tx_bytes_per_sec"] == 0, (
        f"expected idle tx rate 0, got {last_programs['bnmc_10']['tx_bytes_per_sec']}"
    )
    assert last_programs["bnmc_10"]["rx_bytes_per_sec"] == 0, (
        f"expected idle rx rate 0, got {last_programs['bnmc_10']['rx_bytes_per_sec']}"
    )
    return f"snapshots={len(snapshots)}, initial interval_ms=null, saw positive rate, final idle rate=0"


def test_t11_cli_filter_top_and_totals(binary: str) -> str:
    """T11: Verify invalid CLI rejection, ``--name``/``--top`` filtering, and global totals."""
    bad = subprocess.run([binary, "--interval", "10"], capture_output=True, text=True, timeout=5)
    assert bad.returncode != 0, "expected nonzero exit for invalid interval"

    mon = MonitorSession(binary, extra_args=["--name", "bnmc_11a", "--top", "1"])
    mon.wait_ready()
    try:
        run_pair_transfer("127.0.0.1", "bnms_11a", "bnmc_11a", 2 * MIB, 0)
        run_pair_transfer("127.0.0.1", "bnms_11b", "bnmc_11b", 4 * MIB, 0)
        time.sleep(0.2)
    finally:
        rc, snapshots, stderr = mon.stop_and_collect()
    assert rc == 0, f"rc={rc}, stderr={stderr}"
    last = snapshots[-1]
    assert len(last["programs"]) == 1
    assert last["programs"][0]["comm"] == "bnmc_11a"
    assert last["programs"][0]["tx_bytes"] == 2 * MIB
    assert last["total_tx_bytes"] >= 6 * MIB
    assert last["observed_names"] >= 4
    return f"filtered programs=[bnmc_11a], global total_tx_bytes={last['total_tx_bytes']} >= 6MiB"


def test_t12_shutdown_signals_and_duration(binary: str) -> str:
    """T12: Verify clean exit and BPF cleanup on ``SIGINT``, ``SIGTERM``, and ``--duration``."""
    sigint_session = MonitorSession(binary)
    sigint_session.wait_ready()
    sigint_rc, _, sigint_err = sigint_session.stop_and_collect(signal.SIGINT)
    assert sigint_rc == 0, f"SIGINT rc={sigint_rc}: {sigint_err}"
    check_no_leaked_bpf()

    sigterm_session = MonitorSession(binary)
    sigterm_session.wait_ready()
    sigterm_rc, _, sigterm_err = sigterm_session.stop_and_collect(signal.SIGTERM)
    assert sigterm_rc == 0, f"SIGTERM rc={sigterm_rc}: {sigterm_err}"
    check_no_leaked_bpf()

    duration_session = MonitorSession(binary, extra_args=["--duration", "1"])
    duration_session.wait_ready()
    started_at = time.monotonic()
    duration_rc, duration_snaps, duration_err = duration_session.wait_and_collect(timeout=5.0)
    elapsed_sec = time.monotonic() - started_at
    assert duration_rc == 0, f"duration rc={duration_rc}: {duration_err}"
    assert elapsed_sec < 4.0 and len(duration_snaps) >= 2
    check_no_leaked_bpf()
    return f"SIGINT, SIGTERM, and --duration 1 ({elapsed_sec:.2f}s) exited 0 with no leaked BPF objects"


def test_t13_error_handling_and_saturation(binary: str) -> str:
    """T13: Verify unprivileged attach failure, partial init cleanup, and map saturation."""
    unpriv_checked = False
    if os.geteuid() == 0 and shutil.which("setpriv"):
        unpriv = subprocess.run(
            [
                "setpriv",
                "--reuid=65534",
                "--regid=65534",
                "--clear-groups",
                "--inh-caps=-all",
                "--ambient-caps=-all",
                binary,
                "--json",
                "--duration", "1",
            ],
            capture_output=True,
            text=True,
            timeout=10,
        )
        assert unpriv.returncode != 0, "expected nonzero exit for unprivileged attach"
        assert (
            "Operation not permitted" in unpriv.stderr
            or "CAP_BPF" in unpriv.stderr
        ), f"missing privilege diagnostic: {unpriv.stderr}"
        unpriv_checked = True

    res = subprocess.run(
        [binary, "--json", "--duration", "1"],
        env={**os.environ, "BNM_TEST_FAIL_SECOND_ATTACH": "1"},
        capture_output=True,
        text=True,
        timeout=10,
    )
    assert res.returncode != 0, "expected nonzero exit on partial init failure"
    assert "failed to attach fexit/tcp_recvmsg" in res.stderr, f"missing diagnostic: {res.stderr}"
    check_no_leaked_bpf()

    mon = MonitorSession(binary, env_overrides={"BNM_TEST_MAX_ENTRIES": "4"})
    mon.wait_ready()
    try:
        # First populate an existing pair so it occupies slots before saturation.
        run_pair_transfer("127.0.0.1", "bnms13_keep", "bnmc13_keep", 4096, 0)
        # Generate distinct names until capacity (4) is guaranteed saturated.
        for i in range(6):
            run_pair_transfer("127.0.0.1", f"bnms13_f{i}", f"bnmc13_f{i}", 4096, 0)
        # Re-run the existing pair to verify existing entries continue accumulating.
        run_pair_transfer("127.0.0.1", "bnms13_keep", "bnmc13_keep", 8192, 0)
        time.sleep(0.25)
    finally:
        rc, snapshots, stderr = mon.stop_and_collect()

    assert rc != 0, f"expected degraded nonzero exit on map saturation, got {rc}"
    last = snapshots[-1]
    assert last["observed_names"] == 4, f"expected 4 entries at cap, got {last['observed_names']}"
    assert last["accounting_failures"] > 0, "expected accounting_failures > 0"
    assert last["dropped_bytes"] > 0, "expected dropped_bytes > 0"
    assert "WARNING: accounting loss detected" in stderr, f"expected warning in stderr: {stderr}"
    programs = prog_map(last)
    keep_note = "evicted_or_raced"
    if "bnmc13_keep" in programs:
        assert programs["bnmc13_keep"]["tx_bytes"] == 12288, (
            f"existing entry failed to accumulate after saturation: {programs['bnmc13_keep']['tx_bytes']}"
        )
        keep_note = "bnmc13_keep=12288"
    check_no_leaked_bpf()
    return (
        f"unpriv_checked={unpriv_checked}; partial init cleaned up; map cap=4 "
        f"failures={last['accounting_failures']}, dropped_bytes={last['dropped_bytes']}, "
        f"{keep_note}, exit={rc}"
    )


def test_t14_session_reset(binary: str) -> str:
    """T14: Verify a new monitoring session starts without prior session counters."""
    session1 = MonitorSession(binary)
    session1.wait_ready()
    run_pair_transfer("127.0.0.1", "bnms_14", "bnmc_14", 2 * MIB, 0)
    time.sleep(0.2)
    rc1, snaps1, _ = session1.stop_and_collect()
    assert rc1 == 0
    assert prog_map(snaps1[-1])["bnmc_14"]["tx_bytes"] == 2 * MIB

    session2 = MonitorSession(binary)
    session2.wait_ready()
    time.sleep(0.25)
    rc2, snaps2, _ = session2.stop_and_collect()
    assert rc2 == 0
    assert "bnmc_14" not in prog_map(snaps2[-1])
    assert "bnms_14" not in prog_map(snaps2[-1])
    return "session 2 started clean without bnmc_14 or bnms_14 counters"


def test_t15_nonpositive_and_partial_returns(binary: str) -> str:
    """T15: Verify zero/negative returns are ignored and partial positive returns match."""
    mon = MonitorSession(binary)
    mon.wait_ready()
    try:
        srv = start_workload(["edge-server", "--comm", "bnms_e15"])
        port = read_json_line(srv)["port"]
        cli = start_workload(["edge-client", "--comm", "bnmc_e15", "--port", str(port)])
        cli_res = finish_workload(cli)
        srv_res = finish_workload(srv)
        time.sleep(0.25)
    finally:
        rc, snapshots, stderr = mon.stop_and_collect()
    assert rc == 0, f"rc={rc}, stderr={stderr}"
    programs = prog_map(snapshots[-1])
    assert "bnmc_e15" in programs, f"missing bnmc_e15 in {list(programs.keys())}"
    assert "bnms_e15" in programs, f"missing bnms_e15 in {list(programs.keys())}"
    assert programs["bnmc_e15"]["tx_bytes"] == cli_res["tx_bytes"], (
        f"client tx mismatch: bpf={programs['bnmc_e15']['tx_bytes']} workload={cli_res['tx_bytes']}"
    )
    assert programs["bnmc_e15"]["rx_bytes"] == cli_res["rx_bytes"], (
        f"client rx mismatch: bpf={programs['bnmc_e15']['rx_bytes']} workload={cli_res['rx_bytes']}"
    )
    assert programs["bnms_e15"]["tx_bytes"] == srv_res["tx_bytes"], (
        f"server tx mismatch: bpf={programs['bnms_e15']['tx_bytes']} workload={srv_res['tx_bytes']}"
    )
    assert programs["bnms_e15"]["rx_bytes"] == srv_res["rx_bytes"], (
        f"server rx mismatch: bpf={programs['bnms_e15']['rx_bytes']} workload={srv_res['rx_bytes']}"
    )
    assert cli_res["zero_send_done"] and cli_res["eagain_recv_observed"]
    return (
        f"client tx={cli_res['tx_bytes']} rx={cli_res['rx_bytes']}, "
        f"server tx={srv_res['tx_bytes']} rx={srv_res['rx_bytes']}, "
        f"eagain_recv={cli_res['eagain_recv_observed']} "
        f"eagain_send={cli_res['eagain_send_observed']} "
        f"partial_send={cli_res['partial_send_observed']}"
    )


def test_t16_leader_rename(binary: str) -> str:
    """T16: Verify leader ``comm`` rename separates subsequent bytes under the new name."""
    mon = MonitorSession(binary)
    mon.wait_ready()
    try:
        srv = start_workload(["server", "--comm", "bnms_16", "--accept-count", "2", "--recv-bytes", str(2 * MIB)])
        port = read_json_line(srv)["port"]
        cli = start_workload(
            [
                "rename-client",
                "--comm-before", "bnm_old16",
                "--comm-after", "bnm_new16",
                "--port", str(port),
                "--send-before", str(2 * MIB),
                "--send-after", str(2 * MIB),
            ]
        )
        finish_workload(cli)
        finish_workload(srv)
        time.sleep(0.2)
    finally:
        rc, snapshots, stderr = mon.stop_and_collect()
    assert rc == 0, f"rc={rc}, stderr={stderr}"
    programs = prog_map(snapshots[-1])
    assert programs["bnm_old16"]["tx_bytes"] == 2 * MIB
    assert programs["bnm_new16"]["tx_bytes"] == 2 * MIB
    return "bnm_old16 TX=2MiB and bnm_new16 TX=2MiB separated after prctl rename"


def main() -> int:
    """Execute the full T02-T16 acceptance suite and report summary status.

    Returns:
        0 if all tests pass, 1 if any test fails, or 2 if ``--binary`` is missing.
    """
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True, help="Path to beenetmeter executable")
    args = parser.parse_args()
    binary = os.path.abspath(args.binary)

    if not os.path.isfile(binary):
        print(f"ERROR: binary not found: {binary}", file=sys.stderr)
        return 2

    tests = [
        ("T02", "Kernel attach & readiness", test_t02_attach_and_readiness),
        ("T03", "IPv4 accounting", test_t03_ipv4),
        ("T04", "IPv6 accounting", test_t04_ipv6),
        ("T05", "Name isolation", test_t05_name_isolation),
        ("T06", "Name aggregation", test_t06_name_aggregation),
        ("T07", "Termination and restart", test_t07_termination_and_restart),
        ("T08", "Thread aggregation", test_t08_thread_aggregation),
        ("T09", "Concurrent insertion/update", test_t09_concurrent_insert_and_update),
        ("T10", "Live statistics & idle rates", test_t10_live_rates_and_idle),
        ("T11", "CLI filter/top/totals", test_t11_cli_filter_top_and_totals),
        ("T12", "Shutdown signals & duration", test_t12_shutdown_signals_and_duration),
        ("T13", "Error handling & saturation", test_t13_error_handling_and_saturation),
        ("T14", "Session reset", test_t14_session_reset),
        ("T15", "Nonpositive & partial returns", test_t15_nonpositive_and_partial_returns),
        ("T16", "Leader name change", test_t16_leader_rename),
    ]

    passed = 0
    failed = 0
    for test_id, name, test_fn in tests:
        started_at = time.monotonic()
        try:
            detail = test_fn(binary)
            elapsed_sec = time.monotonic() - started_at
            print(f"[PASS] {test_id} {name} ({elapsed_sec:.2f}s): {detail}")
            passed += 1
        except Exception as exc:
            elapsed_sec = time.monotonic() - started_at
            print(f"[FAIL] {test_id} {name} ({elapsed_sec:.2f}s): {exc}")
            failed += 1

    print(f"\nSummary: {passed} passed, {failed} failed (total {len(tests)})")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
