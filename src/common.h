/**
 * @file common.h
 * @brief Shared kernel/user-space ABI definitions for BeeNetMeter.
 *
 * All map keys and values use fixed-width integer types with identical layout
 * in both the eBPF program and C17 user-space code. No pointers are stored in
 * BPF maps.
 */

#ifndef BEENETMETER_COMMON_H
#define BEENETMETER_COMMON_H

#ifndef __BPF__
#include <linux/types.h>
#endif

/** @brief Semantic version string displayed in CLI and terminal headers. */
#define BNM_VERSION "0.1.0"

/** @brief Fixed kernel `comm` buffer size including trailing NUL byte. */
#define BNM_COMM_LEN 16

/** @brief Default maximum distinct process names retained in `traffic_map`. */
#define BNM_DEFAULT_MAX_ENTRIES 16384

/**
 * @brief Canonical aggregation key for `traffic_map`.
 *
 * Stores the thread group leader's kernel `comm[16]`, zero-padded and
 * NUL-terminated. PID is intentionally excluded so counters survive process
 * exit, PID reuse, and restart within a monitoring session.
 */
struct program_key {
	char comm[BNM_COMM_LEN]; /**< Zero-padded, NUL-terminated leader comm. */
};

/**
 * @brief Cumulative per-name TCP socket I/O counters stored in `traffic_map`.
 *
 * Counters are monotonically incremented in kernel space using atomic
 * additions and are never reset or evicted during a session.
 */
struct traffic_stats {
	__u64 tx_bytes; /**< Cumulative positive `tcp_sendmsg` return bytes. */
	__u64 rx_bytes; /**< Cumulative positive `tcp_recvmsg` return bytes. */
};

/**
 * @brief Cumulative accounting diagnostics stored at index 0 of `diag_map`.
 *
 * Updated atomically when an observation with a positive byte return cannot
 * be recorded in `traffic_map`.
 */
struct diag_stats {
	__u64 accounting_failures; /**< Total unrecoverable observation failures. */
	__u64 dropped_bytes;       /**< Sum of positive return bytes dropped. */
	__u64 name_read_failures;  /**< Failures reading leader `comm`. */
	__u64 map_full_failures;   /**< Insertions rejected with `-E2BIG`. */
	__u64 other_map_failures;  /**< Other unexpected map lookup/update errors. */
};

#endif /* BEENETMETER_COMMON_H */
