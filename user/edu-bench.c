// SPDX-License-Identifier: GPL-2.0
/*
 * edu-bench: reproducible benchmarks for the edu drivers.
 * Emits one JSON object per line (JSON Lines) on stdout; bench/report.py
 * turns a results file into the tables in the README.
 *
 *   edu-bench rng      [-n ITERS]                   ioctl latency + read() throughput
 *   edu-bench contend  [-n ITERS] [-t MAXTHREADS]   async RNG under thread contention
 *   edu-bench compress [-r REPS] [-L 1,6,9] [-S MAXSIZE]  HW vs software zlib
 *   edu-bench all                                   everything, default parameters
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/utsname.h>
#include <unistd.h>

#include "libedu.h"
#include "misc/edu-rng-async.h"
#include "misc/edu-rng-sync.h"

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return (x > y) - (x < y);
}

static uint64_t pct(const uint64_t *sorted, size_t n, double p)
{
	size_t i = (size_t)(p / 100.0 * (n - 1) + 0.5);

	return sorted[i < n ? i : n - 1];
}

static void emit_latency(const char *bench, const char *variant,
			 uint64_t *lat, size_t n, uint64_t wall_ns)
{
	double sum = 0;

	qsort(lat, n, sizeof(*lat), cmp_u64);
	for (size_t i = 0; i < n; i++)
		sum += lat[i];
	printf("{\"bench\":\"%s\",\"variant\":\"%s\",\"n\":%zu,"
	       "\"mean_ns\":%.0f,\"p50_ns\":%llu,\"p90_ns\":%llu,\"p99_ns\":%llu,"
	       "\"p999_ns\":%llu,\"min_ns\":%llu,\"max_ns\":%llu,\"ops_per_s\":%.0f}\n",
	       bench, variant, n, sum / n,
	       (unsigned long long)pct(lat, n, 50), (unsigned long long)pct(lat, n, 90),
	       (unsigned long long)pct(lat, n, 99), (unsigned long long)pct(lat, n, 99.9),
	       (unsigned long long)lat[0], (unsigned long long)lat[n - 1],
	       n / (wall_ns / 1e9));
	fflush(stdout);
}

static int ioctl_latency(const char *dev, unsigned long cmd, const char *variant,
			 size_t n)
{
	uint64_t *lat = calloc(n, sizeof(*lat)), t0, start;
	int fd = open(dev, O_RDONLY);
	unsigned int v;

	if (fd < 0 || !lat) {
		perror(dev);
		return -1;
	}
	for (int i = 0; i < 100; i++)	/* warm-up */
		ioctl(fd, cmd, &v);
	start = edu_now_ns();
	for (size_t i = 0; i < n; i++) {
		t0 = edu_now_ns();
		if (ioctl(fd, cmd, &v) < 0) {
			perror("ioctl");
			return -1;
		}
		lat[i] = edu_now_ns() - t0;
	}
	emit_latency("rng_ioctl", variant, lat, n, edu_now_ns() - start);
	close(fd);
	free(lat);
	return 0;
}

static int read_throughput(const char *dev, const char *variant, size_t total,
			   size_t bufsz)
{
	char *buf = malloc(bufsz);
	int fd = open(dev, O_RDONLY);
	size_t got = 0;
	uint64_t t0;

	if (fd < 0 || !buf)
		return -1;
	t0 = edu_now_ns();
	while (got < total) {
		ssize_t r = read(fd, buf, bufsz);

		if (r <= 0)
			return -1;
		got += r;
	}
	printf("{\"bench\":\"rng_read\",\"variant\":\"%s\",\"bytes\":%zu,"
	       "\"bufsz\":%zu,\"MBps\":%.3f}\n", variant, got, bufsz,
	       got / ((edu_now_ns() - t0) / 1e9) / 1e6);
	fflush(stdout);
	close(fd);
	free(buf);
	return 0;
}

static int bench_rng(size_t n)
{
	int r = 0;

	r |= ioctl_latency(EDU_RNG_SYNC_DEV, EDU_RNG_SYNC_IOCTL_RAND, "sync_mmio", n);
	r |= ioctl_latency(EDU_RNG_ASYNC_DEV, EDU_RNG_ASYNC_IOCTL_RAND, "async_irq", n);
	r |= read_throughput(EDU_RNG_SYNC_DEV, "sync_mmio", 4 << 20, 64 << 10);
	r |= read_throughput(EDU_RNG_ASYNC_DEV, "async_irq", 256 << 10, 4 << 10);
	return r;
}

/* --- contention: aggregate throughput of the async RNG vs threads --------- */

struct cont_arg {
	size_t n;
	uint64_t *lat;
	int err;
};

static void *cont_thread(void *p)
{
	struct cont_arg *a = p;
	int fd = open(EDU_RNG_ASYNC_DEV, O_RDONLY);
	unsigned int v;

	if (fd < 0) {
		a->err = 1;
		return NULL;
	}
	for (size_t i = 0; i < a->n; i++) {
		uint64_t t0 = edu_now_ns();

		if (ioctl(fd, EDU_RNG_ASYNC_IOCTL_RAND, &v) < 0)
			a->err = 1;
		a->lat[i] = edu_now_ns() - t0;
	}
	close(fd);
	return NULL;
}

