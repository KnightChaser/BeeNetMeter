#!/usr/bin/env python3
"""Controlled local TCP workload generator for BeeNetMeter integration tests.

Uses only the Python 3 standard library. Sets thread group leader (and optional
worker thread) kernel ``comm`` via ``libc.prctl(PR_SET_NAME)`` and reports exact
bytes actually transferred over local TCP sockets.
"""

import argparse
import ctypes
import json
import os
import socket
import sys
import threading
import time

PR_SET_NAME = 15
_libc = ctypes.CDLL("libc.so.6", use_errno=True)


def set_comm(name: str) -> str:
    """Set the calling thread's kernel ``comm`` name and verify via procfs.

    Args:
        name: ASCII process/thread name (at most 15 bytes).

    Returns:
        The actual ``comm`` value read back from ``/proc/self/comm``.

    Raises:
        ValueError: If ``name`` exceeds 15 bytes.
        OSError: If ``prctl(PR_SET_NAME)`` fails.
    """
    encoded = name.encode("ascii")
    if len(encoded) > 15:
        raise ValueError(f"comm '{name}' exceeds 15 bytes")
    comm_buf = ctypes.create_string_buffer(encoded + b"\x00", 16)
    rc = _libc.prctl(PR_SET_NAME, comm_buf, 0, 0, 0)
    if rc != 0:
        err = ctypes.get_errno()
        raise OSError(err, os.strerror(err))
    with open("/proc/self/comm", "r", encoding="ascii") as comm_file:
        return comm_file.read().strip()


def send_exact(sock: socket.socket, total: int, chunk_size: int = 65536) -> int:
    """Send exactly ``total`` bytes on ``sock``.

    Args:
        sock: Connected TCP socket.
        total: Number of bytes to send.
        chunk_size: Maximum payload size per ``send()`` call.

    Returns:
        Total bytes sent (equal to ``total``).

    Raises:
        RuntimeError: If ``sock.send()`` returns a non-positive value.
    """
    payload = b"B" * chunk_size
    sent_total = 0
    view = memoryview(payload)
    while sent_total < total:
        to_send = min(chunk_size, total - sent_total)
        bytes_sent = sock.send(view[:to_send])
        if bytes_sent <= 0:
            raise RuntimeError(f"unexpected send return {bytes_sent}")
        sent_total += bytes_sent
    return sent_total


def recv_exact(sock: socket.socket, total: int, chunk_size: int = 65536) -> int:
    """Receive exactly ``total`` bytes from ``sock``.

    Args:
        sock: Connected TCP socket.
        total: Number of bytes to receive.
        chunk_size: Maximum buffer size per ``recv()`` call.

    Returns:
        Total bytes received (equal to ``total``).

    Raises:
        RuntimeError: If EOF arrives before ``total`` bytes are read.
    """
    recv_total = 0
    while recv_total < total:
        to_recv = min(chunk_size, total - recv_total)
        data = sock.recv(to_recv)
        if not data:
            raise RuntimeError(
                f"unexpected EOF after {recv_total} of {total} bytes"
            )
        recv_total += len(data)
    return recv_total


def addr_family(host: str) -> int:
    """Select IPv4 or IPv6 address family for ``host``.

    Args:
        host: IP literal address (e.g. ``127.0.0.1`` or ``::1``).

    Returns:
        ``socket.AF_INET6`` if ``host`` contains ``':'``, else ``socket.AF_INET``.
    """
    return socket.AF_INET6 if ":" in host else socket.AF_INET


def make_listener(host: str, port: int = 0) -> socket.socket:
    """Create, bind, and listen on a TCP socket.

    Args:
        host: Bind address.
        port: TCP port (0 selects an ephemeral port).

    Returns:
        Listening TCP socket. Caller owns closing it.
    """
    server_sock = socket.socket(addr_family(host), socket.SOCK_STREAM)
    server_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server_sock.bind((host, port))
    server_sock.listen(64)
    return server_sock


