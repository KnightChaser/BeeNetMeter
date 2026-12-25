# BeeNetMeter — Project Specification

- Version: 0.1.0
- Status: Implementation specification
- Target: Fedora 46, Linux x86-64
- Executable: `beenetmeter`

## 1. Objective

BeeNetMeter is a lightweight, passive, system-wide TCP socket I/O monitor powered by eBPF. It aggregates transmitted and received bytes by process name from the beginning of a monitoring session and displays a periodically refreshed leaderboard.

The project is also an experiment in autonomous agentic development. Prefer a small, understandable implementation over additional features or speculative abstractions. The implementation must be built, loaded into the actual target kernel, and tested against controlled workloads.

The terms MUST and MUST NOT denote mandatory requirements; SHOULD denotes a recommendation that may be departed from with a documented justification.

## 2. Scope

### 2.1 Required features

- System-wide observation of ordinary TCP socket send and receive operations, including IPv4, IPv6 and loopback.
- Name-based cumulative TX and RX byte counters.
- Periodic snapshots, transfer rates, sorting and terminal leaderboard.
- NDJSON output for automated verification.
- Explicit error reporting, bounded kernel memory and graceful shutdown.
- Reproducible build and automated tests.

### 2.2 Non-goals

UDP, ICMP, raw sockets, packet capture, payload inspection, endpoint tracking, per-PID statistics, process ancestry, lifecycle tracking, Ring Buffer event delivery, network enforcement, persistent storage, daemonization, GUI and web interfaces are outside scope. Do not implement them in v0.1.0.

## 3. Required toolkit

| Component | Requirement |
| --- | --- |
| User-space language | C17 |
| BPF language/compiler | C, Clang/LLVM BPF target |
| BPF loader | libbpf |
| Kernel type information | BTF, CO-RE |
| Code generation | bpftool, generated BPF skeleton |
| Build system | Meson and Ninja |
| Unit tests | Native C, registered with Meson |
| Integration tests | Python 3 standard library |
| Terminal output | ANSI escape sequences or plain text |

Use the existing Fedora VM and installed toolchain. Inspect actual kernel version, BTF availability, compiler, libbpf and bpftool versions before implementation. Do not assume hook availability from the distribution version. Do not replace the required toolkit with BCC, bpftrace, Rust, Go or another framework. Avoid unnecessary third-party dependencies.

## 4. Measurement contract

### 4.1 Observation boundary

Measure positive return values of the selected TCP socket I/O functions in the executing task context. Prefer `fexit/tcp_sendmsg` and `fexit/tcp_recvmsg`; verify actual signatures and attachment support against target BTF. A justified alternative is allowed only if it preserves the measurement contract and passes the integration tests.

- Positive send return: increment TX by the returned byte count.
- Positive receive return: increment RX by the returned byte count.
- Zero or negative return: do not increment counters.
- Partial successful operations: count only the returned bytes.
- TCP retransmissions, protocol headers and NIC-level traffic are not separately measured.
- TX does not imply delivery to the remote peer. RX does not represent bytes arriving at the NIC.
- Loopback counts both participating sides; summing TX and RX is not a measure of unique physical traffic.

The supported baseline is ordinary synchronous TCP socket I/O. Special paths such as `sendfile`, `splice`, zero-copy, `io_uring`, kernel TLS and `MSG_PEEK` are not guaranteed to have equivalent coverage or attribution. In particular, repeated peeks may count the same data repeatedly under return-value semantics. Document these limitations; do not claim comprehensive network accounting.

### 4.2 Name identity

The aggregation key MUST be the thread group leader's kernel `comm`, represented as a canonical, zero-padded, NUL-terminated 16-byte array. Obtain it at the observation point using a suitable BTF/CO-RE mechanism, such as `bpf_get_current_task_btf()` and CO-RE reads of `group_leader->comm`. Verify the implementation on the target kernel.

Do not substitute the current worker thread's name, a PID, an executable path or a user-space `/proc` lookup. If the name cannot be read, record an accounting failure rather than silently attributing bytes to another name.

Names are case-sensitive byte strings, not executable identities. Distinct executables sharing the same comm are intentionally merged. Names are limited to 15 bytes plus NUL and may be truncated. Different helper-process names are not automatically grouped into a desktop application. If the leader name changes, subsequent observations use the new name; historical counters remain under the old name.

### 4.3 Session lifetime

A session begins when both required hooks have been successfully attached and collection is enabled. Use a collection gate or equivalent mechanism to avoid counting during partial attachment. No historical traffic is reconstructed.

