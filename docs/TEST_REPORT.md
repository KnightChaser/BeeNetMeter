# BeeNetMeter v0.1.0 — Test Report

- Status: **PASS (16/16 acceptance tests passing: T01 via Meson clean build/unit tests; T02–T16 via real-kernel integration suite)**
- Target executable: `./build/src/beenetmeter`
- Report finalized: 2026-12-25 (session started ~17:00 JST, finalized ~17:21 JST; ~21 minutes wall clock)

## 1. Environment and Toolchain

| Component | Observed Value |
| --- | --- |
| OS | Fedora Linux 45 (Workstation Edition), `x86_64` *(note: specification lists Fedora 46 as target; VM runs Fedora 45)* |
| Kernel | `7.3.11-300.fc45.x86_64 #1 SMP PREEMPT_DYNAMIC Wed Dec 23 15:59:35 UTC 2026 x86_64` |
| Kernel BTF | `/sys/kernel/btf/vmlinux` (7,037,863 bytes, readable) |
| Relevant kernel config | `CONFIG_BPF=y`, `CONFIG_BPF_SYSCALL=y`, `CONFIG_BPF_JIT=y`, `CONFIG_BPF_JIT_ALWAYS_ON=y`, `CONFIG_BPF_UNPRIV_DEFAULT_OFF=y`, `CONFIG_DEBUG_INFO_BTF=y`, `CONFIG_HAVE_DYNAMIC_FTRACE_WITH_DIRECT_CALLS=y`, `CONFIG_HAVE_DYNAMIC_FTRACE_WITH_ARGS=y`, `CONFIG_BPF_EVENTS=y` |
| Clang | `clang version 23.1.8 (Fedora 23.1.8-2.fc45)` (targets include `bpf`, `bpfeb`, `bpfel`) |
| GCC | `gcc (GCC) 16.2.1 20261029 (Red Hat 16.2.1-3)` |
| Meson | `1.12.1` |
| Ninja | `1.13.2` |
| bpftool | `v7.7.0` (`libbpf v1.7`, features: `llvm`, `skeletons`) |
| libbpf | `1.7.0` (`pkg-config libbpf`: `-DWITH_GZFILEOP -lbpf`) |
| libelf / zlib | `0.197` / `1.3.1.zlib-ng` |
| Python | `3.15.3` |
| Execution user | `helga` (`uid=1000`, groups `helga`, `wheel`), `sudo` granted via operator `visudo` update |

## 2. Selected eBPF Hooks and Rationale

Verified against `/sys/kernel/btf/vmlinux` using `bpftool btf dump` and loaded/verified/attached against the running Linux `7.3.11-300.fc45.x86_64` kernel:

