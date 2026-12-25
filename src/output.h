/**
 * @file output.h
 * @brief Terminal leaderboard and NDJSON snapshot rendering and escaping.
 */

#ifndef BEENETMETER_OUTPUT_H
#define BEENETMETER_OUTPUT_H

#include "stats.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/**
 * @brief Rendering context borrowing a caller-owned output stream.
 *
 * `stream` is not owned by this context and is never closed by
 * `bnm_output_finish()`. If `cursor_hidden` is true, `bnm_output_finish()`
 * emits the ANSI show-cursor sequence to restore terminal state.
 */
struct bnm_output_ctx {
	FILE *stream;         /**< Borrowed destination stream (must outlive ctx). */
	bool json;            /**< True for NDJSON output; false for terminal/plain text. */
	bool is_tty;          /**< True when `!json` and `stream` refers to a TTY. */
	bool cursor_hidden;   /**< True if cursor hide escape was written and needs restore. */
	uint32_t max_entries; /**< Configured map capacity for `[MAP FULL]` indicator. */
};

/**
 * @brief Initialize an output context and hide the TTY cursor if applicable.
 *
 * @param ctx         Non-NULL context to initialize.
 * @param stream      Non-NULL output stream (borrowed; caller retains ownership).
 * @param json        True for NDJSON mode; false for terminal/plain-text mode.
 * @param max_entries BPF map capacity shown when saturation occurs (0 disables banner).
 * @return 0 on success, -1 with `errno = EINVAL` if `ctx` or `stream` is NULL.
 */
int bnm_output_init(struct bnm_output_ctx *ctx, FILE *stream, bool json,
		    uint32_t max_entries);

/**
 * @brief Render and flush one snapshot to `ctx->stream`.
 *
 * @param ctx  Non-NULL initialized output context with non-NULL `stream`.
 * @param snap Non-NULL snapshot to render.
 * @return 0 on success, -1 on invalid arguments (`errno = EINVAL`) or I/O/escaping error.
 */
int bnm_output_render(struct bnm_output_ctx *ctx, const struct bnm_snapshot *snap);

/**
 * @brief Restore any terminal state modified by `bnm_output_init()`.
 *
 * Safe to call on a NULL context or repeatedly. Does not close `ctx->stream`.
 *
 * @param ctx Output context to finalize.
 */
void bnm_output_finish(struct bnm_output_ctx *ctx);

/**
 * @brief Format an unsigned byte count using IEC units (`B`..`TiB`).
 *
 * No-op if `buf` is NULL or `sz == 0`. Always NUL-terminates when `sz > 0`.
 *
 * @param bytes Raw byte count.
 * @param buf   Destination character buffer.
 * @param sz    Capacity of `buf` in bytes (32 bytes recommended).
 */
void bnm_format_bytes(uint64_t bytes, char *buf, size_t sz);

/**
 * @brief Format a transfer rate using IEC per-second units (`B/s`..`TiB/s`).
 *
 * Writes `"N/A"` when `!has_rate`, `bps` is non-finite, or `bps < 0`.
 * No-op if `buf` is NULL or `sz == 0`. Always NUL-terminates when `sz > 0`.
 *
 * @param has_rate True if `bps` represents a valid interval measurement.
 * @param bps      Bytes per second.
 * @param buf      Destination character buffer.
 * @param sz       Capacity of `buf` in bytes (32 bytes recommended).
 */
void bnm_format_rate(bool has_rate, double bps, char *buf, size_t sz);

/**
 * @brief Format elapsed milliseconds as `HH:MM:SS`.
 *
 * No-op if `buf` is NULL or `sz == 0`. Always NUL-terminates when `sz > 0`.
 *
 * @param elapsed_ms Elapsed monotonic duration in milliseconds.
 * @param buf        Destination character buffer.
 * @param sz         Capacity of `buf` in bytes (32 bytes recommended).
 */
void bnm_format_elapsed(uint64_t elapsed_ms, char *buf, size_t sz);

/**
 * @brief Escape `comm` bytes safely for terminal output (no control injection).
 *
 * Printable ASCII (`0x20..0x7e`) passes verbatim except `\` -> `\\`. Control
 * bytes and non-ASCII bytes are encoded as `\xHH`. Stops at the first NUL byte.
 *
 * @param comm Non-NULL 16-byte kernel process name buffer.
 * @param buf  Non-NULL destination buffer; worst-case required size is `BNM_COMM_LEN * 4 + 1`.
 * @param sz   Capacity of `buf` in bytes (must be > 0).
 * @return 0 on success; -1 with `errno = EINVAL` on NULL/`sz == 0`, or
 *         `errno = ENOBUFS` on truncation (`buf[0]` is set to `'\0'`).
 */
int bnm_escape_terminal_comm(const char comm[BNM_COMM_LEN], char *buf, size_t sz);

/**
 * @brief Escape `comm` bytes into RFC 8259 ASCII JSON string content (no outer quotes).
 *
 * Uses `\"`, `\\`, `\b`, `\f`, `\n`, `\r`, `\t`, and reversible Latin-1
 * `\u00XX` escapes for all other bytes `< 0x20` or `>= 0x7f`. Stops at the
 * first NUL byte so distinct keys never collide.
 *
 * @param comm Non-NULL 16-byte kernel process name buffer.
 * @param buf  Non-NULL destination buffer; worst-case required size is `BNM_COMM_LEN * 6 + 1`.
 * @param sz   Capacity of `buf` in bytes (must be > 0).
 * @return 0 on success; -1 with `errno = EINVAL` on NULL/`sz == 0`, or
 *         `errno = ENOBUFS` on truncation (`buf[0]` is set to `'\0'`).
 */
int bnm_escape_json_comm(const char comm[BNM_COMM_LEN], char *buf, size_t sz);

#endif /* BEENETMETER_OUTPUT_H */
