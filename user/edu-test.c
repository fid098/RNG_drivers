// SPDX-License-Identifier: GPL-2.0
/*
 * edu-test: functional + stress test suite for the three edu drivers.
 * Run as root inside the lab VM. Output is TAP (Test Anything Protocol),
 * so it plugs straight into prove(1) or any CI that understands TAP.
 *
 *   edu-test            run everything
 *   edu-test -k rng     run only tests whose name contains "rng"
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "libedu.h"
#include "misc/edu-compressor.h"
#include "misc/edu-rng-async.h"
#include "misc/edu-rng-sync.h"

#define SYSFS_COMP	"/sys/class/edu_compressor/edu-compressor/stats/"
#define SYSFS_ASYNC	"/sys/class/edu_rng_async/edu_rng_async/stats/"
#define SYSFS_SYNC	"/sys/class/edu_rng_sync/edu_rng_sync/stats/"

static int n_run, n_fail;
static char why[512];

#define CHECK(cond, ...) do {						\
	if (!(cond)) {							\
		snprintf(why, sizeof(why), __VA_ARGS__);		\
		return -1;						\
	}								\
} while (0)

/* --- RNG tests ------------------------------------------------------------- */

static int rng_seq(const char *dev, unsigned long rand_cmd,
		   unsigned long seed_cmd, unsigned int seed,
		   unsigned int *out, int n)
{
	int fd = open(dev, O_RDONLY);

	if (fd < 0)
		return -1;
	if (ioctl(fd, seed_cmd, &seed) < 0)
		goto err;
	for (int i = 0; i < n; i++)
		if (ioctl(fd, rand_cmd, &out[i]) < 0)
			goto err;
	close(fd);
	return 0;
err:
	close(fd);
	return -1;
}

#define RNG_TESTS(tag, DEV, RAND, SEED)					\
static int t_##tag##_seed_deterministic(void)				\
{									\
	unsigned int a[16], b[16];					\
	CHECK(!rng_seq(DEV, RAND, SEED, 0x42, a, 16), "ioctl: %m");	\
	CHECK(!rng_seq(DEV, RAND, SEED, 0x42, b, 16), "ioctl: %m");	\
	CHECK(!memcmp(a, b, sizeof(a)), "same seed gave different sequences"); \
	return 0;							\
}									\
static int t_##tag##_seeds_differ(void)					\
{									\
	unsigned int a[16], b[16];					\
	CHECK(!rng_seq(DEV, RAND, SEED, 1, a, 16), "ioctl: %m");	\
	CHECK(!rng_seq(DEV, RAND, SEED, 2, b, 16), "ioctl: %m");	\
	CHECK(memcmp(a, b, sizeof(a)), "different seeds gave same sequence"); \
	return 0;							\
}									\
static int t_##tag##_bad_ioctl(void)					\
{									\
	int fd = open(DEV, O_RDONLY), r;				\
	CHECK(fd >= 0, "open: %m");					\
	r = ioctl(fd, _IO('z', 99));					\
	close(fd);							\
	CHECK(r < 0 && errno == ENOTTY, "expected ENOTTY, got %d/%m", r); \
	return 0;							\
}									\
static int t_##tag##_read_stream(void)					\
{									\
	unsigned char buf[4099];					\
	int fd = open(DEV, O_RDONLY), nz = 0;				\
	ssize_t r;							\
	CHECK(fd >= 0, "open: %m");					\
	r = read(fd, buf, sizeof(buf));	/* not a multiple of 4 */	\
	close(fd);							\
	CHECK(r == (ssize_t)sizeof(buf), "read returned %zd (%m)", r);	\
	for (size_t i = 0; i < sizeof(buf); i++)			\
		nz += buf[i] != 0;					\
	CHECK(nz > (int)sizeof(buf) / 2, "output looks degenerate");	\
	return 0;							\
}

RNG_TESTS(rng_sync, EDU_RNG_SYNC_DEV, EDU_RNG_SYNC_IOCTL_RAND, EDU_RNG_SYNC_IOCTL_SEED)
RNG_TESTS(rng_async, EDU_RNG_ASYNC_DEV, EDU_RNG_ASYNC_IOCTL_RAND, EDU_RNG_ASYNC_IOCTL_SEED)

static int t_rng_sync_sysfs_counts(void)
{
	long long before = edu_sysfs_read(SYSFS_SYNC "requests"), after;
	unsigned int v[10];

	CHECK(before >= 0, "missing " SYSFS_SYNC "requests");
	CHECK(!rng_seq(EDU_RNG_SYNC_DEV, EDU_RNG_SYNC_IOCTL_RAND,
		       EDU_RNG_SYNC_IOCTL_SEED, 7, v, 10), "ioctl: %m");
	after = edu_sysfs_read(SYSFS_SYNC "requests");
	CHECK(after - before == 10, "requests grew by %lld, expected 10",
	      after - before);
	return 0;
}