All counters persist until the monitor terminates. Process exit, PID reuse and restart MUST NOT reset or transfer counters. Restarting BeeNetMeter starts a new empty session. Do not pin BPF maps or links.

Example:

| Event | Name | Bytes (TX + RX) |
| --- | --- | ---: |
| PID 10 communicates and exits | firefox | 123 MiB |
| PID 10 is reused and communicates | curl | 5 MiB |
| PID 25 communicates | firefox | 3 MiB |

Expected totals: firefox = 126 MiB; curl = 5 MiB.

## 5. Architecture

```text
TCP send/receive return hooks
             |
             v
  Read group leader comm[16]
             |
             v
  Concurrent BPF counter updates
             |
             v
  Name-keyed BPF Hash Map
             |
             v
  libbpf user-space snapshot reader
             |
             v
  Rate calculation / sorting / formatting
             |
             +----> Terminal leaderboard
             +----> NDJSON snapshots
```

Kernel-space is responsible only for observation, identity extraction, counter updates and accounting diagnostics. User-space owns configuration, BPF lifecycle, snapshots, rates, sorting and output.

## 6. Kernel data model

The following is the recommended shared logical representation:

```c
#define BNM_COMM_LEN 16

struct program_key {
    char comm[BNM_COMM_LEN];
};

struct traffic_stats {
    __u64 tx_bytes;
    __u64 rx_bytes;
};
```

Use fixed-width types and consistent kernel/user-space layout. Initialize all key bytes, including trailing padding after the first NUL. Do not store pointers in map keys or values.

### 6.1 Map policy

- Default capacity: 16,384 distinct names.
- Use `BPF_MAP_TYPE_HASH` or a justified per-CPU hash equivalent.
- Use unsigned 64-bit cumulative counters.
- No LRU eviction, automatic deletion or counter resets during a session.
- Concurrent updates MUST NOT lose bytes. For shared counters use atomic addition or an equivalent mechanism.
- Handle concurrent first insertion correctly: a failed `BPF_NOEXIST` insertion caused by another writer is not a dropped observation if a subsequent lookup and update succeed. Never overwrite an existing counter with a zero-initialized value.
- If per-CPU counters are used, correctly sum all possible CPU slots in user-space.
- On unrecoverable name-read or map-update failure, record diagnostics using a separately available counter map. At minimum expose failed observation count and dropped positive-return bytes.
- Map saturation MUST be visible to the user; existing entries should continue to accumulate. No silent eviction.

## 7. User-space statistics

Read the map periodically without clearing it. A snapshot is a best-effort view of live counters, not a globally atomic transaction. Concurrent traffic may appear in the next snapshot. After traffic stops, all successfully accounted bytes must be visible.

Use `CLOCK_MONOTONIC` and actual elapsed time between snapshots:

```text
TX rate = (current TX - previous TX) / elapsed seconds
RX rate = (current RX - previous RX) / elapsed seconds
Total   = TX + RX
Rate    = TX rate + RX rate
```

The first snapshot has unavailable rates (`N/A` or JSON `null`). For a new name in a subsequent snapshot, use zero as its previous cumulative value. Retain previous counters for all observed names, not merely displayed rows. Idle names must have zero rates after an unchanged interval.

Reject or explicitly report inconsistent counter decreases or arithmetic overflow; never produce unsigned underflow or misleading negative rates. Sort descending by the requested metric, with deterministic bytewise name ordering for ties. Unavailable rates sort after available rates.

Use IEC units (B, KiB, MiB, GiB, TiB) and corresponding per-second units. Keep raw integer bytes internally. System-wide totals must include all names, regardless of display filters and top-N truncation.

## 8. Command-line interface

```sh
sudo ./build/src/beenetmeter
sudo ./build/src/beenetmeter --interval 500 --top 10 --sort rx
sudo ./build/src/beenetmeter --name firefox
sudo ./build/src/beenetmeter --duration 10 --json
```

| Option | Default | Semantics |
| --- | --- | --- |
| `--interval <ms>` | 1000 | Integer refresh interval, 100–60000 ms |
| `--top <n>` | 20 | Maximum displayed rows; 0 means all |
| `--sort <field>` | total | `total`, `tx`, `rx`, `rate` |
| `--name <comm>` | none | Exact case-sensitive name filter |
| `--duration <sec>` | unlimited | Positive integer session duration |
| `--json` | off | NDJSON instead of terminal output |
| `--help` | — | Usage information |
| `--version` | — | Version information |

Validate arguments before loading BPF. Invalid arguments produce a diagnostic and nonzero exit status. Help and version must work without privileges. Apply filtering and sorting before top-N truncation. Filters affect output only, not collection.

### 8.1 Terminal output

