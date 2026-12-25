/**
 * @file test_stats.c
 * @brief Unit tests for BeeNetMeter snapshot rate math, sorting, and validation.
 */

#include "cli.h"
#include "stats.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static struct bnm_raw_entry make_entry(const char *name, uint64_t tx, uint64_t rx)
{
	struct bnm_raw_entry e;

	memset(&e, 0, sizeof(e));
	size_t n = strlen(name);
	if (n >= BNM_COMM_LEN)
		n = BNM_COMM_LEN - 1;
	memcpy(e.key.comm, name, n);
	e.tx_bytes = tx;
	e.rx_bytes = rx;
	return e;
}

static bool approx_eq(double a, double b)
{
	return fabs(a - b) < 1e-6;
}

static void test_key_layout_has_no_pid(void)
{
	assert(sizeof(struct program_key) == BNM_COMM_LEN);
	assert(sizeof(struct traffic_stats) == 16);
}

static void test_first_snapshot_and_rates(void)
{
	struct bnm_stats_state st;
	struct bnm_snapshot snap;
	struct diag_stats diag = { 0 };
	char err[128];
	uint64_t t0 = 10000000000ULL;
	uint64_t t1 = t0 + 2500000000ULL; /* 2.5 seconds */
	uint64_t t2 = t1 + 1000000000ULL; /* 1.0 second */

	bnm_stats_init(&st);

	struct bnm_raw_entry s0[] = {
		make_entry("alpha", 1000, 2000),
		make_entry("beta", 500, 500),
	};
	assert(bnm_stats_compute(&st, s0, 2, &diag, t0, t0,
				 BNM_SORT_TOTAL, NULL, 0,
				 &snap, err, sizeof(err)) == BNM_STATS_OK);
	assert(snap.elapsed_ms == 0);
	assert(!snap.has_interval);
	assert(snap.total_tx_bytes == 1500);
	assert(snap.total_rx_bytes == 2500);
	assert(snap.observed_names == 2);
	assert(snap.row_count == 2);
	assert(!snap.rows[0].has_rate);
	assert(strcmp(snap.rows[0].comm, "alpha") == 0);
	assert(strcmp(snap.rows[1].comm, "beta") == 0);
	bnm_snapshot_free(&snap);

	/* Second snapshot: alpha grows, beta idle, gamma is newly observed (prev=0). */
	struct bnm_raw_entry s1[] = {
		make_entry("alpha", 3500, 4500),
		make_entry("beta", 500, 500),
		make_entry("gamma", 1000, 1500),
	};
	assert(bnm_stats_compute(&st, s1, 3, &diag, t0, t1,
				 BNM_SORT_RATE, NULL, 0,
				 &snap, err, sizeof(err)) == BNM_STATS_OK);
	assert(snap.elapsed_ms == 2500);
	assert(snap.has_interval);
	assert(snap.interval_ms == 2500);
	assert(snap.total_tx_bytes == 5000);
	assert(snap.total_rx_bytes == 6500);
	assert(snap.observed_names == 3);
	assert(snap.row_count == 3);

	/* alpha: tx +2500 / 2.5s = 1000, rx +2500 / 2.5s = 1000, total = 2000 */
	assert(strcmp(snap.rows[0].comm, "alpha") == 0);
	assert(snap.rows[0].has_rate);
	assert(approx_eq(snap.rows[0].tx_rate, 1000.0));
	assert(approx_eq(snap.rows[0].rx_rate, 1000.0));
	assert(approx_eq(snap.rows[0].total_rate, 2000.0));

	/* gamma: new name, tx 1000 / 2.5s = 400, rx 1500 / 2.5s = 600, total = 1000 */
	assert(strcmp(snap.rows[1].comm, "gamma") == 0);
	assert(approx_eq(snap.rows[1].tx_rate, 400.0));
	assert(approx_eq(snap.rows[1].rx_rate, 600.0));

	/* beta: idle, rate 0 */
	assert(strcmp(snap.rows[2].comm, "beta") == 0);
	assert(approx_eq(snap.rows[2].tx_rate, 0.0));
	assert(approx_eq(snap.rows[2].rx_rate, 0.0));
	bnm_snapshot_free(&snap);

	/* Third snapshot: top=1 filters output, verify hidden rows stay tracked in state. */
	assert(bnm_stats_compute(&st, s1, 3, &diag, t0, t2,
				 BNM_SORT_TX, NULL, 1,
				 &snap, err, sizeof(err)) == BNM_STATS_OK);
	assert(snap.row_count == 1);
	assert(snap.observed_names == 3);
	assert(snap.total_tx_bytes == 5000);
	assert(snap.total_rx_bytes == 6500);
	assert(strcmp(snap.rows[0].comm, "alpha") == 0);
	bnm_snapshot_free(&snap);

	/* Fourth snapshot: filter by gamma, ensure its previous counter was preserved (idle => 0 rate). */
	uint64_t t3 = t2 + 1000000000ULL;
	assert(bnm_stats_compute(&st, s1, 3, &diag, t0, t3,
				 BNM_SORT_RX, "gamma", 10,
				 &snap, err, sizeof(err)) == BNM_STATS_OK);
	assert(snap.row_count == 1);
	assert(snap.observed_names == 3);
	assert(snap.total_tx_bytes == 5000);
	assert(snap.total_rx_bytes == 6500);
	assert(strcmp(snap.rows[0].comm, "gamma") == 0);
	assert(approx_eq(snap.rows[0].tx_rate, 0.0));
	assert(approx_eq(snap.rows[0].rx_rate, 0.0));
	bnm_snapshot_free(&snap);

	bnm_stats_destroy(&st);
}

