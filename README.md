# BeeNetMeter v0.1.0

BeeNetMeter is a lightweight, passive, system-wide TCP socket I/O monitor powered by eBPF (`fexit/tcp_sendmsg` and `fexit/tcp_recvmsg`). It aggregates cumulative transmitted (TX) and received (RX) bytes by thread group leader process name (`comm`) over a monitoring session and presents a periodically refreshed terminal leaderboard or machine-readable NDJSON snapshots.

## Screenshot

![BeeNetMeter v0.1.0 terminal leaderboard](docs/assets/screenshot.png)

## Summary

- **Passive observation:** Attaches to kernel TCP send/receive return paths without modifying traffic, capturing payloads, or requiring packet sniffing.
- **Process-name aggregation:** Attributes bytes to the thread group leader's kernel `comm[16]` so worker threads roll up under their parent process name and counters survive process exit, PID reuse, and restart within a session.
- **Minimal footprint:** Maintains bounded kernel hash maps (`16384` default entries, no LRU eviction or silent drops) with explicit accounting failure reporting via a separate diagnostics map.
- **Flexible output:** Live ANSI in-place refresh on interactive TTYs, escape-free plain text when redirected, and flushed RFC 8259 NDJSON (`--json`) for automation.

## Architecture

```mermaid
flowchart TD
    subgraph Kernel["Kernel Space (eBPF / CO-RE)"]
        SEND["fexit/tcp_sendmsg (ret > 0)"]
        RECV["fexit/tcp_recvmsg (ret > 0)"]
        GATE{"collection_enabled == 1"}
        COMM["Read group_leader->comm[16]"]
        TMAP[("traffic_map (BPF_MAP_TYPE_HASH)")]
        DMAP[("diag_map (BPF_MAP_TYPE_ARRAY)")]

        SEND --> GATE
        RECV --> GATE
        GATE --> COMM
        COMM -->|"atomic add / BPF_NOEXIST"| TMAP
        COMM -.->|"read or map-full error"| DMAP
    end

    subgraph User["User Space (C17 / libbpf)"]
        MON["libbpf Monitor (monitor.c)"]
        STATS["Stats Engine: rates, filter, sort (stats.c)"]
        TERM["Terminal / Plain Output (output.c)"]
        JSON["NDJSON Output (output.c)"]

        TMAP -->|"periodic snapshot read"| MON
        DMAP -->|"failure counters"| MON
        MON --> STATS
        STATS --> TERM
        STATS --> JSON
    end
```

- **Kernel space** (`src/bpf/beenetmeter.bpf.c`) handles only observation of positive return values, CO-RE extraction of `group_leader->comm`, atomic counter updates, and failure accounting. The `.bss` `collection_enabled` gate stays `0` until both hooks attach and is cleared before detach.
- **User space** (`src/cli.c`, `src/monitor.c`, `src/stats.c`, `src/output.c`, `src/main.c`) owns CLI validation, BPF lifecycle (no bpffs pinning), `CLOCK_MONOTONIC` rate computation, filtering/sorting/truncation, signal-safe shutdown, and safe output escaping.

## Prerequisites

- Linux kernel with `CONFIG_DEBUG_INFO_BTF=y`, `CONFIG_BPF_SYSCALL=y`, `CONFIG_BPF_JIT=y`, and `fexit` tracing support (`/sys/kernel/btf/vmlinux`)
- Clang/LLVM with the `bpf` target
- `libbpf` >= 1.0 development headers and `pkg-config`
- `bpftool` with skeleton generation support
- Meson (>= 1.1.0) and Ninja
- Python 3 (for integration tests, standard library only)

## Build and Unit Tests (Unprivileged)

```sh
meson setup build
meson compile -C build
meson test -C build --print-errorlogs
```

Meson generates `vmlinux.h` from target BTF, compiles `beenetmeter.bpf.o` with Clang, emits `beenetmeter.skel.h` with `bpftool`, and links `build/src/beenetmeter` along with native C unit tests (`test_stats`, `test_output`). All generated artifacts stay under `build/`.

## Running

Monitoring requires root privileges (or `CAP_BPF` and `CAP_PERFMON`):

```sh
sudo ./build/src/beenetmeter
sudo ./build/src/beenetmeter --interval 500 --top 10 --sort rx
sudo ./build/src/beenetmeter --name firefox
sudo ./build/src/beenetmeter --duration 10 --json
```

`--help` and `--version` work without privileges.

### Options

| Option | Default | Description |
| --- | --- | --- |
| `--interval <ms>` | `1000` | Integer refresh interval (`100`–`60000` ms) |
| `--top <n>` | `20` | Maximum displayed rows (`0` shows all) |
| `--sort <field>` | `total` | Sort metric: `total`, `tx`, `rx`, `rate` |
| `--name <comm>` | none | Exact case-sensitive name filter (output only) |
| `--duration <sec>` | unlimited | Positive integer session duration in seconds |
| `--json` | off | Emit one NDJSON object per snapshot to stdout |
| `--help` | — | Print usage and exit |
| `--version` | — | Print version and exit |

## Integration Tests (Privileged)

```sh
sudo python3 tests/integration.py --binary ./build/src/beenetmeter
```

See [docs/TEST_REPORT.md](docs/TEST_REPORT.md) for verified acceptance test results (T01–T16) and [docs/SPECIFICATION.md](docs/SPECIFICATION.md) for full requirements.

## Measurement Semantics and Limitations

- **Observation boundary:** Measures positive return values of `tcp_sendmsg` (TX) and `tcp_recvmsg` (RX). Zero and negative returns are ignored. Partial successful operations count only the returned bytes.
- **Not packet accounting:** TCP retransmissions, protocol headers, and NIC-level bytes are not measured. TX does not imply remote delivery, and RX does not represent bytes arriving at the NIC. Loopback counts both client and server sides.
- **Unsupported / non-guaranteed paths:** Special I/O paths such as `sendfile`, `splice`, zero-copy, `io_uring`, kernel TLS, and `MSG_PEEK` are not guaranteed to have equivalent coverage or attribution. Repeated `MSG_PEEK` calls may double-count data.
- **Process name identity:** Keys are the thread group leader's kernel `comm[16]` (max 15 bytes plus NUL, case-sensitive byte strings, canonical zero-padded). Distinct executables sharing a `comm` are merged. Helper processes with different names are not grouped. Worker threads are attributed to their group leader. If a leader renames itself via `prctl(PR_SET_NAME)` / `execve`, subsequent bytes accumulate under the new name while historical bytes remain under the old name.
- **Session lifetime & capacity:** Collection begins only after both hooks attach and the collection gate is enabled. Maps and links are not pinned. Restarting BeeNetMeter starts a new empty session. The default BPF hash map capacity is `16384` distinct names with no LRU eviction or automatic resets. On map saturation, existing names continue accumulating, new names fail explicitly, failures and dropped bytes are reported via `diag_map`, and the monitor exits with a nonzero status.
- **NDJSON escaping:** Control bytes, quotes, backslashes, and non-ASCII/invalid UTF-8 bytes in `comm` are encoded as reversible ASCII JSON escapes (`\"`, `\\`, `\b`, `\f`, `\n`, `\r`, `\t`, and `\u00XX` for all other bytes `< 0x20` or `>= 0x7f`). Terminal output escapes control/non-ASCII bytes as `\xHH` and `\` as `\\`.

## Licensing

The eBPF program (`src/bpf/beenetmeter.bpf.c`) declares `Dual BSD/GPL` as required for kernel helper compatibility. A repository-wide `LICENSE` file has not yet been selected pending operator approval.