struct stress_arg {
	int iters;
	int errors;
};

static void *async_stress_thread(void *p)
{
	struct stress_arg *a = p;
	int fd = open(EDU_RNG_ASYNC_DEV, O_RDONLY);
	unsigned int v;

	if (fd < 0) {
		a->errors = a->iters;
		return NULL;
	}
	for (int i = 0; i < a->iters; i++)
		if (ioctl(fd, EDU_RNG_ASYNC_IOCTL_RAND, &v) < 0)
			a->errors++;
	close(fd);
	return NULL;
}

/* 8 threads hammering one completion: the mutex must keep every request whole */
static int t_rng_async_concurrent_stress(void)
{
	enum { T = 8, N = 250 };
	struct stress_arg args[T];
	pthread_t tid[T];
	long long req0 = edu_sysfs_read(SYSFS_ASYNC "requests");
	long long to0 = edu_sysfs_read(SYSFS_ASYNC "timeouts");
	int errors = 0;

	for (int i = 0; i < T; i++) {
		args[i] = (struct stress_arg){ .iters = N };
		pthread_create(&tid[i], NULL, async_stress_thread, &args[i]);
	}
	for (int i = 0; i < T; i++) {
		pthread_join(tid[i], NULL);
		errors += args[i].errors;
	}
	CHECK(errors == 0, "%d of %d requests failed", errors, T * N);
	if (req0 >= 0) {
		CHECK(edu_sysfs_read(SYSFS_ASYNC "requests") - req0 == T * N,
		      "sysfs requests counter mismatch");
		CHECK(edu_sysfs_read(SYSFS_ASYNC "timeouts") == to0,
		      "timeouts occurred under contention");
	}
	return 0;
}

static int t_rng_async_latency_stats(void)
{
	long long avg = edu_sysfs_read(SYSFS_ASYNC "latency_avg_ns");
	long long mn = edu_sysfs_read(SYSFS_ASYNC "latency_min_ns");
	long long mx = edu_sysfs_read(SYSFS_ASYNC "latency_max_ns");

	CHECK(avg > 0 && mn > 0 && mx > 0, "latency stats missing or zero");
	CHECK(mn <= avg && avg <= mx, "min %lld <= avg %lld <= max %lld violated",
	      mn, avg, mx);
	return 0;
}

/* --- Compressor tests --------------------------------------------------------- */

static int roundtrip(const uint8_t *in, size_t len, int level,
		     enum edu_io_mode mode, size_t *clen)
{
	struct edu_buf c = { 0 }, d = { 0 };
	int ok;

	CHECK(!edu_compress(in, len, level, mode, &c), "%s", edu_last_error());
	ok = !edu_inflate(c.data, c.len, &d) && d.len == len &&
	     (len == 0 || !memcmp(d.data, in, len));
	if (clen)
		*clen = c.len;
	edu_buf_free(&c);
	edu_buf_free(&d);
	CHECK(ok, "decompressed output differs from input (len %zu, level %d)",
	      len, level);
	return 0;
}

static int t_comp_roundtrip_sizes(void)
{
	/* around the 32 KiB device buffer boundary, plus multi-buffer */
	static const size_t sizes[] = { 0, 1, 48, 4095, 32767, 32768, 32769,
					65536, 200001, 1 << 20 };
	uint8_t *buf = malloc(1 << 20);

	edu_corpus_fill(EDU_CORPUS_TEXT, buf, 1 << 20, 1);
	for (size_t i = 0; i < sizeof(sizes) / sizeof(*sizes); i++) {
		if (roundtrip(buf, sizes[i], 6, EDU_MODE_POLL, NULL)) {
			free(buf);
			return -1;
		}
	}
	free(buf);
	return 0;
}

static int t_comp_all_levels(void)
{
	enum { LEN = 150000 };
	uint8_t *buf = malloc(LEN);
	size_t c0 = 0, c9 = 0;

	edu_corpus_fill(EDU_CORPUS_LOGS, buf, LEN, 3);
	for (int lvl = 0; lvl <= 9; lvl++) {
		size_t c;

		if (roundtrip(buf, LEN, lvl, EDU_MODE_POLL, &c)) {
			free(buf);
			return -1;
		}
		if (lvl == 0)
			c0 = c;
		if (lvl == 9)
			c9 = c;
	}
	free(buf);
	CHECK(c9 < c0, "level 9 (%zu B) not smaller than level 0 (%zu B)", c9, c0);
	return 0;
}