def emit(obj: dict) -> None:
    """Write one JSON object line to stdout and flush immediately.

    Args:
        obj: JSON-serializable payload dictionary.
    """
    sys.stdout.write(json.dumps(obj) + "\n")
    sys.stdout.flush()


def cmd_server(args: argparse.Namespace) -> int:
    """Run a TCP server accepting ``args.accept_count`` connections.

    Args:
        args: Parsed CLI namespace containing host, comm, and byte counts.

    Returns:
        Process exit code (0 on success).
    """
    actual = set_comm(args.comm)
    server_sock = make_listener(args.host, 0)
    port = server_sock.getsockname()[1]
    emit({"event": "ready", "comm": actual, "port": port, "pid": os.getpid()})

    total_tx = 0
    total_rx = 0
    for _ in range(args.accept_count):
        conn, _ = server_sock.accept()
        with conn:
            conn.settimeout(args.timeout)
            if args.recv_bytes > 0:
                total_rx += recv_exact(conn, args.recv_bytes)
            if args.send_bytes > 0:
                total_tx += send_exact(conn, args.send_bytes)
    server_sock.close()
    emit({"event": "done", "comm": actual, "tx_bytes": total_tx, "rx_bytes": total_rx})
    return 0


def cmd_client(args: argparse.Namespace) -> int:
    """Run a TCP client sending and receiving exact byte counts.

    Args:
        args: Parsed CLI namespace containing target host, port, and byte counts.

    Returns:
        Process exit code (0 on success).
    """
    actual = set_comm(args.comm)
    if args.wait_stdin:
        sys.stdin.readline()

    total_tx = 0
    total_rx = 0
    with socket.socket(addr_family(args.host), socket.SOCK_STREAM) as client_sock:
        client_sock.settimeout(args.timeout)
        client_sock.connect((args.host, args.port))
        if args.send_bytes > 0:
            total_tx += send_exact(client_sock, args.send_bytes)
        if args.recv_bytes > 0:
            total_rx += recv_exact(client_sock, args.recv_bytes)
    emit({"event": "done", "comm": actual, "tx_bytes": total_tx, "rx_bytes": total_rx})
    return 0


