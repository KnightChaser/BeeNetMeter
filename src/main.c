/**
 * @file main.c
 * @brief BeeNetMeter CLI entry point, signal handling, and snapshot loop.
 */

#include "cli.h"
#include "monitor.h"
#include "output.h"
#include "stats.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum {
	SIG_PIPE_READ = 0,
	SIG_PIPE_WRITE = 1,
};

/** @brief Non-blocking self-pipe waking `poll()` on `SIGINT`/`SIGTERM`. */
static int g_sig_pipe[2] = { -1, -1 };

/**
 * @brief Async-signal-safe handler notifying the main loop via self-pipe.
 *
 * Preserves `errno` and writes one byte without blocking. All teardown runs
 * safely outside signal context.
 */
static void signal_handler(int signo)
{
	int saved = errno;
	unsigned char byte = (unsigned char)(signo & 0xff);

	if (g_sig_pipe[SIG_PIPE_WRITE] >= 0) {
		ssize_t n = write(g_sig_pipe[SIG_PIPE_WRITE], &byte, 1);
		(void)n;
	}
	errno = saved;
}

/**
 * @brief Create the non-blocking, close-on-exec self-pipe and register `SIGINT`/`SIGTERM`.
 *
 * @return 0 on success, -1 on failure (with `g_sig_pipe` cleaned up and `errno` set).
 */
static int setup_signals(void)
{
	struct sigaction sa;

	if (pipe(g_sig_pipe) != 0)
		return -1;

	for (int i = 0; i < 2; i++) {
		int flags = fcntl(g_sig_pipe[i], F_GETFL);
		if (flags >= 0)
			fcntl(g_sig_pipe[i], F_SETFL, flags | O_NONBLOCK);
		flags = fcntl(g_sig_pipe[i], F_GETFD);
		if (flags >= 0)
			fcntl(g_sig_pipe[i], F_SETFD, flags | FD_CLOEXEC);
	}

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = signal_handler;
	sigemptyset(&sa.sa_mask);

	if (sigaction(SIGINT, &sa, NULL) != 0 ||
	    sigaction(SIGTERM, &sa, NULL) != 0) {
		int saved = errno;

		close(g_sig_pipe[SIG_PIPE_READ]);
		close(g_sig_pipe[SIG_PIPE_WRITE]);
		g_sig_pipe[SIG_PIPE_READ] = -1;
		g_sig_pipe[SIG_PIPE_WRITE] = -1;
		errno = saved;
		return -1;
	}

	return 0;
}

/**
 * @brief Close both ends of the signal notification self-pipe.
 */
static void teardown_signals(void)
{
	if (g_sig_pipe[SIG_PIPE_READ] >= 0) {
		close(g_sig_pipe[SIG_PIPE_READ]);
		g_sig_pipe[SIG_PIPE_READ] = -1;
	}
	if (g_sig_pipe[SIG_PIPE_WRITE] >= 0) {
		close(g_sig_pipe[SIG_PIPE_WRITE]);
		g_sig_pipe[SIG_PIPE_WRITE] = -1;
	}
}

/**
 * @brief Read current `CLOCK_MONOTONIC` timestamp in nanoseconds.
 *
 * @param out Non-NULL output destination.
 * @return 0 on success, -1 on `clock_gettime()` failure (`errno` set).
 */
static int monotonic_ns(uint64_t *out)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return -1;

	*out = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
	return 0;
}

/**
 * @brief Read BPF maps, compute stats, warn on new accounting loss, and render.
 *
 * Frees the temporary `bnm_snapshot` row buffer before returning.
 *
 * @return 0 on success, -1 on fatal clock, map, stats, or output error.
 */
static int take_and_render_snapshot(struct bnm_monitor *mon,
				    struct bnm_stats_state *stats,
				    struct bnm_output_ctx *out,
				    const struct bnm_config *cfg,
				    uint64_t start_ns,
				    uint64_t *last_failures,
				    struct diag_stats *last_diag)
{
	const struct bnm_raw_entry *entries = NULL;
	size_t count = 0;
	struct diag_stats diag;
	struct bnm_snapshot snap;
	char errbuf[256];
	uint64_t now_ns = 0;
	int rc;

