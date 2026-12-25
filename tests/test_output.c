/**
 * @file test_output.c
 * @brief Unit tests for BeeNetMeter formatting, escaping, rendering, and CLI parsing.
 */

#include "cli.h"
#include "output.h"
#include "stats.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_unit_formatting(void)
{
	char buf[64];

	bnm_format_bytes(0, buf, sizeof(buf));
	assert(strcmp(buf, "0 B") == 0);

	bnm_format_bytes(1023, buf, sizeof(buf));
	assert(strcmp(buf, "1023 B") == 0);

	bnm_format_bytes(1024, buf, sizeof(buf));
	assert(strcmp(buf, "1.00 KiB") == 0);

	bnm_format_bytes(1024ULL * 1024ULL * 126ULL, buf, sizeof(buf));
	assert(strcmp(buf, "126.00 MiB") == 0);

	bnm_format_bytes(1024ULL * 1024ULL * 1024ULL * 2ULL, buf, sizeof(buf));
	assert(strcmp(buf, "2.00 GiB") == 0);

	bnm_format_bytes(1024ULL * 1024ULL * 1024ULL * 1024ULL, buf, sizeof(buf));
	assert(strcmp(buf, "1.00 TiB") == 0);

	bnm_format_rate(false, 0.0, buf, sizeof(buf));
	assert(strcmp(buf, "N/A") == 0);

	bnm_format_rate(true, 0.0, buf, sizeof(buf));
	assert(strcmp(buf, "0 B/s") == 0);

	bnm_format_rate(true, 512.0, buf, sizeof(buf));
	assert(strcmp(buf, "512 B/s") == 0);

	bnm_format_rate(true, 2097152.0, buf, sizeof(buf));
	assert(strcmp(buf, "2.00 MiB/s") == 0);

	bnm_format_elapsed(222000ULL, buf, sizeof(buf));
	assert(strcmp(buf, "00:03:42") == 0);

	bnm_format_elapsed(3661000ULL, buf, sizeof(buf));
	assert(strcmp(buf, "01:01:01") == 0);
}

static void test_escaping(void)
{
	char comm[BNM_COMM_LEN];
	char term[BNM_COMM_LEN * 4 + 1];
	char json[BNM_COMM_LEN * 6 + 1];

	/* Escape sequence + quotes + backslash + invalid UTF-8 bytes */
	memset(comm, 0, sizeof(comm));
	const unsigned char raw[] = { 0x1b, '[', '3', '1', 'm', '"', '\\', '\n', 0xff, 0x80, 0x00 };
	memcpy(comm, raw, sizeof(raw));

	assert(bnm_escape_terminal_comm(comm, term, sizeof(term)) == 0);
	assert(strcmp(term, "\\x1b[31m\"\\\\\\x0a\\xff\\x80") == 0);
	assert(strchr(term, 0x1b) == NULL);

	assert(bnm_escape_json_comm(comm, json, sizeof(json)) == 0);
	assert(strcmp(json, "\\u001b[31m\\\"\\\\\\n\\u00ff\\u0080") == 0);
	/* Ensure output is strictly printable ASCII. */
	for (size_t i = 0; json[i] != '\0'; i++) {
		unsigned char c = (unsigned char)json[i];
		assert(c >= 0x20 && c <= 0x7e);
	}

	/* Verify EINVAL on NULL/zero-length and ENOBUFS on undersized buffer. */
	errno = 0;
	assert(bnm_escape_terminal_comm(NULL, term, sizeof(term)) == -1);
	assert(errno == EINVAL);
	errno = 0;
	assert(bnm_escape_terminal_comm(comm, term, 4) == -1);
	assert(errno == ENOBUFS && term[0] == '\0');
	errno = 0;
	assert(bnm_escape_json_comm(comm, json, 4) == -1);
	assert(errno == ENOBUFS && json[0] == '\0');
}

