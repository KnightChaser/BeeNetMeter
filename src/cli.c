/**
 * @file cli.c
 * @brief Implementation of BeeNetMeter CLI option parsing and validation.
 */

#include "cli.h"
#include "common.h"

#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#define BNM_INTERVAL_MIN_MS 100
#define BNM_INTERVAL_MAX_MS 60000
#define BNM_INTERVAL_DEFAULT_MS 1000
#define BNM_TOP_DEFAULT 20

enum {
	OPT_INTERVAL = 1000,
	OPT_TOP,
	OPT_SORT,
	OPT_NAME,
	OPT_DURATION,
	OPT_JSON,
	OPT_HELP,
	OPT_VERSION,
};

/**
 * @brief Write a formatted diagnostic into an optional caller buffer.
 *
 * Safe when `errbuf` is NULL or `errbuf_sz == 0`; truncates cleanly and
 * preserves NUL termination via `vsnprintf()`.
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
 * @brief Parse a strict unsigned base-10 integer with no sign or whitespace.
 *
 * Resets `errno` before calling `strtoull()` and rejects overflow, trailing
 * characters, leading whitespace, and `+`/`-` prefixes.
 *
 * @param str Input NUL-terminated string (may be NULL).
 * @param out Non-NULL destination for the parsed value on success.
 * @return 0 on success, -1 on invalid input or overflow.
 */
static int parse_u64_strict(const char *str, uint64_t *out)
{
	char *end = NULL;
	unsigned long long parsed;

	if (!str || !out || str[0] == '\0' || str[0] == '+' || str[0] == '-')
		return -1;

	/* Reject leading whitespace to enforce strict integer syntax. */
	if (str[0] == ' ' || str[0] == '\t' || str[0] == '\n' || str[0] == '\r')
		return -1;

	errno = 0;
	parsed = strtoull(str, &end, 10);
	if (errno != 0 || !end || *end != '\0')
		return -1;

	*out = (uint64_t)parsed;
	return 0;
}

void bnm_cli_default_config(struct bnm_config *cfg)
{
	if (!cfg)
		return;

	memset(cfg, 0, sizeof(*cfg));
	cfg->interval_ms = BNM_INTERVAL_DEFAULT_MS;
	cfg->top = BNM_TOP_DEFAULT;
	cfg->sort = BNM_SORT_TOTAL;
}

int bnm_cli_parse(int argc, char *const argv[], struct bnm_config *cfg,
		  char *errbuf, size_t errbuf_sz)
{
	static const struct option long_opts[] = {
		{ "interval", required_argument, NULL, OPT_INTERVAL },
		{ "top", required_argument, NULL, OPT_TOP },
		{ "sort", required_argument, NULL, OPT_SORT },
		{ "name", required_argument, NULL, OPT_NAME },
		{ "duration", required_argument, NULL, OPT_DURATION },
		{ "json", no_argument, NULL, OPT_JSON },
		{ "help", no_argument, NULL, OPT_HELP },
		{ "version", no_argument, NULL, OPT_VERSION },
		{ NULL, 0, NULL, 0 },
	};
	int opt;
	uint64_t parsed;

	if (!cfg || (argc > 0 && !argv)) {
		set_err(errbuf, errbuf_sz, "invalid NULL argument to CLI parser");
		return -1;
	}

	bnm_cli_default_config(cfg);
	if (errbuf && errbuf_sz > 0)
		errbuf[0] = '\0';

	optind = 1;
	opterr = 0;

	while ((opt = getopt_long(argc, argv, "", long_opts, NULL)) != -1) {
		switch (opt) {
		case OPT_INTERVAL:
			if (parse_u64_strict(optarg, &parsed) != 0 ||
			    parsed < BNM_INTERVAL_MIN_MS ||
			    parsed > BNM_INTERVAL_MAX_MS) {
				set_err(errbuf, errbuf_sz,
					"invalid --interval '%s': expected integer in %d..%d ms",
					optarg ? optarg : "",
					BNM_INTERVAL_MIN_MS,
					BNM_INTERVAL_MAX_MS);
				return -1;
			}
			cfg->interval_ms = (uint32_t)parsed;
			break;

		case OPT_TOP:
			if (parse_u64_strict(optarg, &parsed) != 0) {
				set_err(errbuf, errbuf_sz,
					"invalid --top '%s': expected non-negative integer",
					optarg ? optarg : "");
				return -1;
			}
			cfg->top = parsed;
			break;

		case OPT_SORT:
			if (strcmp(optarg, "total") == 0) {
				cfg->sort = BNM_SORT_TOTAL;
			} else if (strcmp(optarg, "tx") == 0) {
				cfg->sort = BNM_SORT_TX;
			} else if (strcmp(optarg, "rx") == 0) {
				cfg->sort = BNM_SORT_RX;
			} else if (strcmp(optarg, "rate") == 0) {
				cfg->sort = BNM_SORT_RATE;
			} else {
				set_err(errbuf, errbuf_sz,
					"invalid --sort '%s': expected one of total, tx, rx, rate",
					optarg ? optarg : "");
				return -1;
			}
			break;

		case OPT_NAME:
			if (!optarg || optarg[0] == '\0') {
				set_err(errbuf, errbuf_sz,
					"invalid --name: must not be empty");
				return -1;
			}
			cfg->name_filter = optarg;
			break;

		case OPT_DURATION:
			if (parse_u64_strict(optarg, &parsed) != 0 || parsed == 0 ||
			    parsed > (uint64_t)(INT64_MAX / 1000000000LL)) {
				set_err(errbuf, errbuf_sz,
					"invalid --duration '%s': expected positive integer seconds",
					optarg ? optarg : "");
				return -1;
			}
			cfg->duration_sec = parsed;
			break;

		case OPT_JSON:
			cfg->json = true;
			break;

		case OPT_HELP:
			cfg->show_help = true;
			return 0;

		case OPT_VERSION:
			cfg->show_version = true;
			return 0;

		case '?':
		default:
			if (optopt != 0) {
				set_err(errbuf, errbuf_sz, "unknown or invalid option");
			} else if (optind > 1 && optind <= argc) {
				set_err(errbuf, errbuf_sz,
					"invalid option or missing argument near '%s'",
					argv[optind - 1]);
			} else {
				set_err(errbuf, errbuf_sz, "invalid option");
			}
			return -1;
		}
	}

	if (optind < argc) {
		set_err(errbuf, errbuf_sz, "unexpected positional argument '%s'",
			argv[optind]);
		return -1;
	}

	return 0;
}

void bnm_cli_usage(FILE *out, const char *progname)
{
	const char *name = (progname && progname[0] != '\0') ? progname : "beenetmeter";

	if (!out)
		return;

	fprintf(out,
		"Usage: %s [OPTIONS]\n"
		"\n"
		"Lightweight passive system-wide TCP socket I/O monitor using eBPF.\n"
		"\n"
		"Options:\n"
		"  --interval <ms>    Refresh interval in milliseconds (100-60000, default: 1000)\n"
		"  --top <n>          Maximum displayed rows; 0 means all (default: 20)\n"
		"  --sort <field>     Sort field: total, tx, rx, rate (default: total)\n"
		"  --name <comm>      Exact case-sensitive process name filter\n"
		"  --duration <sec>   Positive integer session duration in seconds\n"
		"  --json             Emit NDJSON snapshots instead of terminal output\n"
		"  --help             Show this help message and exit\n"
		"  --version          Show version information and exit\n",
		name);
}

void bnm_cli_version(FILE *out)
{
	if (!out)
		return;

	fprintf(out, "BeeNetMeter v%s\n", BNM_VERSION);
}