static int t_comp_all_corpora(void)
{
	enum { LEN = 300000 };
	uint8_t *buf = malloc(LEN);

	for (int c = 0; c < EDU_CORPUS_COUNT; c++) {
		edu_corpus_fill(c, buf, LEN, 11);
		if (roundtrip(buf, LEN, 6, EDU_MODE_POLL, NULL)) {
			free(buf);
			return -1;
		}
	}
	free(buf);
	return 0;
}

static int t_comp_threads_match_poll(void)
{
	enum { LEN = 500000 };
	uint8_t *buf = malloc(LEN);
	struct edu_buf a = { 0 }, b = { 0 };
	int same;

	edu_corpus_fill(EDU_CORPUS_TEXT, buf, LEN, 5);
	CHECK(!edu_compress(buf, LEN, 6, EDU_MODE_POLL, &a), "%s", edu_last_error());
	CHECK(!edu_compress(buf, LEN, 6, EDU_MODE_THREADS, &b), "%s", edu_last_error());
	same = a.len == b.len && !memcmp(a.data, b.data, a.len);
	edu_buf_free(&a);
	edu_buf_free(&b);
	free(buf);
	CHECK(same, "poll and threaded I/O produced different streams");
	return 0;
}

static int t_comp_exclusive_open(void)
{
	int a = open(EDU_COMP_DEV, O_RDWR), b;

	CHECK(a >= 0, "first open: %m");
	b = open(EDU_COMP_DEV, O_RDWR);
	if (b >= 0)
		close(b);
	close(a);
	CHECK(b < 0 && errno == EBUSY, "second open should fail with EBUSY");
	a = open(EDU_COMP_DEV, O_RDWR);	/* released on close */
	CHECK(a >= 0, "reopen after close: %m");
	close(a);
	return 0;
}

static int t_comp_invalid_level(void)
{
	unsigned int lvl = 10;
	int fd = open(EDU_COMP_DEV, O_RDWR), r;

	CHECK(fd >= 0, "open: %m");
	r = ioctl(fd, EDU_COMP_IOC_START, &lvl);
	close(fd);
	CHECK(r < 0 && errno == EINVAL, "START level 10 should be EINVAL");
	return 0;
}

static int t_comp_bad_ioctl(void)
{
	int fd = open(EDU_COMP_DEV, O_RDWR), r;

	CHECK(fd >= 0, "open: %m");
	r = ioctl(fd, _IO('E', 77));
	close(fd);
	CHECK(r < 0 && errno == ENOTTY, "expected ENOTTY");
	return 0;
}

static int t_comp_nonblock_semantics(void)
{
	int fd = open(EDU_COMP_DEV, O_RDWR | O_NONBLOCK), r;
	struct pollfd p = { .events = POLLIN | POLLOUT };
	char c;

	CHECK(fd >= 0, "open: %m");
	p.fd = fd;
	r = read(fd, &c, 1);
	CHECK(r < 0 && errno == EAGAIN, "fresh stream read should be EAGAIN");
	CHECK(poll(&p, 1, 0) == 1, "poll should report ready");
	CHECK((p.revents & POLLOUT) && !(p.revents & POLLIN),
	      "fresh stream: expected POLLOUT only, got 0x%x", p.revents);
	close(fd);
	return 0;
}

static void on_alarm(int sig)
{
	(void)sig;
}

/* A blocked read() must be interruptible (wait_event_interruptible) */
static int t_comp_read_interruptible(void)
{
	struct sigaction sa = { .sa_handler = on_alarm };	/* no SA_RESTART */
	int fd = open(EDU_COMP_DEV, O_RDWR);
	ssize_t r;
	char c;

	CHECK(fd >= 0, "open: %m");
	sigaction(SIGALRM, &sa, NULL);
	alarm(1);
	r = read(fd, &c, 1);	/* nothing submitted: would block forever */
	alarm(0);
	close(fd);
	CHECK(r < 0 && errno == EINTR, "expected EINTR, got %zd", r);
	return 0;
}

static int t_comp_stats_ioctl(void)
{
	enum { LEN = 100000 };
	uint8_t *buf = malloc(LEN);
	struct edu_buf out = { 0 };
	struct edu_comp_stats s;
	int fd = open(EDU_COMP_DEV, O_RDWR), r;

	CHECK(fd >= 0, "open: %m");
	edu_corpus_fill(EDU_CORPUS_TEXT, buf, LEN, 9);
	r = edu_compress_fd(fd, buf, LEN, 6, EDU_MODE_POLL, &out);
	CHECK(!r, "%s", edu_last_error());
	CHECK(!ioctl(fd, EDU_COMP_IOC_GET_STATS, &s), "GET_STATS: %m");
	close(fd);
	free(buf);
	CHECK(s.total_input == LEN, "total_input %u != %d", s.total_input, LEN);
	CHECK(s.total_output == out.len, "total_output %u != %zu",
	      s.total_output, out.len);
	CHECK(s.error == 0, "error register = %u", s.error);
	edu_buf_free(&out);
	return 0;
}

