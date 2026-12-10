// SPDX-License-Identifier: GPL-2.0
/*
 * edu-compress: compress a file through the edu PCI DEFLATE accelerator.
 *
 *   edu-compress [-l LEVEL] [-m poll|threads] [-c] [-q] INPUT [OUTPUT]
 *
 *   -l LEVEL   compression level 0-9 (default 6)
 *   -m MODE    poll:    single thread, O_NONBLOCK + poll() (default)
 *              threads: blocking writer thread + blocking reader thread
 *   -c         verify: inflate the result with software zlib and compare
 *   -q         quiet: no summary line
 *
 * OUTPUT defaults to INPUT.z; use "-" for stdout.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "libedu.h"
#include "misc/edu-compressor.h"

static uint8_t *slurp(const char *path, size_t *len)
{
	FILE *f = fopen(path, "rb");
	uint8_t *buf = NULL;
	size_t cap = 0, n = 0, r;

	if (!f)
		return NULL;
	do {
		if (n == cap) {
			cap = cap ? cap * 2 : 1 << 20;
			buf = realloc(buf, cap);
			if (!buf) {
				fclose(f);
				return NULL;
			}
		}
		r = fread(buf + n, 1, cap - n, f);
		n += r;
	} while (r > 0);
	fclose(f);
	*len = n;
	return buf ? buf : malloc(1);
}

static void usage(const char *argv0)
{
	fprintf(stderr,
		"usage: %s [-l LEVEL] [-m poll|threads] [-c] [-q] INPUT [OUTPUT]\n",
		argv0);
	exit(2);
}

int main(int argc, char **argv)
{
	enum edu_io_mode mode = EDU_MODE_POLL;
	struct edu_buf out = { 0 }, check = { 0 };
	struct edu_comp_stats hw;
	int level = 6, verify = 0, quiet = 0, opt, fd, ret;
	const char *in_path, *out_path;
	char defout[4096];
	uint64_t t0, t1;
	uint8_t *in;
	size_t len;
	FILE *of;

	while ((opt = getopt(argc, argv, "l:m:cqh")) != -1) {
		switch (opt) {
		case 'l':
			level = atoi(optarg);
			break;
		case 'm':
			if (!strcmp(optarg, "poll"))
				mode = EDU_MODE_POLL;
			else if (!strcmp(optarg, "threads"))
				mode = EDU_MODE_THREADS;
			else
				usage(argv[0]);
			break;
		case 'c':
			verify = 1;
			break;
		case 'q':
			quiet = 1;
			break;
		default:
			usage(argv[0]);
		}
	}
	if (optind >= argc)
		usage(argv[0]);
	in_path = argv[optind];
	if (optind + 1 < argc) {
		out_path = argv[optind + 1];
	} else {
		snprintf(defout, sizeof(defout), "%s.z", in_path);
		out_path = defout;
	}

	in = slurp(in_path, &len);
	if (!in) {
		perror(in_path);
		return 1;
	}

	fd = open(EDU_COMP_DEV, O_RDWR);
	if (fd < 0) {
		perror(EDU_COMP_DEV);
		return 1;
	}

	t0 = edu_now_ns();
	ret = edu_compress_fd(fd, in, len, level, mode, &out);
	t1 = edu_now_ns();
	if (ret) {
		fprintf(stderr, "edu-compress: %s\n", edu_last_error());
		return 1;
	}
	if (ioctl(fd, EDU_COMP_IOC_GET_STATS, &hw) < 0)
		memset(&hw, 0, sizeof(hw));
	close(fd);

	of = strcmp(out_path, "-") ? fopen(out_path, "wb") : stdout;
	if (!of || fwrite(out.data, 1, out.len, of) != out.len) {
		perror(out_path);
		return 1;
	}
	if (of != stdout)
		fclose(of);

	if (verify) {
		if (edu_inflate(out.data, out.len, &check) ||
		    check.len != len || memcmp(check.data, in, len)) {
			fprintf(stderr, "edu-compress: VERIFY FAILED\n");
			return 3;
		}
	}

	if (!quiet) {
		double secs = (t1 - t0) / 1e9;

		fprintf(stderr,
			"%s: %zu -> %zu bytes (%.1f%% of input, %.2fx) level %d, %s, "
			"%.3f ms, %.1f MB/s%s\n"
			"device: total_input=%u total_output=%u status=0x%08x error=%u\n",
			in_path, len, out.len,
			len ? 100.0 * out.len / len : 0.0,
			out.len ? (double)len / out.len : 0.0, level,
			mode == EDU_MODE_POLL ? "poll" : "threads",
			secs * 1e3, secs > 0 ? len / secs / 1e6 : 0.0,
			verify ? ", verified" : "",
			hw.total_input, hw.total_output, hw.status, hw.error);
	}
	edu_buf_free(&out);
	edu_buf_free(&check);
	free(in);
	return 0;
}