```text
BeeNetMeter v0.1.0 | TCP | Elapsed 00:03:42
Total RX: 115.00 MiB  Total TX: 16.00 MiB
Names: 2 | Accounting failures: 0

NAME            RX          TX       TOTAL       RX/s       TX/s
firefox    112.00 MiB   14.00 MiB  126.00 MiB   2.00 MiB/s  0 B/s
curl         3.00 MiB    2.00 MiB    5.00 MiB   0 B/s       0 B/s

Ctrl+C to quit
```

Illustrative values only. Refresh in place when stdout is a TTY. When redirected, use plain text without terminal control sequences. Escape untrusted comm bytes so names cannot inject terminal control sequences. Restore any terminal state modified by the program on shutdown.

### 8.2 NDJSON output

Emit one complete JSON object per line, with no ANSI sequences or diagnostic messages on stdout. Flush each snapshot. Diagnostics go to stderr.

Example (formatted here for readability):

```json
{
  "elapsed_ms": 5000,
  "interval_ms": 1002,
  "total_tx_bytes": 16777216,
  "total_rx_bytes": 120586240,
  "observed_names": 2,
  "accounting_failures": 0,
  "dropped_bytes": 0,
  "programs": [
    {
      "comm": "firefox",
      "tx_bytes": 14680064,
      "rx_bytes": 117440512,
      "tx_bytes_per_sec": 0,
      "rx_bytes_per_sec": 2097152
    },
    {
      "comm": "curl",
      "tx_bytes": 2097152,
      "rx_bytes": 3145728,
      "tx_bytes_per_sec": 0,
      "rx_bytes_per_sec": 0
    }
  ]
}
```

`interval_ms` and rates are null when no previous snapshot exists. Counters are JSON integers; rates are finite nonnegative numbers or null. Serialize names safely, including quotes, backslashes, control bytes and invalid UTF-8. A reversible byte escape convention for non-ASCII comm bytes is acceptable if documented. Do not merge distinct keys during rendering. The `programs` array respects filtering and top-N; global totals and diagnostics do not.

## 9. Build and repository organization

Recommended layout (minor justified changes allowed):

```text
BeeNetMeter/
  meson.build
  meson.options
  README.md
  LICENSE
  .gitignore
  src/
    meson.build
    bpf/beenetmeter.bpf.c
    common.h
    main.c
    monitor.c
    monitor.h
    stats.c
    stats.h
    output.c
    output.h
  tests/
    meson.build
    test_stats.c
    test_output.c
    tcp_workload.py
    integration.py
  docs/
    SPECIFICATION.md
    TEST_REPORT.md
```

Meson MUST orchestrate generation of `vmlinux.h` from target BTF, compilation of the BPF object with Clang, generation of the libbpf skeleton with bpftool, and compilation/linking of the C17 executable. Generated artifacts belong in the build directory, not version control. Track dependencies so changes trigger correct rebuilds. Use Meson dependency discovery for libbpf and other required libraries. Fail with actionable diagnostics if prerequisites are missing.

Required commands:

```sh
meson setup build
meson compile -C build
meson test -C build --print-errorlogs
sudo python3 tests/integration.py --binary ./build/src/beenetmeter
```

Build and unit tests must run without root. The privileged integration suite must be explicit and must not be silently skipped by the agent. Document the actual executable path if the recommended layout changes. Enable reasonable compiler warnings and fix project-owned warnings. Use an appropriate BPF license declaration for selected helpers; document source licensing and request approval if a repository license has not been selected.

## 10. Reliability and security

- Check every relevant libbpf, allocation, map lookup, output and initialization result.
- A failure to load or attach either required hook is fatal. Clean up partial initialization; do not present a partially attached monitor as healthy.
- Provide a clear readiness indication after successful attachment and collection enablement. Integration tests must wait for readiness rather than rely solely on arbitrary sleep delays.
- Handle SIGINT and SIGTERM using signal-safe notification and normal cleanup outside signal handlers.
- On orderly shutdown or duration expiry, stop collection, detach links and emit a final snapshot where output remains usable. Release skeleton, maps, links and user-space allocations. Do not promise a globally atomic cutoff for in-flight operations.
- Use bounded memory and avoid per-operation user-space event delivery or logging.
- Treat accounting loss as degraded operation, prominently warn, and report a nonzero final status. Fatal snapshot or output failures also return nonzero.
- Monitoring is passive. Do not modify network traffic, capture payloads or change host security configuration.

## 11. Acceptance tests

