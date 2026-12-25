/**
 * @file stats.c
 * @brief Implementation of snapshot rate math, validation, filtering, and sorting.
 */

#include "stats.h"

#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(struct program_key) == BNM_COMM_LEN,
	       "struct program_key size mismatch");
_Static_assert(sizeof(struct traffic_stats) == 16,
	       "struct traffic_stats size mismatch");
_Static_assert(sizeof(struct diag_stats) == 40,
	       "struct diag_stats size mismatch");

/** @brief One slot in the open-addressed previous-counter hash table. */
struct bnm_prev_slot {
	bool occupied;
	struct program_key key;
	uint64_t tx_bytes;
	uint64_t rx_bytes;
};

/**
 * @brief Format an error message into an optional caller buffer.
 */
static void set_err(char *errbuf, size_t errbuf_sz, const char *fmt, ...)
{
	va_list ap;

	if (!errbuf || errbuf_sz == 0)
		return;

	va_start(ap, fmt);
	vsnprintf(errbuf, errbuf_sz, fmt, ap);
	va_end(ap);
}

/**
 * @brief Compute a 64-bit FNV-1a hash over the canonical 16-byte key.
 *
 * @param key Non-NULL canonical zero-padded `struct program_key`.
 * @return 64-bit hash value.
 */
static uint64_t hash_key(const struct program_key *key)
{
	uint64_t hash = 14695981039346656037ULL;

	for (size_t i = 0; i < BNM_COMM_LEN; i++) {
		hash ^= (uint8_t)key->comm[i];
		hash *= 1099511628211ULL;
	}
	return hash;
}

/**
 * @brief Allocate a larger power-of-two slot array and rehash occupied entries.
 *
 * Existing `state->slots` is freed only after allocation succeeds.
 *
 * @param state   Non-NULL stats state.
 * @param new_cap New power-of-two slot count (must be > `state->count`).
 * @return `BNM_STATS_OK` on success, `BNM_STATS_ERR_NOMEM` on allocation failure.
 */
static int table_grow(struct bnm_stats_state *state, size_t new_cap)
{
	struct bnm_prev_slot *new_slots;

	new_slots = calloc(new_cap, sizeof(*new_slots));
	if (!new_slots)
		return BNM_STATS_ERR_NOMEM;

	for (size_t i = 0; i < state->capacity; i++) {
		if (!state->slots[i].occupied)
			continue;

		size_t idx = (size_t)(hash_key(&state->slots[i].key) & (new_cap - 1));
		while (new_slots[idx].occupied)
			idx = (idx + 1) & (new_cap - 1);
		new_slots[idx] = state->slots[i];
	}

	free(state->slots);
	state->slots = new_slots;
	state->capacity = new_cap;
	return BNM_STATS_OK;
}

/**
 * @brief Look up a key in the previous-counter hash table.
 *
 * @param state Non-NULL stats state.
 * @param key   Non-NULL canonical 16-byte key.
 * @return Borrowed pointer to the matching slot (valid until next `table_grow()`
 *         or `bnm_stats_destroy()`), or NULL if absent.
 */
static const struct bnm_prev_slot *table_find(const struct bnm_stats_state *state,
					      const struct program_key *key)
{
	if (!state->slots || state->capacity == 0)
		return NULL;

	size_t idx = (size_t)(hash_key(key) & (state->capacity - 1));
	for (;;) {
		const struct bnm_prev_slot *slot = &state->slots[idx];

		if (!slot->occupied)
			return NULL;
		if (memcmp(slot->key.comm, key->comm, BNM_COMM_LEN) == 0)
			return slot;
		idx = (idx + 1) & (state->capacity - 1);
	}
}

/**
 * @brief Insert or update cumulative counters for `key`, growing at 70% load.
 *
 * @param state    Non-NULL stats state.
 * @param key      Non-NULL canonical 16-byte key.
 * @param tx_bytes Current cumulative TX bytes.
 * @param rx_bytes Current cumulative RX bytes.
 * @return `BNM_STATS_OK` on success, `BNM_STATS_ERR_NOMEM` on growth failure.
 */
static int table_put(struct bnm_stats_state *state, const struct program_key *key,
		     uint64_t tx_bytes, uint64_t rx_bytes)
{
	if (state->capacity == 0) {
		if (table_grow(state, 64) != BNM_STATS_OK)
			return BNM_STATS_ERR_NOMEM;
	} else if ((state->count + 1) * 10 >= state->capacity * 7) {
		if (state->capacity > SIZE_MAX / 2 / sizeof(*state->slots))
			return BNM_STATS_ERR_NOMEM;
		if (table_grow(state, state->capacity * 2) != BNM_STATS_OK)
			return BNM_STATS_ERR_NOMEM;
	}

	size_t idx = (size_t)(hash_key(key) & (state->capacity - 1));
	for (;;) {
		struct bnm_prev_slot *slot = &state->slots[idx];

		if (!slot->occupied) {
			slot->occupied = true;
			slot->key = *key;
			slot->tx_bytes = tx_bytes;
			slot->rx_bytes = rx_bytes;
			state->count++;
			return BNM_STATS_OK;
		}
		if (memcmp(slot->key.comm, key->comm, BNM_COMM_LEN) == 0) {
			slot->tx_bytes = tx_bytes;
			slot->rx_bytes = rx_bytes;
			return BNM_STATS_OK;
		}
		idx = (idx + 1) & (state->capacity - 1);
	}
}

