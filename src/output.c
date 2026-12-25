/**
 * @file output.c
 * @brief Implementation of BeeNetMeter terminal and NDJSON snapshot rendering.
 */

#include "output.h"

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <string.h>
#include <unistd.h>

static const char HEX_DIGITS[] = "0123456789abcdef";

void bnm_format_bytes(uint64_t bytes, char *buf, size_t sz)
{
	static const char *const units[] = { "B", "KiB", "MiB", "GiB", "TiB" };
	double scaled = (double)bytes;
	size_t unit_idx = 0;

	if (!buf || sz == 0)
		return;

	if (bytes < 1024ULL) {
		snprintf(buf, sz, "%" PRIu64 " B", bytes);
		return;
	}

	while (scaled >= 1024.0 && unit_idx < 4) {
		scaled /= 1024.0;
		unit_idx++;
	}

	snprintf(buf, sz, "%.2f %s", scaled, units[unit_idx]);
}

void bnm_format_rate(bool has_rate, double bps, char *buf, size_t sz)
{
	static const char *const units[] = { "B/s", "KiB/s", "MiB/s", "GiB/s", "TiB/s" };
	double scaled;
	size_t unit_idx = 0;

	if (!buf || sz == 0)
		return;

	if (!has_rate || !isfinite(bps) || bps < 0.0) {
		snprintf(buf, sz, "N/A");
		return;
	}

	if (bps == 0.0) {
		snprintf(buf, sz, "0 B/s");
		return;
	}

	if (bps < 1024.0) {
		double rounded = round(bps);

		if (fabs(bps - rounded) < 1e-6)
			snprintf(buf, sz, "%.0f B/s", rounded);
		else
			snprintf(buf, sz, "%.2f B/s", bps);
		return;
	}

	scaled = bps;
	while (scaled >= 1024.0 && unit_idx < 4) {
		scaled /= 1024.0;
		unit_idx++;
	}

	snprintf(buf, sz, "%.2f %s", scaled, units[unit_idx]);
}

void bnm_format_elapsed(uint64_t elapsed_ms, char *buf, size_t sz)
{
	uint64_t total_sec = elapsed_ms / 1000ULL;
	uint64_t hours = total_sec / 3600ULL;
	uint64_t mins = (total_sec % 3600ULL) / 60ULL;
	uint64_t secs = total_sec % 60ULL;

	if (!buf || sz == 0)
		return;

	snprintf(buf, sz, "%02" PRIu64 ":%02" PRIu64 ":%02" PRIu64,
		 hours, mins, secs);
}

int bnm_escape_terminal_comm(const char comm[BNM_COMM_LEN], char *buf, size_t sz)
{
	size_t pos = 0;

	if (!comm || !buf || sz == 0) {
		errno = EINVAL;
		return -1;
	}

	for (size_t i = 0; i < BNM_COMM_LEN; i++) {
		unsigned char ch = (unsigned char)comm[i];

		if (ch == '\0')
			break;

		if (ch == '\\') {
			if (pos + 2 >= sz) {
				buf[0] = '\0';
				errno = ENOBUFS;
				return -1;
			}
			buf[pos++] = '\\';
			buf[pos++] = '\\';
		} else if (ch >= 0x20 && ch <= 0x7e) {
			if (pos + 1 >= sz) {
				buf[0] = '\0';
				errno = ENOBUFS;
				return -1;
			}
			buf[pos++] = (char)ch;
		} else {
			if (pos + 4 >= sz) {
				buf[0] = '\0';
				errno = ENOBUFS;
				return -1;
			}
			buf[pos++] = '\\';
			buf[pos++] = 'x';
			buf[pos++] = HEX_DIGITS[(ch >> 4) & 0x0f];
			buf[pos++] = HEX_DIGITS[ch & 0x0f];
		}
	}

	buf[pos] = '\0';
	return 0;
}