static int t_comp_sysfs_stats(void)
{
	enum { LEN = 70000 };
	long long in0 = edu_sysfs_read(SYSFS_COMP "bytes_in");
	long long irq0 = edu_sysfs_read(SYSFS_COMP "irqs");
	uint8_t *buf = malloc(LEN);

	CHECK(in0 >= 0, "missing " SYSFS_COMP "bytes_in");
	edu_corpus_fill(EDU_CORPUS_LOGS, buf, LEN, 2);
	if (roundtrip(buf, LEN, 6, EDU_MODE_THREADS, NULL)) {
		free(buf);
		return -1;
	}
	free(buf);
	CHECK(edu_sysfs_read(SYSFS_COMP "bytes_in") - in0 == LEN,
	      "bytes_in did not grow by %d", LEN);
	CHECK(edu_sysfs_read(SYSFS_COMP "irqs") > irq0, "no interrupts counted");
	return 0;
}

static int t_comp_stream_restart(void)
{
	enum { LEN = 80000 };
	uint8_t *buf = malloc(LEN);
	struct edu_buf a = { 0 }, b = { 0 };
	int fd = open(EDU_COMP_DEV, O_RDWR), same;

	CHECK(fd >= 0, "open: %m");
	edu_corpus_fill(EDU_CORPUS_TEXT, buf, LEN, 4);
	/* two complete streams on one fd via START */
	CHECK(!edu_compress_fd(fd, buf, LEN, 6, EDU_MODE_POLL, &a), "%s", edu_last_error());
	CHECK(!edu_compress_fd(fd, buf, LEN, 6, EDU_MODE_POLL, &b), "%s", edu_last_error());
	close(fd);
	same = a.len == b.len && !memcmp(a.data, b.data, a.len);
	edu_buf_free(&a);
	edu_buf_free(&b);
	free(buf);
	CHECK(same, "restarted stream produced different output");
	return 0;
}

/* --- runner ------------------------------------------------------------------- */

struct test {
	const char *name;
	int (*fn)(void);
};

#define T(f) { #f, t_##f }
static const struct test tests[] = {
	T(rng_sync_seed_deterministic),
	T(rng_sync_seeds_differ),
	T(rng_sync_bad_ioctl),
	T(rng_sync_read_stream),
	T(rng_sync_sysfs_counts),
	T(rng_async_seed_deterministic),
	T(rng_async_seeds_differ),
	T(rng_async_bad_ioctl),
	T(rng_async_read_stream),
	T(rng_async_concurrent_stress),
	T(rng_async_latency_stats),
	T(comp_exclusive_open),
	T(comp_invalid_level),
	T(comp_bad_ioctl),
	T(comp_nonblock_semantics),
	T(comp_read_interruptible),
	T(comp_roundtrip_sizes),
	T(comp_all_levels),
	T(comp_all_corpora),
	T(comp_threads_match_poll),
	T(comp_stream_restart),
	T(comp_stats_ioctl),
	T(comp_sysfs_stats),
};

int main(int argc, char **argv)
{
	const char *filter = NULL;
	size_t n = sizeof(tests) / sizeof(*tests), planned = 0;
	int opt;

	while ((opt = getopt(argc, argv, "k:")) != -1)
		if (opt == 'k')
			filter = optarg;

	for (size_t i = 0; i < n; i++)
		if (!filter || strstr(tests[i].name, filter))
			planned++;
	printf("TAP version 13\n1..%zu\n", planned);

	for (size_t i = 0; i < n; i++) {
		uint64_t t0;
		int r;

		if (filter && !strstr(tests[i].name, filter))
			continue;
		why[0] = 0;
		t0 = edu_now_ns();
		r = tests[i].fn();
		n_run++;
		if (r) {
			n_fail++;
			printf("not ok %d - %s\n  # %s\n", n_run, tests[i].name, why);
		} else {
			printf("ok %d - %s # %.1f ms\n", n_run, tests[i].name,
			       (edu_now_ns() - t0) / 1e6);
		}
		fflush(stdout);
	}
	printf("# %d/%d passed\n", n_run - n_fail, n_run);
	return n_fail ? 1 : 0;
}
