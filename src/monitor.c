/**
 * @file monitor.c
 * @brief Implementation of libbpf skeleton loading, attachment, and map reading.
 */

#include "monitor.h"
#include "beenetmeter.skel.h"

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool g_libbpf_debug = false;

/**
 * @brief Forward libbpf warnings/errors to stderr; suppress info/debug unless `BNM_DEBUG=1`.
 */
static int libbpf_print_cb(enum libbpf_print_level level, const char *fmt, va_list args)
{
	if (!g_libbpf_debug && level == LIBBPF_DEBUG)
		return 0;
	if (!g_libbpf_debug && level == LIBBPF_INFO)
		return 0;

	return vfprintf(stderr, fmt, args);
}

/**
 * @brief Parse `BNM_TEST_MAX_ENTRIES` as a positive 32-bit unsigned integer.
 *
 * @param str Input string (may be NULL).
 * @param out Non-NULL output destination.
 * @return 0 on success, -1 on invalid syntax, zero, or overflow.
 */
static int parse_test_max_entries(const char *str, uint32_t *out)
{
	char *end = NULL;
	unsigned long parsed;

	if (!str || !out || str[0] == '\0' || str[0] == '+' || str[0] == '-')
		return -1;

	errno = 0;
	parsed = strtoul(str, &end, 10);
	if (errno != 0 || !end || *end != '\0' || parsed == 0 || parsed > UINT32_MAX)
		return -1;

	*out = (uint32_t)parsed;
	return 0;
}

/**
 * @brief Grow `mon->buf` geometrically so it can hold at least `needed` entries.
 *
 * @param mon    Non-NULL monitor object.
 * @param needed Required entry capacity.
 * @return 0 on success, `-ENOMEM` on arithmetic overflow or allocation failure.
 */
static int ensure_buf(struct bnm_monitor *mon, size_t needed)
{
	struct bnm_raw_entry *new_buf;
	size_t new_cap;

	if (needed <= mon->buf_cap)
		return 0;

	new_cap = mon->buf_cap ? mon->buf_cap : 64;
	while (new_cap < needed) {
		if (new_cap > SIZE_MAX / 2)
			return -ENOMEM;
		new_cap *= 2;
	}

	if (new_cap > SIZE_MAX / sizeof(*new_buf))
		return -ENOMEM;

	new_buf = realloc(mon->buf, new_cap * sizeof(*new_buf));
	if (!new_buf)
		return -ENOMEM;

	mon->buf = new_buf;
	mon->buf_cap = new_cap;
	return 0;
}

int bnm_monitor_start(struct bnm_monitor *mon, uint32_t *max_entries_out)
{
	const char *env_debug = getenv("BNM_DEBUG");
	const char *env_max = getenv("BNM_TEST_MAX_ENTRIES");
	const char *env_fail_second = getenv("BNM_TEST_FAIL_SECOND_ATTACH");
	int err;

	if (!mon) {
		errno = EINVAL;
		return -1;
	}

	memset(mon, 0, sizeof(*mon));
	g_libbpf_debug = (env_debug && strcmp(env_debug, "1") == 0);
	libbpf_set_print(libbpf_print_cb);

	mon->skel = beenetmeter_bpf__open();
	if (!mon->skel) {
		int saved_errno = errno ? errno : EIO;

		fprintf(stderr, "beenetmeter: failed to open BPF skeleton: %s\n",
			strerror(saved_errno));
		errno = saved_errno;
		return -1;
	}

	if (env_max && env_max[0] != '\0') {
		uint32_t override_max = 0;

		if (parse_test_max_entries(env_max, &override_max) != 0) {
			fprintf(stderr,
				"beenetmeter: invalid BNM_TEST_MAX_ENTRIES '%s': expected positive integer\n",
				env_max);
			bnm_monitor_destroy(mon);
			errno = EINVAL;
			return -1;
		}
		err = bpf_map__set_max_entries(mon->skel->maps.traffic_map, override_max);
		if (err != 0) {
			int err_code = err < 0 ? -err : errno;

			fprintf(stderr,
				"beenetmeter: failed to set traffic_map max_entries=%u: %s\n",
				override_max, strerror(err_code));
			bnm_monitor_destroy(mon);
			errno = err_code;
			return -1;
		}
	}

	err = beenetmeter_bpf__load(mon->skel);
	if (err != 0) {
		int err_code = err < 0 ? -err : errno;

		fprintf(stderr, "beenetmeter: failed to load BPF object: %s (%d)\n",
			strerror(err_code), err_code);
		if (err_code == EPERM || err_code == EACCES) {
			fprintf(stderr,
				"beenetmeter: root privileges or CAP_BPF + CAP_PERFMON are required to load and attach eBPF programs\n");
		}
		bnm_monitor_destroy(mon);
		errno = err_code;
		return -1;
	}

	mon->link_send = bpf_program__attach(mon->skel->progs.on_tcp_sendmsg);
	if (!mon->link_send) {
		int err_code = errno ? errno : EIO;

		fprintf(stderr,
			"beenetmeter: failed to attach fexit/tcp_sendmsg: %s (%d)\n",
			strerror(err_code), err_code);
		bnm_monitor_destroy(mon);
		errno = err_code;
		return -1;
	}

	if (env_fail_second && strcmp(env_fail_second, "1") == 0) {
		fprintf(stderr,
			"beenetmeter: failed to attach fexit/tcp_recvmsg: simulated partial initialization failure (BNM_TEST_FAIL_SECOND_ATTACH=1)\n");
		bnm_monitor_destroy(mon);
		errno = EIO;
		return -1;
	}

	mon->link_recv = bpf_program__attach(mon->skel->progs.on_tcp_recvmsg);
	if (!mon->link_recv) {
		int err_code = errno ? errno : EIO;

		fprintf(stderr,
			"beenetmeter: failed to attach fexit/tcp_recvmsg: %s (%d)\n",
			strerror(err_code), err_code);
		bnm_monitor_destroy(mon);
		errno = err_code;
		return -1;
	}

	mon->attached = true;
	mon->max_entries = bpf_map__max_entries(mon->skel->maps.traffic_map);

	/* Enable collection only after both required hooks are attached. */
	__atomic_store_n(&mon->skel->bss->collection_enabled, 1, __ATOMIC_RELEASE);

	if (max_entries_out)
		*max_entries_out = mon->max_entries;

	return 0;
}