int bnm_escape_json_comm(const char comm[BNM_COMM_LEN], char *buf, size_t sz)
{
	size_t pos = 0;

	if (!comm || !buf || sz == 0) {
		errno = EINVAL;
		return -1;
	}

	for (size_t i = 0; i < BNM_COMM_LEN; i++) {
		unsigned char ch = (unsigned char)comm[i];

		if (ch == '\0')
			break;

		if (ch == '"' || ch == '\\') {
			if (pos + 2 >= sz) {
				buf[0] = '\0';
				errno = ENOBUFS;
				return -1;
			}
			buf[pos++] = '\\';
			buf[pos++] = (char)ch;
		} else if (ch == '\b') {
			if (pos + 2 >= sz) {
				buf[0] = '\0';
				errno = ENOBUFS;
				return -1;
			}
			buf[pos++] = '\\';
			buf[pos++] = 'b';
		} else if (ch == '\f') {
			if (pos + 2 >= sz) {
				buf[0] = '\0';
				errno = ENOBUFS;
				return -1;
			}
			buf[pos++] = '\\';
			buf[pos++] = 'f';
		} else if (ch == '\n') {
			if (pos + 2 >= sz) {
				buf[0] = '\0';
				errno = ENOBUFS;
				return -1;
			}
			buf[pos++] = '\\';
			buf[pos++] = 'n';
		} else if (ch == '\r') {
			if (pos + 2 >= sz) {
				buf[0] = '\0';
				errno = ENOBUFS;
				return -1;
			}
			buf[pos++] = '\\';
			buf[pos++] = 'r';
		} else if (ch == '\t') {
			if (pos + 2 >= sz) {
				buf[0] = '\0';
				errno = ENOBUFS;
				return -1;
			}
			buf[pos++] = '\\';
			buf[pos++] = 't';
		} else if (ch >= 0x20 && ch <= 0x7e) {
			if (pos + 1 >= sz) {
				buf[0] = '\0';
				errno = ENOBUFS;
				return -1;
			}
			buf[pos++] = (char)ch;
		} else {
			if (pos + 6 >= sz) {
				buf[0] = '\0';
				errno = ENOBUFS;
				return -1;
			}
			buf[pos++] = '\\';
			buf[pos++] = 'u';
			buf[pos++] = '0';
			buf[pos++] = '0';
			buf[pos++] = HEX_DIGITS[(ch >> 4) & 0x0f];
			buf[pos++] = HEX_DIGITS[ch & 0x0f];
		}
	}

	buf[pos] = '\0';
	return 0;
}

/**
 * @brief Write a finite non-negative rate as a JSON number.
 *
 * Prints integer rates below `1e15` without decimal/scientific notation
 * (e.g., `2097152`) and fractional rates with two decimal places.
 */
static int write_json_rate(FILE *out, double rate)
{
	if (!isfinite(rate) || rate < 0.0) {
		errno = EINVAL;
		return -1;
	}
	if (fabs(rate - round(rate)) < 1e-6 && rate < 1e15)
		return (fprintf(out, "%.0f", round(rate)) < 0) ? -1 : 0;
	return (fprintf(out, "%.2f", rate) < 0) ? -1 : 0;
}

/**
 * @brief Emit one complete flushed NDJSON line representing `snap`.
 */
static int render_json(struct bnm_output_ctx *ctx, const struct bnm_snapshot *snap)
{
	FILE *out = ctx->stream;
	char escaped[BNM_COMM_LEN * 6 + 1];

	if (fprintf(out, "{\"elapsed_ms\":%" PRIu64 ",\"interval_ms\":", snap->elapsed_ms) < 0)
		return -1;

	if (snap->has_interval) {
		if (fprintf(out, "%" PRIu64, snap->interval_ms) < 0)
			return -1;
	} else {
		if (fputs("null", out) == EOF)
			return -1;
	}

	if (fprintf(out,
		    ",\"total_tx_bytes\":%" PRIu64
		    ",\"total_rx_bytes\":%" PRIu64
		    ",\"observed_names\":%zu"
		    ",\"accounting_failures\":%" PRIu64
		    ",\"dropped_bytes\":%" PRIu64
		    ",\"programs\":[",
		    snap->total_tx_bytes,
		    snap->total_rx_bytes,
		    snap->observed_names,
		    (uint64_t)snap->diag.accounting_failures,
		    (uint64_t)snap->diag.dropped_bytes) < 0) {
		return -1;
	}

	for (size_t i = 0; i < snap->row_count; i++) {
		const struct bnm_program_row *row = &snap->rows[i];

		if (i > 0 && fputc(',', out) == EOF)
			return -1;

		if (bnm_escape_json_comm(row->comm, escaped, sizeof(escaped)) != 0)
			return -1;

		if (fprintf(out,
			    "{\"comm\":\"%s\",\"tx_bytes\":%" PRIu64
			    ",\"rx_bytes\":%" PRIu64 ",\"tx_bytes_per_sec\":",
			    escaped, row->tx_bytes, row->rx_bytes) < 0) {
			return -1;
		}

		if (row->has_rate) {
			if (write_json_rate(out, row->tx_rate) != 0 ||
			    fputs(",\"rx_bytes_per_sec\":", out) == EOF ||
			    write_json_rate(out, row->rx_rate) != 0 ||
			    fputc('}', out) == EOF)
				return -1;
		} else {
			if (fputs("null,\"rx_bytes_per_sec\":null}", out) == EOF)
				return -1;
		}
	}

	if (fputs("]}\n", out) == EOF)
		return -1;

	if (ferror(out) || fflush(out) != 0)
		return -1;

	return 0;
}

/**
 * @brief Render the leaderboard using ANSI refresh on TTYs or plain text otherwise.
 */