def cmd_threaded_client(args: argparse.Namespace) -> int:
    """Spawn worker threads with distinct thread ``comm`` names to transfer TCP data.

    Args:
        args: Parsed CLI namespace specifying leader comm, worker prefix, and thread count.

    Returns:
        Process exit code (0 on success, 1 if any worker raised an error).
    """
    actual = set_comm(args.comm)
    barrier = threading.Barrier(args.threads)
    results = []
    lock = threading.Lock()
    errors = []

    def worker(idx: int) -> None:
        try:
            worker_name = f"{args.worker_prefix}{idx}"
            comm_buf = ctypes.create_string_buffer(worker_name.encode("ascii")[:15] + b"\x00", 16)
            rc = _libc.prctl(PR_SET_NAME, comm_buf, 0, 0, 0)
            if rc != 0:
                err = ctypes.get_errno()
                raise OSError(err, os.strerror(err))
            with open(f"/proc/self/task/{threading.get_native_id()}/comm", "r", encoding="ascii") as comm_file:
                thread_comm = comm_file.read().strip()

            barrier.wait(timeout=args.timeout)
            with socket.socket(addr_family(args.host), socket.SOCK_STREAM) as client_sock:
                client_sock.settimeout(args.timeout)
                client_sock.connect((args.host, args.port))
                tx = send_exact(client_sock, args.send_bytes) if args.send_bytes > 0 else 0
                rx = recv_exact(client_sock, args.recv_bytes) if args.recv_bytes > 0 else 0
            with lock:
                results.append({"thread_comm": thread_comm, "tx_bytes": tx, "rx_bytes": rx})
        except Exception as exc:  # pragma: no cover
            with lock:
                errors.append(str(exc))

    threads = [threading.Thread(target=worker, args=(i,)) for i in range(args.threads)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join(timeout=args.timeout)

    if errors:
        emit({"event": "error", "errors": errors})
        return 1

    emit(
        {
            "event": "done",
            "comm": actual,
            "tx_bytes": sum(item["tx_bytes"] for item in results),
            "rx_bytes": sum(item["rx_bytes"] for item in results),
            "workers": results,
        }
    )
    return 0


def cmd_rename_client(args: argparse.Namespace) -> int:
    """Send TCP data before and after renaming the leader process via ``prctl``.

    Args:
        args: Parsed CLI namespace containing before/after names and byte counts.

    Returns:
        Process exit code (0 on success).
    """
    first_actual = set_comm(args.comm_before)
    family = addr_family(args.host)
    with socket.socket(family, socket.SOCK_STREAM) as sock_before:
        sock_before.settimeout(args.timeout)
        sock_before.connect((args.host, args.port))
        tx_before = send_exact(sock_before, args.send_before)

    second_actual = set_comm(args.comm_after)
    with socket.socket(family, socket.SOCK_STREAM) as sock_after:
        sock_after.settimeout(args.timeout)
        sock_after.connect((args.host, args.port))
        tx_after = send_exact(sock_after, args.send_after)

    emit(
        {
            "event": "done",
            "comm_before": first_actual,
            "tx_before": tx_before,
            "comm_after": second_actual,
            "tx_after": tx_after,
        }
    )
    return 0


def cmd_edge_server(args: argparse.Namespace) -> int:
    """Run the isolated peer server for T15 nonpositive/partial-return testing.

    Args:
        args: Parsed CLI namespace containing server ``comm`` and timeout.

    Returns:
        Process exit code (0 on success).
    """
    actual = set_comm(args.comm)
    server_sock = make_listener("127.0.0.1", 0)
    port = server_sock.getsockname()[1]
    emit({"event": "ready", "comm": actual, "port": port, "pid": os.getpid()})

    peer_rx_total = 0
    conn, _ = server_sock.accept()
    with conn:
        conn.settimeout(args.timeout)
        # Let client trigger EAGAIN on recv first.
        time.sleep(0.15)
        # Send a known 1234-byte chunk so client can do partial recv (500 then rest).
        conn.sendall(b"R" * 1234)
        # Drain everything the client actually sent, then close so client sees EOF.
        time.sleep(0.15)
        while True:
            chunk = conn.recv(65536)
            if not chunk:
                break
            peer_rx_total += len(chunk)
    server_sock.close()

    emit(
        {
            "event": "done",
            "comm": actual,
            "tx_bytes": 1234,
            "rx_bytes": peer_rx_total,
        }
    )
    return 0


def cmd_edge_client(args: argparse.Namespace) -> int:
    """Exercise zero-byte send, ``EAGAIN`` send/recv, EOF recv, and partial send/recv.

    Args:
        args: Parsed CLI namespace containing client ``comm``, target port, and timeout.

    Returns:
        Process exit code (0 on success).
    """
    actual = set_comm(args.comm)

    client_tx = 0
    client_rx = 0
    partial_send_observed = False
    eagain_recv_observed = False
    eagain_send_observed = False
    zero_send_done = False

    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as client_sock:
        client_sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4096)
        client_sock.connect(("127.0.0.1", args.port))
        client_sock.setblocking(False)

        # Zero-byte send: should return 0 and not count.
        zero_sent = client_sock.send(b"")
        assert zero_sent == 0
        zero_send_done = True

        # Non-blocking recv on empty socket: EAGAIN (negative return in kernel).
        try:
            client_sock.recv(1024)
        except BlockingIOError:
            eagain_recv_observed = True

        # Read 500 bytes (partial vs 1234 available), then the remaining 734.
        client_sock.setblocking(True)
        client_sock.settimeout(args.timeout)
        part1 = client_sock.recv(500)
        part2 = client_sock.recv(4096)
        client_rx = len(part1) + len(part2)
        while client_rx < 1234:
            more = client_sock.recv(4096)
            if not more:
                break
            client_rx += len(more)

        # Attempt oversized non-blocking sends to induce a partial positive send and EAGAIN.
        client_sock.setblocking(False)
        big_payload = b"S" * (1024 * 1024)
        for _ in range(32):
            try:
                bytes_sent = client_sock.send(big_payload)
                if 0 < bytes_sent < len(big_payload):
                    partial_send_observed = True
                client_tx += bytes_sent
            except BlockingIOError:
                eagain_send_observed = True
                break

        # Half-close write so peer drains and closes, then observe EOF (0-byte recv).
        client_sock.shutdown(socket.SHUT_WR)
        client_sock.setblocking(True)
        client_sock.settimeout(args.timeout)
        eof_data = client_sock.recv(1024)
        assert eof_data == b""

    emit(
        {
            "event": "done",
            "comm": actual,
            "tx_bytes": client_tx,
            "rx_bytes": client_rx,
            "zero_send_done": zero_send_done,
            "eagain_recv_observed": eagain_recv_observed,
            "eagain_send_observed": eagain_send_observed,
            "partial_send_observed": partial_send_observed,
        }
    )
    return 0


