/**
 * @file beenetmeter.bpf.c
 * @brief eBPF hooks for passive system-wide TCP socket I/O accounting.
 *
 * Kernel-space responsibilities are intentionally limited to observing positive
 * return values of `tcp_sendmsg` and `tcp_recvmsg`, extracting the thread group
 * leader's canonical `comm[16]`, updating `traffic_map` atomically, and
 * recording unrecoverable accounting failures in `diag_map`.
 *
 * Verified BTF signatures on target kernel `7.3.11-300.fc45.x86_64`:
 * - `int tcp_sendmsg(struct sock *sk, struct msghdr *msg, size_t size)`
 * - `int tcp_recvmsg(struct sock *sk, struct msghdr *msg, size_t len, int flags)`
 */

#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include <bpf/bpf_core_read.h>

#include "common.h"

/** @brief Linux `-E2BIG` returned when a fixed-capacity BPF hash map is full. */
#define BNM_E2BIG  7

/** @brief Linux `-EEXIST` returned by `BPF_NOEXIST` on concurrent insertion. */
#define BNM_EEXIST 17

/**
 * @brief Classification of unrecoverable accounting failures in `diag_map`.
 */
enum bnm_fail_kind {
	BNM_FAIL_NAME = 1,      /**< Failed to read leader `task_struct->comm`. */
	BNM_FAIL_MAP_FULL = 2,  /**< `traffic_map` reached `max_entries`. */
	BNM_FAIL_MAP_OTHER = 3, /**< Other unexpected map lookup/update error. */
};

/** @brief License required for CO-RE and `bpf_get_current_task_btf()` helpers. */
char LICENSE[] SEC("license") = "Dual BSD/GPL";

/**
 * @brief Session collection gate stored in `.bss`.
 *
 * Remains `0` until user-space attaches both required `fexit` hooks, preventing
 * partial-session counting during startup and halting updates before detach.
 */
volatile __u32 collection_enabled = 0;

/**
 * @brief Cumulative TX/RX byte counters keyed by leader `struct program_key`.
 *
 * Uses `BPF_MAP_TYPE_HASH` (preallocated, no LRU eviction, no automatic deletion)
 * so saturation fails explicitly with `-E2BIG` while existing entries keep
 * accumulating atomically. Not pinned to bpffs.
 */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, BNM_DEFAULT_MAX_ENTRIES);
	__type(key, struct program_key);
	__type(value, struct traffic_stats);
} traffic_map SEC(".maps");

/**
 * @brief Single-element diagnostic counter array for accounting failures.
 *
 * Separate from `traffic_map` so failures remain visible even when
 * `traffic_map` is saturated. Not pinned to bpffs.
 */
struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, struct diag_stats);
} diag_map SEC(".maps");

/**
 * @brief Atomically record an unrecoverable accounting failure in `diag_map`.
 *
 * Verifier notes: inlined into callers; `diag` is checked for NULL before
 * dereference; `__sync_fetch_and_add` return values are intentionally ignored.
 *
 * @param bytes Positive return byte count that could not be accounted.
 * @param kind  Failure category to increment alongside total failures.
 */
static __always_inline void record_failure(__u64 bytes, enum bnm_fail_kind kind)
{
	__u32 diag_key = 0;
	struct diag_stats *diag = bpf_map_lookup_elem(&diag_map, &diag_key);

	if (!diag)
		return;

	__sync_fetch_and_add(&diag->accounting_failures, 1);
	__sync_fetch_and_add(&diag->dropped_bytes, bytes);

	if (kind == BNM_FAIL_NAME)
		__sync_fetch_and_add(&diag->name_read_failures, 1);
	else if (kind == BNM_FAIL_MAP_FULL)
		__sync_fetch_and_add(&diag->map_full_failures, 1);
	else
		__sync_fetch_and_add(&diag->other_map_failures, 1);
}

/**
 * @brief Atomically add bytes to either the TX or RX counter of a map entry.
 *
 * Safe under concurrent multi-CPU execution on shared hash map values.
 *
 * @param stats Non-NULL pointer to a `traffic_map` value slot.
 * @param bytes Positive byte count to add.
 * @param is_tx True to increment `tx_bytes`, false to increment `rx_bytes`.
 */