static int render_terminal(struct bnm_output_ctx *ctx, const struct bnm_snapshot *snap)
{
	FILE *out = ctx->stream;
	char elapsed_buf[32];
	char tot_rx_buf[32];
	char tot_tx_buf[32];
	char rx_buf[32];
	char tx_buf[32];
	char total_buf[32];
	char rxs_buf[32];
	char txs_buf[32];
	char name_buf[BNM_COMM_LEN * 4 + 1];

	bnm_format_elapsed(snap->elapsed_ms, elapsed_buf, sizeof(elapsed_buf));
	bnm_format_bytes(snap->total_rx_bytes, tot_rx_buf, sizeof(tot_rx_buf));
	bnm_format_bytes(snap->total_tx_bytes, tot_tx_buf, sizeof(tot_tx_buf));

	if (ctx->is_tty) {
		if (fputs("\033[H\033[2J", out) == EOF)
			return -1;
	}

	if (fprintf(out,
		    "BeeNetMeter v%s | TCP | Elapsed %s\n"
		    "Total RX: %s  Total TX: %s\n"
		    "Names: %zu | Accounting failures: %" PRIu64,
		    BNM_VERSION, elapsed_buf,
		    tot_rx_buf, tot_tx_buf,
		    snap->observed_names,
		    (uint64_t)snap->diag.accounting_failures) < 0) {
		return -1;
	}

	if (snap->diag.dropped_bytes > 0) {
		if (fprintf(out, " (dropped: %" PRIu64 " B)",
			    (uint64_t)snap->diag.dropped_bytes) < 0)
			return -1;
	}

	if (ctx->max_entries > 0 && snap->observed_names >= ctx->max_entries) {
		if (fprintf(out, " [MAP FULL: %u/%u]",
			    (unsigned int)snap->observed_names,
			    ctx->max_entries) < 0)
			return -1;
	}

	if (fputs("\n\n", out) == EOF)
		return -1;

	if (fprintf(out, "%-16s %11s %11s %11s %12s %12s\n",
		    "NAME", "RX", "TX", "TOTAL", "RX/s", "TX/s") < 0) {
		return -1;
	}

	for (size_t i = 0; i < snap->row_count; i++) {
		const struct bnm_program_row *row = &snap->rows[i];

		if (bnm_escape_terminal_comm(row->comm, name_buf, sizeof(name_buf)) != 0)
			return -1;

		bnm_format_bytes(row->rx_bytes, rx_buf, sizeof(rx_buf));
		bnm_format_bytes(row->tx_bytes, tx_buf, sizeof(tx_buf));
		bnm_format_bytes(row->total_bytes, total_buf, sizeof(total_buf));
		bnm_format_rate(row->has_rate, row->rx_rate, rxs_buf, sizeof(rxs_buf));
		bnm_format_rate(row->has_rate, row->tx_rate, txs_buf, sizeof(txs_buf));

		if (fprintf(out, "%-16s %11s %11s %11s %12s %12s\n",
			    name_buf, rx_buf, tx_buf, total_buf, rxs_buf, txs_buf) < 0) {
			return -1;
		}
	}

	if (ctx->is_tty) {
		if (fputs("\nCtrl+C to quit\n", out) == EOF)
			return -1;
	} else {
		if (fputc('\n', out) == EOF)
			return -1;
	}

	if (ferror(out) || fflush(out) != 0)
		return -1;

	return 0;
}

int bnm_output_init(struct bnm_output_ctx *ctx, FILE *stream, bool json,
		    uint32_t max_entries)
{
	int fd;

	if (!ctx || !stream) {
		errno = EINVAL;
		return -1;
	}

	memset(ctx, 0, sizeof(*ctx));
	ctx->stream = stream;
	ctx->json = json;
	ctx->max_entries = max_entries;

	if (!json) {
		fd = fileno(stream);
		ctx->is_tty = (fd >= 0 && isatty(fd) == 1);
		if (ctx->is_tty) {
			if (fputs("\033[?25l", stream) != EOF && fflush(stream) == 0)
				ctx->cursor_hidden = true;
		}
	}

	return 0;
}

int bnm_output_render(struct bnm_output_ctx *ctx, const struct bnm_snapshot *snap)
{
	if (!ctx || !ctx->stream || !snap) {
		errno = EINVAL;
		return -1;
	}

	if (ctx->json)
		return render_json(ctx, snap);
	return render_terminal(ctx, snap);
}

void bnm_output_finish(struct bnm_output_ctx *ctx)
{
	if (!ctx)
		return;

	if (ctx->cursor_hidden && ctx->stream) {
		fputs("\033[?25h", ctx->stream);
		fflush(ctx->stream);
		ctx->cursor_hidden = false;
	}
}