void bnm_monitor_stop_and_detach(struct bnm_monitor *mon)
{
	if (!mon)
		return;

	if (mon->skel && mon->skel->bss)
		__atomic_store_n(&mon->skel->bss->collection_enabled, 0, __ATOMIC_RELEASE);

	if (mon->link_send) {
		bpf_link__destroy(mon->link_send);
		mon->link_send = NULL;
	}

	if (mon->link_recv) {
		bpf_link__destroy(mon->link_recv);
		mon->link_recv = NULL;
	}

	mon->attached = false;
}

int bnm_monitor_read(struct bnm_monitor *mon,
		     const struct bnm_raw_entry **entries_out,
		     size_t *count_out,
		     struct diag_stats *diag_out)
{
	const struct bpf_map *traffic_map;
	const struct bpf_map *diag_map;
	struct program_key cur_key;
	struct program_key next_key;
	const struct program_key *prev_key = NULL;
	struct traffic_stats val;
	__u32 zero = 0;
	size_t count = 0;
	size_t max_iter;
	size_t iter = 0;
	int err;

	if (!mon || !mon->skel || !entries_out || !count_out || !diag_out) {
		errno = EINVAL;
		return -1;
	}

	traffic_map = mon->skel->maps.traffic_map;
	diag_map = mon->skel->maps.diag_map;
	max_iter = (size_t)mon->max_entries + 1024;

	memset(diag_out, 0, sizeof(*diag_out));
	err = bpf_map__lookup_elem(diag_map, &zero, sizeof(zero),
				   diag_out, sizeof(*diag_out), 0);
	if (err != 0) {
		int err_code = err < 0 ? -err : errno;

		fprintf(stderr, "beenetmeter: failed to read diag_map: %s\n",
			strerror(err_code));
		errno = err_code;
		return -1;
	}

	for (;;) {
		if (++iter > max_iter) {
			fprintf(stderr,
				"beenetmeter: traffic_map iteration exceeded bound (%zu)\n",
				max_iter);
			errno = ELOOP;
			return -1;
		}

		err = bpf_map__get_next_key(traffic_map,
					    prev_key,
					    &next_key, sizeof(next_key));
		if (err == -ENOENT)
			break;
		if (err != 0) {
			int err_code = err < 0 ? -err : errno;

			fprintf(stderr, "beenetmeter: failed to iterate traffic_map: %s\n",
				strerror(err_code));
			errno = err_code;
			return -1;
		}

		cur_key = next_key;
		prev_key = &cur_key;

		err = bpf_map__lookup_elem(traffic_map, &cur_key, sizeof(cur_key),
					   &val, sizeof(val), 0);
		if (err == -ENOENT)
			continue;
		if (err != 0) {
			int err_code = err < 0 ? -err : errno;

			fprintf(stderr, "beenetmeter: failed to lookup traffic_map entry: %s\n",
				strerror(err_code));
			errno = err_code;
			return -1;
		}

		err = ensure_buf(mon, count + 1);
		if (err != 0) {
			fprintf(stderr, "beenetmeter: out of memory reading traffic_map\n");
			errno = -err;
			return -1;
		}

		mon->buf[count].key = cur_key;
		mon->buf[count].tx_bytes = (uint64_t)val.tx_bytes;
		mon->buf[count].rx_bytes = (uint64_t)val.rx_bytes;
		count++;
	}

	*entries_out = mon->buf;
	*count_out = count;
	return 0;
}

void bnm_monitor_destroy(struct bnm_monitor *mon)
{
	if (!mon)
		return;

	bnm_monitor_stop_and_detach(mon);

	if (mon->skel) {
		beenetmeter_bpf__destroy(mon->skel);
		mon->skel = NULL;
	}

	free(mon->buf);
	mon->buf = NULL;
	mon->buf_cap = 0;
}
