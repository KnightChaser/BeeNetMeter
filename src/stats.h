/**
 * @file stats.h
 * @brief Snapshot rate calculation, validation, filtering, and sorting.
 *
 * User-space retains previous cumulative counters for every observed process
 * name (independent of display filters and `--top` truncation) so idle rates
 * and hidden rows stay accurate across snapshots.
 */

#ifndef BEENETMETER_STATS_H
#define BEENETMETER_STATS_H

#include "cli.h"
#include "common.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/** @brief Status codes returned by `bnm_stats_compute()`. */
enum bnm_stats_status {
	BNM_STATS_OK = 0,            /**< Snapshot computed successfully. */
	BNM_STATS_ERR_NOMEM = -1,    /**< Heap allocation failed. */
	BNM_STATS_ERR_TIME = -2,     /**< Monotonic clock moved backwards. */
	BNM_STATS_ERR_DECREASE = -3, /**< Counter decreased relative to prior snapshot. */
	BNM_STATS_ERR_OVERFLOW = -4, /**< Byte sum or floating-point rate overflowed. */
	BNM_STATS_ERR_INVAL = -5,    /**< Invalid NULL pointer argument. */
};

/** @brief Raw cumulative counters read from `traffic_map`. */
struct bnm_raw_entry {
	struct program_key key; /**< Canonical zero-padded leader `comm[16]`. */
	uint64_t tx_bytes;      /**< Cumulative TX bytes. */
	uint64_t rx_bytes;      /**< Cumulative RX bytes. */
};

/** @brief Computed per-name snapshot row ready for rendering. */
struct bnm_program_row {
	char comm[BNM_COMM_LEN]; /**< Zero-padded, NUL-terminated leader `comm`. */
	uint64_t tx_bytes;       /**< Cumulative TX bytes. */
	uint64_t rx_bytes;       /**< Cumulative RX bytes. */
	uint64_t total_bytes;    /**< Cumulative `tx_bytes + rx_bytes`. */
	bool has_rate;           /**< True if rate fields are valid; false on first/zero-delta snapshot. */
	double tx_rate;          /**< TX bytes/sec over actual monotonic interval. */
	double rx_rate;          /**< RX bytes/sec over actual monotonic interval. */
	double total_rate;       /**< `tx_rate + rx_rate` bytes/sec. */
};

/**
 * @brief Computed session snapshot produced by `bnm_stats_compute()`.
 *
 * `total_tx_bytes`, `total_rx_bytes`, `observed_names`, and `diag` always
 * reflect all observed names regardless of `name_filter` or `top`.
 *
 * Ownership: `rows` is heap-allocated (or NULL when `row_count == 0`) and must
 * be released by calling `bnm_snapshot_free()`.
 */
struct bnm_snapshot {
	uint64_t elapsed_ms;          /**< Elapsed monotonic ms since session start. */
	bool has_interval;            /**< True when a positive prior interval exists. */
	uint64_t interval_ms;         /**< Elapsed monotonic ms since previous snapshot. */
	uint64_t total_tx_bytes;      /**< System-wide cumulative TX bytes. */
	uint64_t total_rx_bytes;      /**< System-wide cumulative RX bytes. */
	size_t observed_names;        /**< Total distinct names in raw input. */
	struct diag_stats diag;       /**< Accounting failure counters from `diag_map`. */
	struct bnm_program_row *rows; /**< Filtered, sorted, truncated rows; caller-owned. */
	size_t row_count;             /**< Number of valid elements in `rows`. */
};

struct bnm_prev_slot;

/**
 * @brief Persistent previous-counter state across snapshots in one session.
 *
 * Owns its internal open-addressed hash table (`slots`), which must be freed
 * with `bnm_stats_destroy()`. Separate instances are completely independent
 * and reentrant; concurrent access to the same instance requires external
 * synchronization.
 */
struct bnm_stats_state {
	struct bnm_prev_slot *slots; /**< Owned open-addressed hash table slots. */
	size_t capacity;             /**< Power-of-two slot capacity (0 when empty). */
	size_t count;                /**< Number of occupied entries in `slots`. */
	bool has_prev;               /**< True after the first successful snapshot. */
	uint64_t prev_ns;            /**< Monotonic timestamp (ns) of last snapshot. */
};

/**
 * @brief Zero-initialize a `bnm_stats_state` instance before first use.
 *
 * No-op if `state` is NULL.
 *
 * @param state State object to initialize.
 */
void bnm_stats_init(struct bnm_stats_state *state);

/**
 * @brief Release heap memory owned by `state` and reset it to empty.
 *
 * Safe to call on a NULL pointer or an already-destroyed instance.
 *
 * @param state State object to destroy.
 */
void bnm_stats_destroy(struct bnm_stats_state *state);

/**
 * @brief Validate raw counters, compute rates, filter, sort, and truncate rows.
 *
 * On error, `out` is zero-initialized (`out->rows == NULL`), and `state` is
 * guaranteed unchanged whenever validation fails prior to state update.
 * Reentrant across distinct `state` instances (uses no mutable global state).
 *
 * @param state       Non-NULL session state holding prior cumulative counters.
 * @param entries     Raw snapshot array; may be NULL only if `entry_count == 0`.
 * @param entry_count Number of entries in `entries`.
 * @param diag        Optional diagnostic counters copied into `out->diag` (zeroed if NULL).
 * @param start_ns    Monotonic session start timestamp in nanoseconds.
 * @param now_ns      Current monotonic snapshot timestamp in nanoseconds.
 * @param sort_field  Primary descending sort metric.
 * @param name_filter Optional exact case-sensitive filter (output only).
 * @param top         Maximum rows in `out->rows`; 0 keeps all matching rows.
 * @param out         Non-NULL output snapshot; caller frees `out->rows` via `bnm_snapshot_free()`.
 * @param errbuf      Optional buffer for a NUL-terminated error message on failure.
 * @param errbuf_sz   Capacity of `errbuf` in bytes.
 * @return `BNM_STATS_OK` (0) on success, or a negative `enum bnm_stats_status` code.
 */
int bnm_stats_compute(struct bnm_stats_state *state,
		      const struct bnm_raw_entry *entries,
		      size_t entry_count,
		      const struct diag_stats *diag,
		      uint64_t start_ns,
		      uint64_t now_ns,
		      enum bnm_sort_field sort_field,
		      const char *name_filter,
		      uint64_t top,
		      struct bnm_snapshot *out,
		      char *errbuf,
		      size_t errbuf_sz);

/**
 * @brief Free the row array owned by `snap` and reset `snap->rows`/`row_count`.
 *
 * Safe to call on a NULL pointer or a snapshot with `rows == NULL`.
 *
 * @param snap Snapshot whose `rows` buffer should be released.
 */
void bnm_snapshot_free(struct bnm_snapshot *snap);

#endif /* BEENETMETER_STATS_H */