static __always_inline void add_bytes(struct traffic_stats *stats, __u64 bytes, bool is_tx)
{
	if (is_tx)
		__sync_fetch_and_add(&stats->tx_bytes, bytes);
	else
		__sync_fetch_and_add(&stats->rx_bytes, bytes);
}

/**
 * @brief Attribute a positive TCP socket I/O return value to leader `comm`.
 *
 * Extracts `current->group_leader->comm` using CO-RE into a fully zeroed
 * `struct program_key` so trailing padding bytes after the first NUL are
 * canonical for map hashing. Handles concurrent first insertion via
 * `BPF_NOEXIST` followed by re-lookup and atomic add on `-EEXIST` without
 * overwriting existing counters.
 *
 * @param bytes Positive byte count returned by `tcp_sendmsg` or `tcp_recvmsg`.
 * @param is_tx True for send (TX), false for receive (RX).
 * @return Always returns 0 as required by `fexit` tracing programs.
 */
static __always_inline int record_traffic(__u64 bytes, bool is_tx)
{
	struct program_key key;
	struct task_struct *task;
	struct task_struct *leader = NULL;
	struct traffic_stats *stats;
	long rc;

	/* Zero-initialize all 16 bytes so trailing padding after NUL is canonical. */
	__builtin_memset(&key, 0, sizeof(key));

	task = bpf_get_current_task_btf();
	if (!task) {
		record_failure(bytes, BNM_FAIL_NAME);
		return 0;
	}

	rc = BPF_CORE_READ_INTO(&leader, task, group_leader);
	if (rc != 0 || !leader) {
		record_failure(bytes, BNM_FAIL_NAME);
		return 0;
	}

	rc = BPF_CORE_READ_STR_INTO(&key.comm, leader, comm);
	if (rc <= 0) {
		record_failure(bytes, BNM_FAIL_NAME);
		return 0;
	}
	key.comm[BNM_COMM_LEN - 1] = '\0';

	stats = bpf_map_lookup_elem(&traffic_map, &key);
	if (stats) {
		add_bytes(stats, bytes, is_tx);
		return 0;
	}

	struct traffic_stats initial_stats = {
		.tx_bytes = is_tx ? bytes : 0,
		.rx_bytes = is_tx ? 0 : bytes,
	};

	rc = bpf_map_update_elem(&traffic_map, &key, &initial_stats, BPF_NOEXIST);
	if (rc == 0)
		return 0;

	/*
	 * Another CPU inserted this key concurrently: re-lookup and atomically add
	 * instead of dropping the observation or overwriting existing counters.
	 */
	if (rc == -BNM_EEXIST) {
		stats = bpf_map_lookup_elem(&traffic_map, &key);
		if (stats) {
			add_bytes(stats, bytes, is_tx);
			return 0;
		}
		record_failure(bytes, BNM_FAIL_MAP_OTHER);
		return 0;
	}

	if (rc == -BNM_E2BIG)
		record_failure(bytes, BNM_FAIL_MAP_FULL);
	else
		record_failure(bytes, BNM_FAIL_MAP_OTHER);

	return 0;
}

/**
 * @brief `fexit/tcp_sendmsg` probe recording positive TX byte returns.
 *
 * Zero and negative returns are ignored. Guarded by `collection_enabled`.
 */
SEC("fexit/tcp_sendmsg")
int BPF_PROG(on_tcp_sendmsg, struct sock *sk, struct msghdr *msg, size_t size, int ret)
{
	(void)ctx;
	(void)sk;
	(void)msg;
	(void)size;

	if (!collection_enabled || ret <= 0)
		return 0;

	return record_traffic((__u64)ret, true);
}

/**
 * @brief `fexit/tcp_recvmsg` probe recording positive RX byte returns.
 *
 * Zero and negative returns are ignored. Guarded by `collection_enabled`.
 * Note: target kernel `7.3.11` omits the legacy `addr_len` parameter.
 */
SEC("fexit/tcp_recvmsg")
int BPF_PROG(on_tcp_recvmsg, struct sock *sk, struct msghdr *msg, size_t len, int flags, int ret)
{
	(void)ctx;
	(void)sk;
	(void)msg;
	(void)len;
	(void)flags;

	if (!collection_enabled || ret <= 0)
		return 0;

	return record_traffic((__u64)ret, false);
}