static int cmp_total(const void *lhs_ptr, const void *rhs_ptr)
{
	const struct bnm_program_row *lhs = lhs_ptr;
	const struct bnm_program_row *rhs = rhs_ptr;

	if (lhs->total_bytes != rhs->total_bytes)
		return (lhs->total_bytes > rhs->total_bytes) ? -1 : 1;
	return memcmp(lhs->comm, rhs->comm, BNM_COMM_LEN);
}

static int cmp_tx(const void *lhs_ptr, const void *rhs_ptr)
{
	const struct bnm_program_row *lhs = lhs_ptr;
	const struct bnm_program_row *rhs = rhs_ptr;

	if (lhs->tx_bytes != rhs->tx_bytes)
		return (lhs->tx_bytes > rhs->tx_bytes) ? -1 : 1;
	return memcmp(lhs->comm, rhs->comm, BNM_COMM_LEN);
}

static int cmp_rx(const void *lhs_ptr, const void *rhs_ptr)
{
	const struct bnm_program_row *lhs = lhs_ptr;
	const struct bnm_program_row *rhs = rhs_ptr;

	if (lhs->rx_bytes != rhs->rx_bytes)
		return (lhs->rx_bytes > rhs->rx_bytes) ? -1 : 1;
	return memcmp(lhs->comm, rhs->comm, BNM_COMM_LEN);
}

static int cmp_rate(const void *lhs_ptr, const void *rhs_ptr)
{
	const struct bnm_program_row *lhs = lhs_ptr;
	const struct bnm_program_row *rhs = rhs_ptr;

	if (lhs->has_rate != rhs->has_rate)
		return lhs->has_rate ? -1 : 1;
	if (lhs->has_rate && lhs->total_rate != rhs->total_rate)
		return (lhs->total_rate > rhs->total_rate) ? -1 : 1;
	return memcmp(lhs->comm, rhs->comm, BNM_COMM_LEN);
}

/**
 * @brief Match a canonical `comm[16]` against an optional exact filter string.
 *
 * Case-sensitive byte comparison up to the first NUL byte.
 *
 * @param comm   Canonical NUL-terminated 16-byte process name.
 * @param filter Optional NUL-terminated filter; NULL matches all names.
 * @return True if `comm` matches `filter`.
 */
static bool comm_matches_filter(const char comm[BNM_COMM_LEN], const char *filter)
{
	size_t filter_len;
	size_t comm_len;

	if (!filter)
		return true;

	filter_len = strlen(filter);
	comm_len = strnlen(comm, BNM_COMM_LEN);
	if (filter_len != comm_len)
		return false;

	return memcmp(comm, filter, comm_len) == 0;
}

void bnm_stats_init(struct bnm_stats_state *state)
{
	if (!state)
		return;

	memset(state, 0, sizeof(*state));
}