static void test_json_and_terminal_render(void)
{
	struct bnm_program_row rows[2];
	struct bnm_snapshot snap;
	struct bnm_output_ctx ctx;
	FILE *fp;
	char *data = NULL;
	size_t sz = 0;

	memset(rows, 0, sizeof(rows));
	memcpy(rows[0].comm, "a\"b\\c", 5);
	rows[0].tx_bytes = 10;
	rows[0].rx_bytes = 20;
	rows[0].total_bytes = 30;
	rows[0].has_rate = false;

	memcpy(rows[1].comm, "\x1b" "x", 2);
	rows[1].tx_bytes = 5;
	rows[1].rx_bytes = 15;
	rows[1].total_bytes = 20;
	rows[1].has_rate = false;

	memset(&snap, 0, sizeof(snap));
	snap.elapsed_ms = 1234;
	snap.has_interval = false;
	snap.total_tx_bytes = 15;
	snap.total_rx_bytes = 35;
	snap.observed_names = 2;
	snap.rows = rows;
	snap.row_count = 2;

	/* JSON output */
	fp = open_memstream(&data, &sz);
	assert(fp != NULL);
	memset(&ctx, 0, sizeof(ctx));
	ctx.stream = fp;
	ctx.json = true;
	ctx.is_tty = false;
	assert(bnm_output_render(&ctx, &snap) == 0);
	fclose(fp);

	assert(strstr(data, "\"interval_ms\":null") != NULL);
	assert(strstr(data, "\"tx_bytes_per_sec\":null") != NULL);
	assert(strstr(data, "\"comm\":\"a\\\"b\\\\c\"") != NULL);
	assert(strstr(data, "\"comm\":\"\\u001bx\"") != NULL);
	assert(strstr(data, "\"total_tx_bytes\":15") != NULL);
	assert(strstr(data, "\"total_rx_bytes\":35") != NULL);
	assert(strchr(data, 0x1b) == NULL);
	assert(data[sz - 1] == '\n');
	free(data);

	/* JSON output preserves full precision for integer rates like 2097152.0 */
	rows[0].has_rate = true;
	rows[0].tx_rate = 0.0;
	rows[0].rx_rate = 2097152.0;
	rows[1].has_rate = true;
	rows[1].tx_rate = 12.5;
	rows[1].rx_rate = 0.0;
	snap.has_interval = true;
	snap.interval_ms = 1000;
	data = NULL;
	sz = 0;
	fp = open_memstream(&data, &sz);
	assert(fp != NULL);
	ctx.stream = fp;
	ctx.json = true;
	assert(bnm_output_render(&ctx, &snap) == 0);
	fclose(fp);
	assert(strstr(data, "\"tx_bytes_per_sec\":0,\"rx_bytes_per_sec\":2097152") != NULL);
	assert(strstr(data, "\"tx_bytes_per_sec\":12.50,\"rx_bytes_per_sec\":0") != NULL);
	free(data);

	/* Non-TTY terminal output must contain zero ANSI escape characters */
	data = NULL;
	sz = 0;
	fp = open_memstream(&data, &sz);
	assert(fp != NULL);
	memset(&ctx, 0, sizeof(ctx));
	ctx.stream = fp;
	ctx.json = false;
	ctx.is_tty = false;
	ctx.max_entries = 16384;
	assert(bnm_output_render(&ctx, &snap) == 0);
	fclose(fp);

	assert(strstr(data, "BeeNetMeter v0.1.0 | TCP | Elapsed 00:00:01") != NULL);
	assert(strstr(data, "\\x1bx") != NULL);
	assert(strchr(data, 0x1b) == NULL);
	free(data);
}

static void test_cli_parsing(void)
{
	struct bnm_config cfg;
	char err[128];

	{
		char *argv[] = { "beenetmeter" };
		assert(bnm_cli_parse(1, argv, &cfg, err, sizeof(err)) == 0);
		assert(cfg.interval_ms == 1000);
		assert(cfg.top == 20);
		assert(cfg.sort == BNM_SORT_TOTAL);
		assert(cfg.name_filter == NULL);
		assert(cfg.duration_sec == 0);
		assert(!cfg.json);
	}
	{
		char *argv[] = {
			"beenetmeter", "--interval", "500", "--top", "0",
			"--sort", "rx", "--name", "firefox",
			"--duration", "10", "--json"
		};
		assert(bnm_cli_parse((int)(sizeof(argv) / sizeof(argv[0])),
				     argv, &cfg, err, sizeof(err)) == 0);
		assert(cfg.interval_ms == 500);
		assert(cfg.top == 0);
		assert(cfg.sort == BNM_SORT_RX);
		assert(strcmp(cfg.name_filter, "firefox") == 0);
		assert(cfg.duration_sec == 10);
		assert(cfg.json);
	}
	{
		char *argv[] = { "beenetmeter", "--help" };
		assert(bnm_cli_parse(2, argv, &cfg, err, sizeof(err)) == 0);
		assert(cfg.show_help);
	}
	{
		char *argv[] = { "beenetmeter", "--version" };
		assert(bnm_cli_parse(2, argv, &cfg, err, sizeof(err)) == 0);
		assert(cfg.show_version);
	}

	/* Boundary & invalid cases */
	{
		char *argv[] = { "beenetmeter", "--interval", "99" };
		assert(bnm_cli_parse(3, argv, &cfg, err, sizeof(err)) != 0);
	}
	{
		char *argv[] = { "beenetmeter", "--interval", "60001" };
		assert(bnm_cli_parse(3, argv, &cfg, err, sizeof(err)) != 0);
	}
	{
		char *argv[] = { "beenetmeter", "--interval", "abc" };
		assert(bnm_cli_parse(3, argv, &cfg, err, sizeof(err)) != 0);
	}
	{
		char *argv[] = { "beenetmeter", "--interval", "-500" };
		assert(bnm_cli_parse(3, argv, &cfg, err, sizeof(err)) != 0);
	}
	{
		char *argv[] = { "beenetmeter", "--top", "-1" };
		assert(bnm_cli_parse(3, argv, &cfg, err, sizeof(err)) != 0);
	}
	{
		char *argv[] = { "beenetmeter", "--sort", "pid" };
		assert(bnm_cli_parse(3, argv, &cfg, err, sizeof(err)) != 0);
	}
	{
		char *argv[] = { "beenetmeter", "--duration", "0" };
		assert(bnm_cli_parse(3, argv, &cfg, err, sizeof(err)) != 0);
	}
	{
		char *argv[] = { "beenetmeter", "--name", "" };
		assert(bnm_cli_parse(3, argv, &cfg, err, sizeof(err)) != 0);
	}
	{
		char *argv[] = { "beenetmeter", "--unknown" };
		assert(bnm_cli_parse(2, argv, &cfg, err, sizeof(err)) != 0);
	}
	{
		char *argv[] = { "beenetmeter", "extra" };
		assert(bnm_cli_parse(2, argv, &cfg, err, sizeof(err)) != 0);
	}
}

int main(void)
{
	test_unit_formatting();
	test_escaping();
	test_json_and_terminal_render();
	test_cli_parsing();
	printf("test_output: all tests passed\n");
	return 0;
}