static void test_sorting_ties_and_filter_case(void)
{
	struct bnm_stats_state st;
	struct bnm_snapshot snap;
	struct diag_stats diag = { 0 };
	char err[128];
	uint64_t t0 = 1000000000ULL;

	bnm_stats_init(&st);

	struct bnm_raw_entry entries[] = {
		make_entry("zebra", 100, 100),
		make_entry("Apple", 100, 100),
		make_entry("apple", 100, 100),
		make_entry("mid", 50, 200),
		make_entry("txhi", 220, 10),
	};

	/* Total sort: mid (250), txhi (230), then ties (200) in bytewise order: Apple, apple, zebra */
	assert(bnm_stats_compute(&st, entries, 5, &diag, t0, t0,
				 BNM_SORT_TOTAL, NULL, 0,
				 &snap, err, sizeof(err)) == BNM_STATS_OK);
	assert(strcmp(snap.rows[0].comm, "mid") == 0);
	assert(strcmp(snap.rows[1].comm, "txhi") == 0);
	assert(strcmp(snap.rows[2].comm, "Apple") == 0);
	assert(strcmp(snap.rows[3].comm, "apple") == 0);
	assert(strcmp(snap.rows[4].comm, "zebra") == 0);
	bnm_snapshot_free(&snap);

	/* TX sort: txhi first */
	assert(bnm_stats_compute(&st, entries, 5, &diag, t0, t0 + 1000000000ULL,
				 BNM_SORT_TX, NULL, 0,
				 &snap, err, sizeof(err)) == BNM_STATS_OK);
	assert(strcmp(snap.rows[0].comm, "txhi") == 0);
	bnm_snapshot_free(&snap);

	/* RX sort: mid first */
	assert(bnm_stats_compute(&st, entries, 5, &diag, t0, t0 + 2000000000ULL,
				 BNM_SORT_RX, NULL, 0,
				 &snap, err, sizeof(err)) == BNM_STATS_OK);
	assert(strcmp(snap.rows[0].comm, "mid") == 0);
	bnm_snapshot_free(&snap);

	/* Case-sensitive filter: only "apple", not "Apple" */
	assert(bnm_stats_compute(&st, entries, 5, &diag, t0, t0 + 3000000000ULL,
				 BNM_SORT_TOTAL, "apple", 0,
				 &snap, err, sizeof(err)) == BNM_STATS_OK);
	assert(snap.row_count == 1);
	assert(strcmp(snap.rows[0].comm, "apple") == 0);
	bnm_snapshot_free(&snap);

	bnm_stats_destroy(&st);
}