void bnm_stats_destroy(struct bnm_stats_state *state)
{
	if (!state)
		return;

	free(state->slots);
	memset(state, 0, sizeof(*state));
}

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
		      size_t errbuf_sz)
{
	struct bnm_program_row *rows = NULL;
	size_t row_count = 0;
	uint64_t total_tx = 0;
	uint64_t total_rx = 0;
	bool has_interval = false;
	uint64_t interval_ms = 0;
	double elapsed_sec = 0.0;

	if (!state || !out || (entry_count > 0 && !entries)) {
		if (out)
			memset(out, 0, sizeof(*out));
		set_err(errbuf, errbuf_sz, "invalid NULL argument to stats computation");
		return BNM_STATS_ERR_INVAL;
	}

	memset(out, 0, sizeof(*out));
	if (diag)
		out->diag = *diag;

	if (now_ns < start_ns) {
		set_err(errbuf, errbuf_sz,
			"monotonic clock moved backwards relative to session start");
		return BNM_STATS_ERR_TIME;
	}

	if (state->has_prev) {
		if (now_ns < state->prev_ns) {
			set_err(errbuf, errbuf_sz,
				"monotonic clock moved backwards between snapshots");
			return BNM_STATS_ERR_TIME;
		}
		uint64_t delta_ns = now_ns - state->prev_ns;

		if (delta_ns > 0) {
			has_interval = true;
			interval_ms = delta_ns / 1000000ULL;
			elapsed_sec = (double)delta_ns / 1000000000.0;
		}
	}

	/*
	 * Validate all entries before mutating state so an inconsistent snapshot
	 * never corrupts previous cumulative counters.
	 */
	for (size_t i = 0; i < entry_count; i++) {
		const struct bnm_raw_entry *entry = &entries[i];
		const struct bnm_prev_slot *prev;
		uint64_t prev_tx = 0;
		uint64_t prev_rx = 0;

		if (entry->tx_bytes > UINT64_MAX - entry->rx_bytes) {
			set_err(errbuf, errbuf_sz,
				"byte counter overflow for entry total");
			return BNM_STATS_ERR_OVERFLOW;
		}
		if (entry->tx_bytes > UINT64_MAX - total_tx ||
		    entry->rx_bytes > UINT64_MAX - total_rx) {
			set_err(errbuf, errbuf_sz,
				"system-wide byte total overflow");
			return BNM_STATS_ERR_OVERFLOW;
		}
		total_tx += entry->tx_bytes;
		total_rx += entry->rx_bytes;

		if (state->has_prev) {
			prev = table_find(state, &entry->key);
			if (prev) {
				prev_tx = prev->tx_bytes;
				prev_rx = prev->rx_bytes;
			}
			if (entry->tx_bytes < prev_tx || entry->rx_bytes < prev_rx) {
				set_err(errbuf, errbuf_sz,
					"inconsistent counter decrease detected (tx: %" PRIu64 " -> %" PRIu64
					", rx: %" PRIu64 " -> %" PRIu64 ")",
					prev_tx, entry->tx_bytes, prev_rx, entry->rx_bytes);
				return BNM_STATS_ERR_DECREASE;
			}
			if (has_interval) {
				double tx_rate = (double)(entry->tx_bytes - prev_tx) / elapsed_sec;
				double rx_rate = (double)(entry->rx_bytes - prev_rx) / elapsed_sec;
				double total_rate = tx_rate + rx_rate;

				if (!isfinite(tx_rate) || !isfinite(rx_rate) ||
				    !isfinite(total_rate) ||
				    tx_rate < 0.0 || rx_rate < 0.0 || total_rate < 0.0) {
					set_err(errbuf, errbuf_sz,
						"rate calculation overflow or invalid floating-point result");
					return BNM_STATS_ERR_OVERFLOW;
				}
			}
		}
	}

	if (entry_count > 0) {
		rows = calloc(entry_count, sizeof(*rows));
		if (!rows) {
			set_err(errbuf, errbuf_sz, "out of memory allocating snapshot rows");
			return BNM_STATS_ERR_NOMEM;
		}
	}

	for (size_t i = 0; i < entry_count; i++) {
		const struct bnm_raw_entry *entry = &entries[i];
		const struct bnm_prev_slot *prev = NULL;
		uint64_t prev_tx = 0;
		uint64_t prev_rx = 0;
		double tx_rate = 0.0;
		double rx_rate = 0.0;
		double total_rate = 0.0;

		if (state->has_prev) {
			prev = table_find(state, &entry->key);
			if (prev) {
				prev_tx = prev->tx_bytes;
				prev_rx = prev->rx_bytes;
			}
			if (has_interval) {
				tx_rate = (double)(entry->tx_bytes - prev_tx) / elapsed_sec;
				rx_rate = (double)(entry->rx_bytes - prev_rx) / elapsed_sec;
				total_rate = tx_rate + rx_rate;
			}
		}

		if (comm_matches_filter(entry->key.comm, name_filter)) {
			struct bnm_program_row *row = &rows[row_count++];

			memcpy(row->comm, entry->key.comm, BNM_COMM_LEN);
			row->tx_bytes = entry->tx_bytes;
			row->rx_bytes = entry->rx_bytes;
			row->total_bytes = entry->tx_bytes + entry->rx_bytes;
			row->has_rate = has_interval;
			row->tx_rate = tx_rate;
			row->rx_rate = rx_rate;
			row->total_rate = total_rate;
		}
	}

	for (size_t i = 0; i < entry_count; i++) {
		const struct bnm_raw_entry *entry = &entries[i];
		int rc = table_put(state, &entry->key, entry->tx_bytes, entry->rx_bytes);

		if (rc != BNM_STATS_OK) {
			free(rows);
			set_err(errbuf, errbuf_sz, "out of memory updating previous counters");
			return rc;
		}
	}

	state->has_prev = true;
	state->prev_ns = now_ns;

	if (row_count > 1) {
		int (*comparator)(const void *, const void *) = cmp_total;

		switch (sort_field) {
		case BNM_SORT_TX:
			comparator = cmp_tx;
			break;
		case BNM_SORT_RX:
			comparator = cmp_rx;
			break;
		case BNM_SORT_RATE:
			comparator = cmp_rate;
			break;
		case BNM_SORT_TOTAL:
		default:
			comparator = cmp_total;
			break;
		}
		qsort(rows, row_count, sizeof(*rows), comparator);
	}

	if (top > 0 && row_count > top)
		row_count = (size_t)top;

	out->elapsed_ms = (now_ns - start_ns) / 1000000ULL;
	out->has_interval = has_interval;
	out->interval_ms = interval_ms;
	out->total_tx_bytes = total_tx;
	out->total_rx_bytes = total_rx;
	out->observed_names = entry_count;
	out->rows = rows;
	out->row_count = row_count;
	return BNM_STATS_OK;
}

void bnm_snapshot_free(struct bnm_snapshot *snap)
{
	if (!snap)
		return;

	free(snap->rows);
	snap->rows = NULL;
	snap->row_count = 0;
}