	if (monotonic_ns(&now_ns) != 0) {
		fprintf(stderr, "beenetmeter: clock_gettime(CLOCK_MONOTONIC) failed: %s\n",
			strerror(errno));
		return -1;
	}

	if (bnm_monitor_read(mon, &entries, &count, &diag) != 0)
		return -1;

	rc = bnm_stats_compute(stats, entries, count, &diag, start_ns, now_ns,
			       cfg->sort, cfg->name_filter, cfg->top,
			       &snap, errbuf, sizeof(errbuf));
	if (rc != BNM_STATS_OK) {
		fprintf(stderr, "beenetmeter: snapshot error: %s\n", errbuf);
		return -1;
	}

	if (diag.accounting_failures > *last_failures) {
		fprintf(stderr,
			"beenetmeter: WARNING: accounting loss detected "
			"(failures=%" PRIu64 ", dropped_bytes=%" PRIu64
			", name_read_failures=%" PRIu64
			", map_full_failures=%" PRIu64
			", other_map_failures=%" PRIu64 ")\n",
			(uint64_t)diag.accounting_failures,
			(uint64_t)diag.dropped_bytes,
			(uint64_t)diag.name_read_failures,
			(uint64_t)diag.map_full_failures,
			(uint64_t)diag.other_map_failures);
		fflush(stderr);
		*last_failures = (uint64_t)diag.accounting_failures;
	}
	*last_diag = diag;

	rc = bnm_output_render(out, &snap);
	bnm_snapshot_free(&snap);
	if (rc != 0) {
		fprintf(stderr, "beenetmeter: failed to write output snapshot\n");
		return -1;
	}

	return 0;
}

/**
 * @brief Program entry point.
 *
 * Parses CLI options before loading BPF, emits readiness on stderr after both
 * hooks attach and collection is enabled, loops via `poll()` until signal or
 * duration expiry, detaches before the final snapshot, and exits nonzero on
 * invalid arguments (2), fatal runtime error (1), or degraded accounting (1).
 */