static void test_decrease_and_overflow_rejection(void)
{
	struct bnm_stats_state st;
	struct bnm_snapshot snap;
	struct diag_stats diag = { 0 };
	char err[128];
	uint64_t t0 = 5000000000ULL;

	bnm_stats_init(&st);

	struct bnm_raw_entry s0[] = { make_entry("worker", 1000, 2000) };
	assert(bnm_stats_compute(&st, s0, 1, &diag, t0, t0,
				 BNM_SORT_TOTAL, NULL, 0,
				 &snap, err, sizeof(err)) == BNM_STATS_OK);
	bnm_snapshot_free(&snap);

	/* Counter decrease must fail cleanly. */
	struct bnm_raw_entry s_dec[] = { make_entry("worker", 999, 2000) };
	assert(bnm_stats_compute(&st, s_dec, 1, &diag, t0, t0 + 1000000000ULL,
				 BNM_SORT_TOTAL, NULL, 0,
				 &snap, err, sizeof(err)) == BNM_STATS_ERR_DECREASE);

	/* Entry tx+rx overflow must fail cleanly. */
	struct bnm_raw_entry s_ovf[] = { make_entry("ovf", UINT64_MAX, 1) };
	assert(bnm_stats_compute(&st, s_ovf, 1, &diag, t0, t0 + 1000000000ULL,
				 BNM_SORT_TOTAL, NULL, 0,
				 &snap, err, sizeof(err)) == BNM_STATS_ERR_OVERFLOW);

	/* Global total overflow across entries must fail cleanly. */
	struct bnm_raw_entry s_tot_ovf[] = {
		make_entry("a", UINT64_MAX - 5, 0),
		make_entry("b", 10, 0),
	};
	assert(bnm_stats_compute(&st, s_tot_ovf, 2, &diag, t0, t0 + 1000000000ULL,
				 BNM_SORT_TOTAL, NULL, 0,
				 &snap, err, sizeof(err)) == BNM_STATS_ERR_OVERFLOW);

	/* Clock moving backwards must fail cleanly. */
	assert(bnm_stats_compute(&st, s0, 1, &diag, t0, t0 - 1,
				 BNM_SORT_TOTAL, NULL, 0,
				 &snap, err, sizeof(err)) == BNM_STATS_ERR_TIME);

	/* Invalid NULL arguments must return BNM_STATS_ERR_INVAL. */
	assert(bnm_stats_compute(NULL, s0, 1, &diag, t0, t0,
				 BNM_SORT_TOTAL, NULL, 0,
				 &snap, err, sizeof(err)) == BNM_STATS_ERR_INVAL);
	assert(bnm_stats_compute(&st, NULL, 1, &diag, t0, t0,
				 BNM_SORT_TOTAL, NULL, 0,
				 &snap, err, sizeof(err)) == BNM_STATS_ERR_INVAL);

	bnm_stats_destroy(&st);
}

static void test_same_delta_ns_marks_rate_unavailable(void)
{
	struct bnm_stats_state st;
	struct bnm_snapshot snap;
	struct diag_stats diag = { 0 };
	char err[128];
	uint64_t t0 = 1000000000ULL;

	bnm_stats_init(&st);
	struct bnm_raw_entry s0[] = { make_entry("a", 10, 20) };
	assert(bnm_stats_compute(&st, s0, 1, &diag, t0, t0,
				 BNM_SORT_RATE, NULL, 0,
				 &snap, err, sizeof(err)) == BNM_STATS_OK);
	bnm_snapshot_free(&snap);

	assert(bnm_stats_compute(&st, s0, 1, &diag, t0, t0,
				 BNM_SORT_RATE, NULL, 0,
				 &snap, err, sizeof(err)) == BNM_STATS_OK);
	assert(!snap.has_interval);
	assert(!snap.rows[0].has_rate);
	bnm_snapshot_free(&snap);

	bnm_stats_destroy(&st);
}

static void test_many_names_table_growth(void)
{
	struct bnm_stats_state st;
	struct bnm_snapshot snap;
	struct diag_stats diag = { 0 };
	char err[128];
	uint64_t t0 = 1000000000ULL;
	enum { N = 200 };
	struct bnm_raw_entry entries[N];

	for (size_t i = 0; i < N; i++) {
		char name[BNM_COMM_LEN];
		snprintf(name, sizeof(name), "p%03zu", i);
		entries[i] = make_entry(name, (uint64_t)i, (uint64_t)(N - i));
	}

	bnm_stats_init(&st);
	assert(bnm_stats_compute(&st, entries, N, &diag, t0, t0,
				 BNM_SORT_TOTAL, NULL, 10,
				 &snap, err, sizeof(err)) == BNM_STATS_OK);
	assert(snap.observed_names == N);
	assert(snap.row_count == 10);
	assert(st.count == N);
	bnm_snapshot_free(&snap);

	bnm_stats_destroy(&st);
}

int main(void)
{
	test_key_layout_has_no_pid();
	test_first_snapshot_and_rates();
	test_sorting_ties_and_filter_case();
	test_decrease_and_overflow_rejection();
	test_same_delta_ns_marks_rate_unavailable();
	test_many_names_table_growth();
	printf("test_stats: all tests passed\n");
	return 0;
}