- `fexit/tcp_sendmsg`
  - BTF signature: `int tcp_sendmsg(struct sock *sk, struct msghdr *msg, size_t size)` (`type_id=52970`, `vlen=3`, return `int`)
  - Program: `on_tcp_sendmsg` in [beenetmeter.bpf.c](file:///home/helga/ghrepo/BeeNetMeter/src/bpf/beenetmeter.bpf.c)
- `fexit/tcp_recvmsg`
  - BTF signature: `int tcp_recvmsg(struct sock *sk, struct msghdr *msg, size_t len, int flags)` (`type_id=52969`, `vlen=4`, return `int` — note: no `addr_len` parameter on Linux 7.3.11)
  - Program: `on_tcp_recvmsg` in [beenetmeter.bpf.c](file:///home/helga/ghrepo/BeeNetMeter/src/bpf/beenetmeter.bpf.c)
- Identity extraction: `bpf_get_current_task_btf()` + `BPF_CORE_READ_INTO(&leader, task, group_leader)` + `BPF_CORE_READ_STR_INTO(&key.comm, leader, comm)` into a zero-initialized 16-byte `struct program_key`. Verified `struct task_struct` contains `struct task_struct *group_leader;` and `char comm[16];` in kernel BTF.
- Collection gate: `volatile __u32 collection_enabled` in `.bss`, set to `1` only after both links attach and cleared to `0` before detach.
- Maps: `traffic_map` (`BPF_MAP_TYPE_HASH`, default `max_entries = 16384`, atomic `__sync_fetch_and_add` updates, `BPF_NOEXIST` + `-EEXIST` re-lookup) and `diag_map` (`BPF_MAP_TYPE_ARRAY`, 1 entry tracking `accounting_failures`, `dropped_bytes`, `name_read_failures`, `map_full_failures`, `other_map_failures`).

## 3. Commands Executed and Observed Results

### 3.1 Clean build and unit tests (unprivileged)

```sh
rm -rf build && CCACHE_DISABLE=1 meson setup build && CCACHE_DISABLE=1 meson compile -C build && CCACHE_DISABLE=1 meson test -C build --print-errorlogs && python3 -m py_compile tests/tcp_workload.py tests/integration.py
```

Note: `CCACHE_DISABLE=1` was required inside the sandbox because the system ccache directory is read-only. Outside the sandbox, standard `meson setup build && meson compile -C build && meson test -C build --print-errorlogs` works as specified.

Observed results:
- `vmlinux.h` generated from `/sys/kernel/btf/vmlinux`
- `beenetmeter.bpf.o` compiled cleanly with `clang -g -O2 -target bpf -mcpu=v3 -D__TARGET_ARCH_x86 -Wall -Wextra -Werror`
- `beenetmeter.skel.h` generated via `bpftool gen skeleton`
- `build/src/beenetmeter` linked cleanly with zero project warnings (`14/14` Ninja steps)
- `1/2 beenetmeter:stats         OK              0.01s`
- `2/2 beenetmeter:output        OK              0.00s`
- `Ok: 2, Fail: 0`
- `py_compile` exited `0`

### 3.2 Unprivileged CLI checks

```sh
./build/src/beenetmeter --version
# BeeNetMeter v0.1.0 (exit 0)

./build/src/beenetmeter --help
# Usage printed (exit 0)

./build/src/beenetmeter --interval 10
# beenetmeter: invalid --interval '10': expected integer in 100..60000 ms
# Run with --help for usage information.
# exit 2

./build/src/beenetmeter --duration 1 --json
# libbpf: Failed to bump RLIMIT_MEMLOCK (err = -EPERM)...
# libbpf: failed to load BPF skeleton 'beenetmeter_bpf': -EPERM
# beenetmeter: failed to load BPF object: Operation not permitted (1)
# beenetmeter: root privileges or CAP_BPF + CAP_PERFMON are required to load and attach eBPF programs
# exit 1
```

### 3.3 Initial privileged integration suite (operator run, before teardown fix)

Command: `sudo python3 tests/integration.py --binary ./build/src/beenetmeter`

Observed: **13 passed, 2 failed (total 15)**. Failures were strictly in `check_no_leaked_bpf()`:
- `[FAIL] T12 Shutdown signals & duration (1.99s): leaked BPF object in bpftool map show: 200: hash name traffic_map flags 0x0`
- `[FAIL] T13 Error handling & saturation (0.33s): leaked BPF object in bpftool map show: 213: hash name traffic_map flags 0x0`

Follow-up check via `sudo bpftool link show`, `sudo bpftool map show`, `sudo bpftool prog show`, and `sudo ls -la /sys/fs/bpf` confirmed zero `beenetmeter` links, programs, maps, or pinned files remained.

### 3.4 Final privileged integration suite (after teardown polling fix)

Command: `sudo python3 tests/integration.py --binary ./build/src/beenetmeter`

```text
[PASS] T02 Kernel attach & readiness (0.27s): ready='beenetmeter: ready (hooks attached: fexit/tcp_sendmsg, fexit/tcp_recvmsg; max_entries=16384)', snapshots=3
[PASS] T03 IPv4 accounting (0.29s): exact IPv4 bnmcl4_03 TX=8MiB RX=2MiB, bnmsv4_03 RX=8MiB TX=2MiB
[PASS] T04 IPv6 accounting (0.28s): exact IPv6 bnmcl6_04 TX=8MiB RX=2MiB, bnmsv6_04 RX=8MiB TX=2MiB
[PASS] T05 Name isolation (0.34s): two distinct client/server pairs kept completely separate
[PASS] T06 Name aggregation (0.34s): 3 sequential processes aggregated to 1 row: TX=6MiB
[PASS] T07 Termination and restart (0.41s): bnm_ff07=126MiB (123+3), bnm_cu07=5MiB, bnm_sv07 RX=131MiB
[PASS] T08 Thread aggregation (0.29s): 4 worker threads attributed solely to leader bnmldr_08 (4MiB)
[PASS] T09 Concurrent insertion/update (0.52s): 8 concurrent writers produced exact TX=16777216 B with 0 failures
[PASS] T10 Live statistics & idle rates (1.09s): snapshots=7, initial interval_ms=null, saw positive rate, final idle rate=0
[PASS] T11 CLI filter/top/totals (0.34s): filtered programs=[bnmc_11a], global total_tx_bytes=6291456 >= 6MiB
[PASS] T12 Shutdown signals & duration (2.42s): SIGINT, SIGTERM, and --duration 1 (1.01s) exited 0 with no leaked BPF objects
[PASS] T13 Error handling & saturation (1.82s): unpriv_checked=True; partial init cleaned up; map cap=4 failures=20, dropped_bytes=41660, bnmc13_keep=12288, exit=1
[PASS] T14 Session reset (0.56s): session 2 started clean without bnmc_14 or bnms_14 counters
[PASS] T15 Nonpositive & partial returns (0.65s): client tx=80384 rx=1234, server tx=1234 rx=80384, eagain_recv=True eagain_send=True partial_send=True
[PASS] T16 Leader name change (0.28s): bnm_old16 TX=2MiB and bnm_new16 TX=2MiB separated after prctl rename

Summary: 15 passed, 0 failed (total 15)
```

### 3.5 Terminal & non-TTY output smoke checks + post-run BPF check

- Interactive PTY (`sudo ./build/src/beenetmeter --duration 1 --interval 500`): rendered leaderboard header, live TCP traffic (`language_server`, `sshd-session`), IEC units and rates, and `Ctrl+C to quit`.
- Redirected non-TTY stdout (`sudo ./build/src/beenetmeter --duration 1 --interval 500 | python3 ...`): `plain_stdout_ok=True bytes=902` (no ANSI escape bytes, no `Ctrl+C` footer).
- Post-run `sudo bpftool map show` and `sudo bpftool link show`: zero `beenetmeter` maps (`traffic_map`, `diag_map`, `beenetme.bss`), links, or programs remained after RCU teardown settled.

## 4. Acceptance Test Matrix

| ID | Test | Status | Evidence / Notes |
| --- | --- | --- | --- |
| T01 | Clean build | **PASS** | Fresh `rm -rf build` Meson build generated `vmlinux.h`, `beenetmeter.bpf.o`, `beenetmeter.skel.h`, and `build/src/beenetmeter` with zero project warnings; `test_stats` and `test_output` passed without root. |
| T02 | Kernel attach | **PASS** | Both `fexit/tcp_sendmsg` and `fexit/tcp_recvmsg` passed the verifier, attached, and emitted `beenetmeter: ready ...`. |
| T03 | IPv4 accounting | **PASS** | Exact counts on `127.0.0.1`: `bnmcl4_03` TX=8 MiB / RX=2 MiB; `bnmsv4_03` RX=8 MiB / TX=2 MiB. |
| T04 | IPv6 accounting | **PASS** | Exact counts on `::1`: `bnmcl6_04` TX=8 MiB / RX=2 MiB; `bnmsv6_04` RX=8 MiB / TX=2 MiB. |
| T05 | Name isolation | **PASS** | Two distinct client/server pairs kept completely separate. |
| T06 | Name aggregation | **PASS** | 3 sequential processes with `bnmc_06` aggregated to 1 row: TX=6 MiB. |
| T07 | Termination and restart | **PASS** | `bnm_ff07`=126 MiB (123 + 3 across exit/restart), `bnm_cu07`=5 MiB, `bnm_sv07` RX=131 MiB. Code inspection confirms PID is absent from `struct program_key` (`sizeof == 16`). |
| T08 | Thread aggregation | **PASS** | 4 worker threads with distinct thread `comm` attributed solely to leader `bnmldr_08` (4 MiB). |
| T09 | Concurrent insertion/update | **PASS** | 8 concurrent `bnmc_09` writers produced exact TX=16,777,216 B with 0 accounting failures. |
| T10 | Statistics | **PASS** | Unit tests (`test_stats`, `test_output`) and live test (`snapshots=7`, initial `interval_ms=null`, positive active rate, final idle rate=0) all passed. |
| T11 | CLI and JSON | **PASS** | Invalid options rejected (exit 2), `--help`/`--version` unprivileged (exit 0), NDJSON parsed, escaping and exact integer rate formatting verified, `--name`/`--top` respected while global `total_tx_bytes=6291456 >= 6 MiB`. |
| T12 | Shutdown | **PASS** | `SIGINT`, `SIGTERM`, and `--duration 1` (1.01s) all exited 0 with no leaked or pinned BPF links/programs/maps. |
| T13 | Error handling | **PASS** | Unprivileged attach failure verified both directly and via `setpriv` when run as root; partial init (`BNM_TEST_FAIL_SECOND_ATTACH=1`) cleaned up; map cap=4 reported `failures=20`, `dropped_bytes=41660`, existing `bnmc13_keep=12288`, `exit=1`. |
| T14 | Session reset | **PASS** | Session 2 started clean without `bnmc_14` or `bnms_14` counters from session 1. |
| T15 | Nonpositive/partial returns | **PASS** | Separate `edge-server` (`bnms_e15`) and `edge-client` (`bnmc_e15`) matched exact bytes (`tx=80384 rx=1234` and `tx=1234 rx=80384`) with `zero_send`, `eagain_recv`, `eagain_send`, `eof_recv`, and `partial_send` exercised. |
| T16 | Name change | **PASS** | `bnm_old16` TX=2 MiB and `bnm_new16` TX=2 MiB separated after `prctl(PR_SET_NAME)` rename. |

## 5. Defects Discovered and Repairs Performed

1. **`meson.build` missing `meson_version`:** Meson 1.12.1 warned about `meson.options` without a declared minimum version. Fixed by adding `meson_version: '>=1.1.0'`.
2. **Clang 23 `-Wmissing-declarations` in generated `vmlinux.h`:** Forward declarations inside kernel structs caused `-Werror` failures. Fixed in `src/meson.build` by passing `'-isystem', meson.current_build_dir()` instead of `'-I' + meson.current_build_dir()`, keeping `-Wall -Wextra -Werror` strict on project source.
3. **Unused `ctx` parameter in `BPF_PROG` macro expansion:** Clang `-Werror,-Wunused-parameter` flagged the hidden `ctx` parameter generated by `BPF_PROG(...)`. Fixed by adding `(void)ctx;` in `on_tcp_sendmsg` and `on_tcp_recvmsg`.
4. **`test_output.c` `argc` typo:** `test_cli_parsing` passed `argc = 11` for a 12-element `argv` array, dropping `--json`. Fixed by using `(int)(sizeof(argv) / sizeof(argv[0]))`.
5. **Sandbox ccache read-only error:** Running `meson compile` inside the sandbox failed on `ccache: error: Read-only file system`. Worked around for sandboxed builds with `CCACHE_DISABLE=1`.
6. **T15 loopback self-attribution & JSON rate precision:** Split `cmd_edge_cases` into separate `edge-server` (`bnms_e15`) and `edge-client` (`bnmc_e15`) processes; replaced `%.6g` JSON rate formatting in `src/output.c` with `write_json_rate` (`%.0f` for integer rates `< 1e15`, `%.2f` otherwise); strengthened T13 (`setpriv` + `BNM_TEST_MAX_ENTRIES=4` pre-populated accumulation check); added live T10 (`test_t10_live_rates_and_idle`).
7. **T12/T13 `check_no_leaked_bpf()` race with kernel RCU deferred-free:** Checking `bpftool map show` ~2 ms after `beenetmeter` exited caught unreferenced `traffic_map` objects awaiting asynchronous kernel RCU cleanup (confirmed zero links, programs, pins, or owning PIDs). Updated `check_no_leaked_bpf()` to also check `bpftool prog show` and `/sys/fs/bpf` and poll up to `2.0s` for RCU teardown to settle; both T12 and T13 now pass cleanly.

## 6. Remaining Limitations and Open Items

- **OS version note:** Specification lists Fedora 46 as target; this VM runs Fedora 45 (`7.3.11-300.fc45.x86_64`).
- **Repository license:** `src/bpf/beenetmeter.bpf.c` declares `Dual BSD/GPL`. A repository-wide `LICENSE` file has not yet been created pending operator selection.
- **Measurement scope limitations:** Ordinary synchronous TCP socket I/O only. `sendfile`, `splice`, zero-copy, `io_uring`, kernel TLS, and `MSG_PEEK` are not guaranteed to have equivalent coverage or attribution (repeated `MSG_PEEK` may double-count).
- **Unexercised kernel paths:** Special I/O paths listed above and actual PID reuse (verified structurally by absence of PID in `struct program_key` and operationally by exit/restart in T07) were not directly executed.

## 7. Human Interventions and Timing

- Human interventions:
  1. Operator executed `sudo python3 tests/integration.py --binary ./build/src/beenetmeter` once and shared the output (13 passed, 2 failed due to `check_no_leaked_bpf` timing).
  2. Operator updated `visudo` to allow `sudo` for autonomous final verification.
- Elapsed time: ~21 minutes wall clock (`17:00`–`17:21` JST).
- Token usage: Not exposed inside the agent environment.

## 8. Post-Refactoring Revalidation (2026-12-25)

A focused refactoring pass added Doxygen docblocks across all C headers/sources/eBPF code, Google-style docstrings across Python test scripts, cleaned up cryptic variable names, removed the mutable `g_sort_field` global in `src/stats.c` (using direct `qsort` comparators), and added explicit NULL/`EINVAL`/`ENOBUFS`/`BNM_STATS_ERR_INVAL` checks and overflow/errno guards without changing Meson files or adding unnecessary abstractions.

- **Meson build files:** `git diff meson.build meson.options src/meson.build tests/meson.build` returned empty (unchanged).
- **Clean build & unit tests (T01):** `rm -rf build && CCACHE_DISABLE=1 meson setup build && CCACHE_DISABLE=1 meson compile -C build && CCACHE_DISABLE=1 meson test -C build --print-errorlogs && python3 -m py_compile tests/tcp_workload.py tests/integration.py` — `14/14` targets built with zero project warnings; `beenetmeter:stats` (`OK 0.01s`), `beenetmeter:output` (`OK 0.01s`).
- **Privileged integration suite (T02–T16):** `sudo python3 tests/integration.py --binary ./build/src/beenetmeter` — **`15 passed, 0 failed (total 15)`** (`T12`: SIGINT/SIGTERM/`--duration 1` clean; `T13`: `unpriv_checked=True`, partial init cleaned up, `failures=22`, `dropped_bytes=68802`, `bnmc13_keep=12288`, `exit=1`; `T15`: client `tx=80384 rx=1234`, server `tx=1234 rx=80384`).

