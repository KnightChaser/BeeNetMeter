/**
 * @file monitor.h
 * @brief libbpf lifecycle management and map snapshot reader.
 *
 * Lifecycle:
 *   `bnm_monitor_start()` -> zero or more `bnm_monitor_read()` calls ->
 *   `bnm_monitor_stop_and_detach()` -> optional final `bnm_monitor_read()` ->
 *   `bnm_monitor_destroy()`.
 *
 * Neither BPF maps nor links are pinned to bpffs; kernel objects are released
 * asynchronously via RCU once user-space closes the skeleton and links.
 */

#ifndef BEENETMETER_MONITOR_H
#define BEENETMETER_MONITOR_H

#include "common.h"
#include "stats.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct beenetmeter_bpf;
struct bpf_link;

/**
 * @brief Owned libbpf skeleton, tracing links, and reusable snapshot buffer.
 */
struct bnm_monitor {
	struct beenetmeter_bpf *skel; /**< Owned BPF skeleton handle (NULL when destroyed). */
	struct bpf_link *link_send;   /**< Owned `fexit/tcp_sendmsg` link (NULL when detached). */
	struct bpf_link *link_recv;   /**< Owned `fexit/tcp_recvmsg` link (NULL when detached). */
	uint32_t max_entries;         /**< Effective `traffic_map` entry capacity. */
	bool attached;                /**< True while both required hooks are attached. */
	struct bnm_raw_entry *buf;    /**< Owned reusable read buffer for `bnm_monitor_read()`. */
	size_t buf_cap;               /**< Element capacity of `buf`. */
};

/**
 * @brief Open, load, attach both TCP `fexit` hooks, and enable collection.
 *
 * Requires root or `CAP_BPF` + `CAP_PERFMON`. Collection remains gated off
 * until both hooks attach; any failure destroys partial state and returns -1
 * with `errno` preserved to the underlying error code.
 *
 * Environment overrides (used by diagnostics and integration tests):
 * - `BNM_DEBUG=1`: enable verbose libbpf debug/info logs on stderr.
 * - `BNM_TEST_MAX_ENTRIES=<n>`: override `traffic_map` capacity before load.
 * - `BNM_TEST_FAIL_SECOND_ATTACH=1`: simulate failure after first hook attaches.
 *
 * @param mon             Non-NULL monitor object to initialize.
 * @param max_entries_out Optional output receiving effective map capacity.
 * @return 0 on success, -1 on failure (with diagnostic written to stderr and `errno` set).
 */
int bnm_monitor_start(struct bnm_monitor *mon, uint32_t *max_entries_out);

/**
 * @brief Disable the `.bss` collection gate and detach both `fexit` links.
 *
 * Keeps maps open so the caller can perform a final `bnm_monitor_read()`
 * before calling `bnm_monitor_destroy()`. Safe to call on NULL or repeatedly.
 *
 * @param mon Monitor object to stop and detach.
 */
void bnm_monitor_stop_and_detach(struct bnm_monitor *mon);

/**
 * @brief Read current `traffic_map` entries and `diag_map` counters.
 *
 * Snapshot iteration is best-effort against concurrent kernel updates (not a
 * globally atomic transaction). Map entries are never cleared or deleted.
 *
 * Ownership: `*entries_out` borrows `mon->buf` and remains valid only until
 * the next `bnm_monitor_read()` or `bnm_monitor_destroy()` call on `mon`.
 *
 * @param mon         Non-NULL started monitor (`mon->skel != NULL`).
 * @param entries_out Non-NULL output receiving borrowed array pointer.
 * @param count_out   Non-NULL output receiving valid entry count.
 * @param diag_out    Non-NULL output receiving diagnostic counters.
 * @return 0 on success, -1 on invalid arguments (`errno = EINVAL`) or map/OOM error.
 */
int bnm_monitor_read(struct bnm_monitor *mon,
		     const struct bnm_raw_entry **entries_out,
		     size_t *count_out,
		     struct diag_stats *diag_out);

/**
 * @brief Stop/detach if active and release skeleton and buffer allocations.
 *
 * Safe to call on NULL or an already-destroyed monitor.
 *
 * @param mon Monitor object to destroy.
 */
void bnm_monitor_destroy(struct bnm_monitor *mon);

#endif /* BEENETMETER_MONITOR_H */