All mandatory tests must pass on the target VM before declaring completion. Unit tests may use synthetic snapshots. Integration tests must exercise actual loaded eBPF programs. Use unique short leader comm names for workloads to avoid unrelated system traffic; verify names and use local TCP sockets only. Synchronize workload completion and final observation, and enforce timeouts and cleanup.

| ID | Test | Acceptance criterion |
| --- | --- | --- |
| T01 | Clean build | Fresh Meson build succeeds, generated dependencies are correct, unit tests pass without root. |
| T02 | Kernel attach | Both required hooks load, pass verifier and attach; readiness is reported. |
| T03 | IPv4 accounting | Client sends 8 MiB and receives 2 MiB; server receives 8 MiB and sends 2 MiB. Exact per-name byte counts after completion. |
| T04 | IPv6 accounting | Repeat T03 on `::1` with exact counts. |
| T05 | Name isolation | Different names maintain independent TX/RX counters. |
| T06 | Name aggregation | Multiple independent processes with the same leader comm produce one row with exact combined counters. |
| T07 | Termination and restart | Same-name workload sends 123 MiB, exits, then a new same-name process sends 3 MiB. Final TX is exactly 126 MiB. A different name sending 5 MiB remains separate. |
| T08 | Thread aggregation | Workers with distinct thread comm values contribute to the leader's name, not separate worker rows. |
| T09 | Concurrent insertion/update | Concurrent same-name workloads, including first observation, produce exact combined counts. |
| T10 | Statistics | Rates use actual elapsed time; first snapshot, new names, idle rates, sorting, ties and unit conversion are correct. |
| T11 | CLI and JSON | Invalid options rejected; NDJSON parses; escaping, filters, top-N and global totals are correct. |
| T12 | Shutdown | SIGINT, SIGTERM and duration expiry cleanly terminate; no project-owned BPF links/maps remain pinned or attached. |
| T13 | Error handling | Unprivileged attach failure (when privileges are absent), partial initialization failure and capacity exhaustion are explicit. Use a test-only small map capacity for deterministic saturation. |
| T14 | Session reset | A new monitor session starts without counters from the previous session. |
| T15 | Nonpositive/partial returns | Failed and zero-byte operations do not increment counters; positive partial returns count only actual returned bytes. Use controlled tests and document any kernel paths not directly exercised. |
| T16 | Name change | Controlled leader rename separates subsequent bytes from historical bytes under the original name. |

For T03/T04, no tolerance is necessary for the ordinary blocking workload after quiescence. Count actual successfully transferred bytes in the workload itself. Avoid unrelated control messages on the measured sockets or include them in expected counts. Use separate process synchronization mechanisms where practical.

For T07, actual PID reuse need not be forced: PID is absent from the aggregation key. Verify this property by code inspection in addition to the restart test.

## 12. Agentic development workflow

1. Inspect the target environment and identify prerequisites and viable hooks.
2. Create a short implementation plan and record assumptions.
3. Implement the smallest complete solution satisfying this specification.
4. Build with Meson and run all unit tests.
5. Load and attach the actual BPF programs; inspect verifier diagnostics on failure.
6. Run the deterministic integration suite.
7. Diagnose failures, repair root causes, rebuild and rerun relevant tests.
8. Run the complete acceptance suite again before final reporting.

Do not weaken tests, hard-code expected output, fabricate results or substitute mock data for kernel integration. Do not silently change measurement semantics to obtain a passing result. If a mandatory requirement cannot be met, report it as a blocker rather than declaring success.

Work within the repository and approved VM permissions. Use privileged execution only for required monitoring and tests. Do not alter SELinux, kernel security settings, system-wide configuration, unrelated files or processes, or install packages without authorization. Do not request or store passwords. If privilege approval or an environment change is required, stop and ask the operator. Stop and report when repeated repair attempts make no meaningful progress.

## 13. Deliverables and completion gate

Deliver the source tree, Meson build configuration, executable build target, automated tests, README, specification and `docs/TEST_REPORT.md`.

The README must describe prerequisites, build/run commands, privileges, measurement semantics, name identity limitations, supported I/O paths and capacity behavior.

The test report must include:

- Actual kernel and toolchain versions; selected hooks and rationale.
- Exact build and test commands, observed results and relevant failure diagnostics.
- PASS / FAIL / SKIP status for each acceptance test, with evidence and reasons.
- Defects discovered, repairs performed and remaining limitations.
- Human interventions and elapsed development time where observable; token usage only if supplied by the agent environment.

Completion requires a clean build, successful real-kernel attachment, passing mandatory tests, documented limitations and no unresolved correctness defects within scope. SKIP is not PASS. A blocked or incomplete implementation must be reported as such. Do not publish a release or push to a remote repository without operator authorization.
