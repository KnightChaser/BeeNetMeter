/**
 * @file cli.h
 * @brief Command-line configuration parsing and help/version output.
 */

#ifndef BEENETMETER_CLI_H
#define BEENETMETER_CLI_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

/** @brief Leaderboard sort metric selected by `--sort`. */
enum bnm_sort_field {
	BNM_SORT_TOTAL = 0, /**< Sort descending by cumulative TX + RX bytes. */
	BNM_SORT_TX = 1,    /**< Sort descending by cumulative TX bytes. */
	BNM_SORT_RX = 2,    /**< Sort descending by cumulative RX bytes. */
	BNM_SORT_RATE = 3,  /**< Sort descending by total bytes/s (N/A last). */
};

/**
 * @brief Validated runtime configuration produced by `bnm_cli_parse()`.
 */
struct bnm_config {
	uint32_t interval_ms;     /**< Refresh interval in ms (100..60000). */
	uint64_t top;             /**< Max displayed rows; 0 means unlimited. */
	enum bnm_sort_field sort; /**< Primary descending sort metric. */
	const char *name_filter;  /**< Optional exact filter; borrows from `argv`. */
	uint64_t duration_sec;    /**< Session duration in seconds; 0 = unlimited. */
	bool json;                /**< Emit NDJSON snapshots instead of terminal UI. */
	bool show_help;           /**< Print usage text and exit 0. */
	bool show_version;        /**< Print version string and exit 0. */
};

/**
 * @brief Initialize `cfg` with specification defaults.
 *
 * No-op if `cfg` is NULL.
 *
 * @param cfg Configuration struct to populate.
 */
void bnm_cli_default_config(struct bnm_config *cfg);

/**
 * @brief Parse and validate command-line options before loading BPF.
 *
 * Uses `getopt_long()` and resets global `optind`/`opterr`, so callers must
 * invoke this function from a single thread. `cfg->name_filter` borrows a
 * pointer directly from `argv` and must not be freed by the caller.
 *
 * @param argc      Argument count.
 * @param argv      Argument vector; must be non-NULL when `argc > 0`.
 * @param cfg       Non-NULL output configuration struct (always reset to defaults).
 * @param errbuf    Optional buffer receiving a NUL-terminated error message on failure.
 * @param errbuf_sz Capacity of `errbuf` in bytes; ignored if `errbuf` is NULL.
 * @return 0 on success (including `--help`/`--version`), -1 on invalid input.
 */
int bnm_cli_parse(int argc, char *const argv[], struct bnm_config *cfg,
		  char *errbuf, size_t errbuf_sz);

/**
 * @brief Write CLI usage instructions to `out`.
 *
 * No-op if `out` is NULL. Does not close `out`.
 *
 * @param out      Destination stream.
 * @param progname Program invocation name; defaults to `"beenetmeter"` if NULL/empty.
 */
void bnm_cli_usage(FILE *out, const char *progname);

/**
 * @brief Write the version string (`BeeNetMeter v<version>`) to `out`.
 *
 * No-op if `out` is NULL. Does not close `out`.
 *
 * @param out Destination stream.
 */
void bnm_cli_version(FILE *out);

#endif /* BEENETMETER_CLI_H */
