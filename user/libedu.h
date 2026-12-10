/* SPDX-License-Identifier: GPL-2.0 */
/*
 * libedu: small user-space helpers shared by edu-compress, edu-bench and
 * edu-test. Talks to /dev/edu-compressor, /dev/edu_rng_sync and
 * /dev/edu_rng_async through the uapi headers in kernel/include/uapi.
 */
#ifndef LIBEDU_H
#define LIBEDU_H

#include <stddef.h>
#include <stdint.h>

#define EDU_COMP_DEV	"/dev/edu-compressor"
#define EDU_RNG_SYNC_DEV	"/dev/edu_rng_sync"
#define EDU_RNG_ASYNC_DEV	"/dev/edu_rng_async"

enum edu_io_mode {
	EDU_MODE_POLL,		/* one thread, O_NONBLOCK + poll() event loop */
	EDU_MODE_THREADS,	/* blocking I/O: writer thread + reader thread */
};

struct edu_buf {
	uint8_t *data;
	size_t len;
	size_t cap;
};

/* Monotonic clock in nanoseconds */
uint64_t edu_now_ns(void);

/*
 * Compress in[0..len) through the device at the given level.
 * On success returns 0 and fills *out (caller frees out->data).
 * On failure returns -errno and leaves a message in edu_last_error().
 */
int edu_compress(const void *in, size_t len, int level, enum edu_io_mode mode,
		 struct edu_buf *out);

/* Same, on an fd the caller already opened (and keeps open) */
int edu_compress_fd(int fd, const void *in, size_t len, int level,
		    enum edu_io_mode mode, struct edu_buf *out);

/*
 * Decompress a DEFLATE stream (zlib, gzip or raw framing, auto-detected).
 * Returns 0 on success, -1 on a corrupt stream.
 */
int edu_inflate(const void *in, size_t len, struct edu_buf *out);

/* Software zlib baseline at the same level (compress2) */
int edu_sw_compress(const void *in, size_t len, int level, struct edu_buf *out);

const char *edu_last_error(void);

void edu_buf_free(struct edu_buf *b);

/* Deterministic synthetic corpora for tests and benchmarks */
enum edu_corpus { EDU_CORPUS_ZEROS, EDU_CORPUS_TEXT, EDU_CORPUS_LOGS,
		  EDU_CORPUS_RANDOM, EDU_CORPUS_COUNT };
const char *edu_corpus_name(enum edu_corpus c);
void edu_corpus_fill(enum edu_corpus c, uint8_t *dst, size_t len, uint64_t seed);

/* Read an integer sysfs attribute; returns -1 if it does not exist */
long long edu_sysfs_read(const char *path);

#endif /* LIBEDU_H */