def main() -> int:
    """Parse CLI arguments and dispatch the requested workload mode.

    Returns:
        Exit code returned by the selected workload handler.
    """
    parser = argparse.ArgumentParser()
    subparsers = parser.add_subparsers(dest="mode", required=True)

    server_parser = subparsers.add_parser("server")
    server_parser.add_argument("--comm", required=True)
    server_parser.add_argument("--host", default="127.0.0.1")
    server_parser.add_argument("--accept-count", type=int, default=1)
    server_parser.add_argument("--recv-bytes", type=int, default=0)
    server_parser.add_argument("--send-bytes", type=int, default=0)
    server_parser.add_argument("--timeout", type=float, default=20.0)
    server_parser.set_defaults(func=cmd_server)

    client_parser = subparsers.add_parser("client")
    client_parser.add_argument("--comm", required=True)
    client_parser.add_argument("--host", default="127.0.0.1")
    client_parser.add_argument("--port", type=int, required=True)
    client_parser.add_argument("--send-bytes", type=int, default=0)
    client_parser.add_argument("--recv-bytes", type=int, default=0)
    client_parser.add_argument("--timeout", type=float, default=20.0)
    client_parser.add_argument("--wait-stdin", action="store_true")
    client_parser.set_defaults(func=cmd_client)

    threaded_parser = subparsers.add_parser("threaded-client")
    threaded_parser.add_argument("--comm", required=True)
    threaded_parser.add_argument("--worker-prefix", default="bnmw")
    threaded_parser.add_argument("--host", default="127.0.0.1")
    threaded_parser.add_argument("--port", type=int, required=True)
    threaded_parser.add_argument("--threads", type=int, default=4)
    threaded_parser.add_argument("--send-bytes", type=int, default=0)
    threaded_parser.add_argument("--recv-bytes", type=int, default=0)
    threaded_parser.add_argument("--timeout", type=float, default=20.0)
    threaded_parser.set_defaults(func=cmd_threaded_client)

    rename_parser = subparsers.add_parser("rename-client")
    rename_parser.add_argument("--comm-before", required=True)
    rename_parser.add_argument("--comm-after", required=True)
    rename_parser.add_argument("--host", default="127.0.0.1")
    rename_parser.add_argument("--port", type=int, required=True)
    rename_parser.add_argument("--send-before", type=int, required=True)
    rename_parser.add_argument("--send-after", type=int, required=True)
    rename_parser.add_argument("--timeout", type=float, default=20.0)
    rename_parser.set_defaults(func=cmd_rename_client)

    edge_server_parser = subparsers.add_parser("edge-server")
    edge_server_parser.add_argument("--comm", required=True)
    edge_server_parser.add_argument("--timeout", type=float, default=20.0)
    edge_server_parser.set_defaults(func=cmd_edge_server)

    edge_client_parser = subparsers.add_parser("edge-client")
    edge_client_parser.add_argument("--comm", required=True)
    edge_client_parser.add_argument("--port", type=int, required=True)
    edge_client_parser.add_argument("--timeout", type=float, default=20.0)
    edge_client_parser.set_defaults(func=cmd_edge_client)

    args = parser.parse_args()
    return args.func(args)


if __name__ == "__main__":
    raise SystemExit(main())