int main(int argc, char *argv[])
{
	struct bnm_config cfg;
	struct bnm_monitor mon;
	struct bnm_stats_state stats;
	struct bnm_output_ctx out;
	struct diag_stats last_diag;
	char errbuf[256];
	uint32_t max_entries = 0;
	uint64_t start_ns = 0;
	uint64_t deadline_ns = 0;
	uint64_t next_ns = 0;
	uint64_t interval_ns;
	uint64_t last_failures = 0;
	bool fatal_err = false;
	bool stop = false;
	int exit_code = 0;

	if (bnm_cli_parse(argc, argv, &cfg, errbuf, sizeof(errbuf)) != 0) {
		fprintf(stderr, "beenetmeter: %s\n", errbuf);
		fprintf(stderr, "Run with --help for usage information.\n");
		return 2;
	}

	if (cfg.show_help) {
		bnm_cli_usage(stdout, argv[0]);
		return 0;
	}

	if (cfg.show_version) {
		bnm_cli_version(stdout);
		return 0;
	}

	/* Ignore SIGPIPE so closed stdout produces a clean write error. */
	signal(SIGPIPE, SIG_IGN);

	if (setup_signals() != 0) {
		fprintf(stderr, "beenetmeter: failed to install signal handlers: %s\n",
			strerror(errno));
		return 1;
	}

	memset(&last_diag, 0, sizeof(last_diag));
	bnm_stats_init(&stats);

	if (bnm_monitor_start(&mon, &max_entries) != 0) {
		bnm_stats_destroy(&stats);
		teardown_signals();
		return 1;
	}

	if (monotonic_ns(&start_ns) != 0) {
		fprintf(stderr, "beenetmeter: clock_gettime(CLOCK_MONOTONIC) failed: %s\n",
			strerror(errno));
		bnm_monitor_destroy(&mon);
		bnm_stats_destroy(&stats);
		teardown_signals();
		return 1;
	}

	if (bnm_output_init(&out, stdout, cfg.json, max_entries) != 0) {
		fprintf(stderr, "beenetmeter: failed to initialize output\n");
		bnm_monitor_destroy(&mon);
		bnm_stats_destroy(&stats);
		teardown_signals();
		return 1;
	}

	fprintf(stderr,
		"beenetmeter: ready (hooks attached: fexit/tcp_sendmsg, fexit/tcp_recvmsg; max_entries=%u)\n",
		max_entries);
	fflush(stderr);

	interval_ns = (uint64_t)cfg.interval_ms * 1000000ULL;
	if (cfg.duration_sec > 0)
		deadline_ns = start_ns + cfg.duration_sec * 1000000000ULL;
	next_ns = start_ns + interval_ns;

	if (take_and_render_snapshot(&mon, &stats, &out, &cfg, start_ns,
				     &last_failures, &last_diag) != 0) {
		fatal_err = true;
		stop = true;
	}

	while (!stop) {
		uint64_t now_ns = 0;
		uint64_t wake_ns;
		int timeout_ms;
		struct pollfd poll_fd;
		int poll_rc;

		if (monotonic_ns(&now_ns) != 0) {
			fatal_err = true;
			break;
		}

		if (deadline_ns > 0 && now_ns >= deadline_ns)
			break;

		wake_ns = next_ns;
		if (deadline_ns > 0 && deadline_ns < wake_ns)
			wake_ns = deadline_ns;

		if (wake_ns <= now_ns) {
			timeout_ms = 0;
		} else {
			uint64_t wait_ms = (wake_ns - now_ns + 999999ULL) / 1000000ULL;
			timeout_ms = (wait_ms > (uint64_t)INT32_MAX) ? INT32_MAX : (int)wait_ms;
		}

		poll_fd.fd = g_sig_pipe[SIG_PIPE_READ];
		poll_fd.events = POLLIN;
		poll_fd.revents = 0;

		poll_rc = poll(&poll_fd, 1, timeout_ms);
		if (poll_rc < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "beenetmeter: poll failed: %s\n", strerror(errno));
			fatal_err = true;
			break;
		}

		if (poll_rc > 0 && (poll_fd.revents & POLLIN)) {
			unsigned char discard[64];
			while (read(g_sig_pipe[SIG_PIPE_READ], discard, sizeof(discard)) > 0) {
			}
			break;
		}

		if (monotonic_ns(&now_ns) != 0) {
			fatal_err = true;
			break;
		}

		if (deadline_ns > 0 && now_ns >= deadline_ns)
			break;

		if (now_ns >= next_ns) {
			if (take_and_render_snapshot(&mon, &stats, &out, &cfg, start_ns,
						     &last_failures, &last_diag) != 0) {
				fatal_err = true;
				break;
			}
			next_ns = now_ns + interval_ns;
		}
	}

	/* Stop collection and detach hooks before reading the final snapshot. */
	bnm_monitor_stop_and_detach(&mon);

	if (!fatal_err) {
		if (take_and_render_snapshot(&mon, &stats, &out, &cfg, start_ns,
					     &last_failures, &last_diag) != 0) {
			fatal_err = true;
		}
	}

	if (last_diag.accounting_failures > 0) {
		fprintf(stderr,
			"beenetmeter: degraded session finished with %" PRIu64
			" accounting failures (%" PRIu64 " dropped bytes)\n",
			(uint64_t)last_diag.accounting_failures,
			(uint64_t)last_diag.dropped_bytes);
		exit_code = 1;
	}

	if (fatal_err)
		exit_code = 1;

	bnm_output_finish(&out);
	bnm_monitor_destroy(&mon);
	bnm_stats_destroy(&stats);
	teardown_signals();

	return exit_code;
}