static int bench_contend(size_t n, int maxt)
{
	for (int t = 1; t <= maxt; t *= 2) {
		struct cont_arg *args = calloc(t, sizeof(*args));
		pthread_t *tid = calloc(t, sizeof(*tid));
		uint64_t *all = calloc((size_t)t * n, sizeof(*all)), t0;
		char variant[32];
		int err = 0;

		t0 = edu_now_ns();
		for (int i = 0; i < t; i++) {
			args[i] = (struct cont_arg){ .n = n, .lat = all + (size_t)i * n };
			pthread_create(&tid[i], NULL, cont_thread, &args[i]);
		}
		for (int i = 0; i < t; i++) {
			pthread_join(tid[i], NULL);
			err |= args[i].err;
		}
		snprintf(variant, sizeof(variant), "threads=%d", t);
		emit_latency("rng_contend", variant, all, (size_t)t * n,
			     edu_now_ns() - t0);
		free(args);
		free(tid);
		free(all);
		if (err)
			return -1;
	}
	return 0;
}

/* --- compression: device (poll + threads) vs software zlib --------------- */

static int bench_compress(int reps, const int *levels, int nlevels, size_t maxsz)
{
	static const size_t sizes[] = { 4 << 10, 32 << 10, 256 << 10, 1 << 20, 8 << 20 };
	uint8_t *in = malloc(8 << 20);
	struct edu_buf out = { 0 }, chk = { 0 };

	for (int c = 0; c < EDU_CORPUS_COUNT; c++) {
		edu_corpus_fill(c, in, 8 << 20, 1234);
		for (size_t si = 0; si < sizeof(sizes) / sizeof(*sizes); si++) {
			size_t len = sizes[si];

			if (len > maxsz)
				continue;
			for (int li = 0; li < nlevels; li++) {
				int lvl = levels[li];
				static const char *const impl[] = { "hw_poll", "hw_threads", "sw_zlib" };

				for (int m = 0; m < 3; m++) {
					uint64_t best = UINT64_MAX, sum = 0;
					int verified = 1;

					for (int r = 0; r < reps; r++) {
						uint64_t t0 = edu_now_ns(), dt;
						int ret = m == 2 ? edu_sw_compress(in, len, lvl, &out)
								 : edu_compress(in, len, lvl,
										m ? EDU_MODE_THREADS : EDU_MODE_POLL,
										&out);
						dt = edu_now_ns() - t0;
						if (ret) {
							fprintf(stderr, "%s\n", edu_last_error());
							return -1;
						}
						sum += dt;
						if (dt < best)
							best = dt;
					}
					/* verify the last output of every configuration */
					if (edu_inflate(out.data, out.len, &chk) ||
					    chk.len != len || memcmp(chk.data, in, len))
						verified = 0;
					printf("{\"bench\":\"compress\",\"impl\":\"%s\",\"corpus\":\"%s\","
					       "\"size\":%zu,\"level\":%d,\"reps\":%d,\"out\":%zu,"
					       "\"ratio\":%.4f,\"best_ms\":%.4f,\"mean_ms\":%.4f,"
					       "\"MBps\":%.3f,\"verified\":%s}\n",
					       impl[m], edu_corpus_name(c), len, lvl, reps, out.len,
					       (double)out.len / len, best / 1e6, sum / 1e6 / reps,
					       len / (best / 1e9) / 1e6, verified ? "true" : "false");
					fflush(stdout);
					if (!verified)
						return -1;
				}
			}
		}
	}
	edu_buf_free(&out);
	edu_buf_free(&chk);
	free(in);
	return 0;
}

static void emit_env(void)
{
	struct utsname u;

	uname(&u);
	printf("{\"bench\":\"env\",\"kernel\":\"%s\",\"machine\":\"%s\","
	       "\"cpus\":%ld}\n", u.release, u.machine, sysconf(_SC_NPROCESSORS_ONLN));
}

int main(int argc, char **argv)
{
	const char *cmd = argc > 1 ? argv[1] : "all";
	size_t n = 20000;
	int reps = 3, maxt = 8, levels[10] = { 1, 6, 9 }, nlevels = 3, opt;
	size_t maxsz = 1 << 20;
	char *tok;

	optind = 2;
	while ((opt = getopt(argc, argv, "n:r:t:L:S:")) != -1) {
		switch (opt) {
		case 'n':
			n = strtoul(optarg, NULL, 0);
			break;
		case 'r':
			reps = atoi(optarg);
			break;
		case 't':
			maxt = atoi(optarg);
			break;
		case 'L':
			nlevels = 0;
			for (tok = strtok(optarg, ","); tok && nlevels < 10;
			     tok = strtok(NULL, ","))
				levels[nlevels++] = atoi(tok);
			break;
		case 'S':
			maxsz = strtoul(optarg, NULL, 0);
			if (maxsz > 8 << 20)
				maxsz = 8 << 20;
			break;
		default:
			fprintf(stderr, "usage: %s rng|contend|compress|all [opts]\n", argv[0]);
			return 2;
		}
	}

	emit_env();
	if (!strcmp(cmd, "rng"))
		return bench_rng(n) ? 1 : 0;
	if (!strcmp(cmd, "contend"))
		return bench_contend(n / 10, maxt) ? 1 : 0;
	if (!strcmp(cmd, "compress"))
		return bench_compress(reps, levels, nlevels, maxsz) ? 1 : 0;
	if (!strcmp(cmd, "all"))
		return (bench_rng(n) || bench_contend(n / 10, maxt) ||
			bench_compress(reps, levels, nlevels, maxsz)) ? 1 : 0;
	fprintf(stderr, "unknown command %s\n", cmd);
	return 2;
}
