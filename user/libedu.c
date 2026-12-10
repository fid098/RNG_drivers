// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include "libedu.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#include "misc/edu-compressor.h"

#define IO_CHUNK	(32 * 1024)	/* matches the device buffers */
#define POLL_TIMEOUT_MS	5000

static __thread char errbuf[256];

__attribute__((format(printf, 2, 3)))
static int fail(int err, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(errbuf, sizeof(errbuf), fmt, ap);
	va_end(ap);
	return -err;
}

const char *edu_last_error(void)
{
	return errbuf;
}

uint64_t edu_now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static int buf_reserve(struct edu_buf *b, size_t extra)
{
	size_t need = b->len + extra;
	uint8_t *p;

	if (need <= b->cap)
		return 0;
	if (b->cap * 2 > need)
		need = b->cap * 2;
	p = realloc(b->data, need);
	if (!p)
		return -1;
	b->data = p;
	b->cap = need;
	return 0;
}

void edu_buf_free(struct edu_buf *b)
{
	free(b->data);
	b->data = NULL;
	b->len = b->cap = 0;
}

/* Read whatever output is available into out. Returns bytes, 0 on EOF, -errno */
static ssize_t drain_once(int fd, struct edu_buf *out)
{
	ssize_t r;

	if (buf_reserve(out, IO_CHUNK))
		return -ENOMEM;
	r = read(fd, out->data + out->len, IO_CHUNK);
	if (r < 0)
		return -errno;
	out->len += r;
	return r;
}

/* --- single-threaded event loop over a non-blocking fd -------------------- */

static int compress_poll(int fd, const uint8_t *in, size_t len,
			 struct edu_buf *out)
{
	size_t pos = 0;
	int finished = 0;

	for (;;) {
		struct pollfd p = { .fd = fd, .events = POLLIN };
		int r;

		if (pos == len && !finished) {
			if (ioctl(fd, EDU_COMP_IOC_FINISH) == 0)
				finished = 1;
			else if (errno != EAGAIN)
				return fail(errno, "FINISH: %s", strerror(errno));
		}
		if (pos < len)
			p.events |= POLLOUT;

		r = poll(&p, 1, POLL_TIMEOUT_MS);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return fail(errno, "poll: %s", strerror(errno));
		}
		if (r == 0)
			return fail(ETIMEDOUT, "poll timed out (pos=%zu/%zu)", pos, len);
		if (p.revents & POLLERR)
			return fail(EIO, "device reported an error");

		if (p.revents & POLLIN) {
			ssize_t n = drain_once(fd, out);

			if (n == 0) {
				if (finished)
					return 0;	/* stream complete */
				return fail(EPROTO, "unexpected EOF before FINISH");
			}
			if (n < 0 && n != -EAGAIN)
				return fail(-n, "read: %s", strerror(-n));
		}
		if ((p.revents & POLLOUT) && pos < len) {
			size_t want = len - pos < IO_CHUNK ? len - pos : IO_CHUNK;
			ssize_t w = write(fd, in + pos, want);

			if (w > 0)
				pos += w;
			else if (w < 0 && errno != EAGAIN)
				return fail(errno, "write: %s", strerror(errno));
		}
	}
}

/* --- blocking I/O, writer and reader on separate threads ------------------ */

struct writer_ctx {
	int fd;
	const uint8_t *in;
	size_t len;
	int err;
};

static void *writer_main(void *arg)
{
	struct writer_ctx *w = arg;
	size_t pos = 0;

	while (pos < w->len) {
		size_t want = w->len - pos < IO_CHUNK ? w->len - pos : IO_CHUNK;
		ssize_t n = write(w->fd, w->in + pos, want);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			w->err = errno;
			return NULL;
		}
		pos += n;
	}
	while (ioctl(w->fd, EDU_COMP_IOC_FINISH) < 0) {
		if (errno != EINTR) {
			w->err = errno;
			return NULL;
		}
	}
	return NULL;
}

static int compress_threads(int fd, const uint8_t *in, size_t len,
			    struct edu_buf *out)
{
	struct writer_ctx w = { .fd = fd, .in = in, .len = len };
	pthread_t tid;
	int rerr = 0;

	if (pthread_create(&tid, NULL, writer_main, &w))
		return fail(EAGAIN, "pthread_create failed");

	for (;;) {
		ssize_t n = drain_once(fd, out);

		if (n == 0)
			break;
		if (n == -EINTR)
			continue;
		if (n < 0) {
			rerr = -n;
			break;
		}
	}
	if (rerr) {
		/* unblock the writer before joining it */
		ioctl(fd, EDU_COMP_IOC_RESET);
	}
	pthread_join(tid, NULL);
	if (rerr)
		return fail(rerr, "read: %s", strerror(rerr));
	if (w.err)
		return fail(w.err, "write/FINISH: %s", strerror(w.err));
	return 0;
}

int edu_compress_fd(int fd, const void *in, size_t len, int level,
		    enum edu_io_mode mode, struct edu_buf *out)
{
	unsigned int lvl = level;
	int flags = fcntl(fd, F_GETFL);

	out->len = 0;
	if (ioctl(fd, EDU_COMP_IOC_START, &lvl) < 0)
		return fail(errno, "START level %d: %s", level, strerror(errno));

	if (mode == EDU_MODE_POLL) {
		fcntl(fd, F_SETFL, flags | O_NONBLOCK);
		return compress_poll(fd, in, len, out);
	}
	fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
	return compress_threads(fd, in, len, out);
}

int edu_compress(const void *in, size_t len, int level, enum edu_io_mode mode,
		 struct edu_buf *out)
{
	int fd = open(EDU_COMP_DEV, O_RDWR);
	int ret;

	if (fd < 0)
		return fail(errno, "open %s: %s", EDU_COMP_DEV, strerror(errno));
	ret = edu_compress_fd(fd, in, len, level, mode, out);
	close(fd);
	return ret;
}

/* --- zlib helpers ---------------------------------------------------------- */

static int inflate_with(int window_bits, const void *in, size_t len,
			struct edu_buf *out)
{
	z_stream zs;
	int zr;

	memset(&zs, 0, sizeof(zs));
	if (inflateInit2(&zs, window_bits) != Z_OK)
		return -1;
	out->len = 0;
	zs.next_in = (Bytef *)in;
	zs.avail_in = len;
	do {
		if (buf_reserve(out, 64 * 1024)) {
			inflateEnd(&zs);
			return -1;
		}
		zs.next_out = out->data + out->len;
		zs.avail_out = out->cap - out->len;
		zr = inflate(&zs, Z_NO_FLUSH);
		out->len = out->cap - zs.avail_out;
	} while (zr == Z_OK);
	inflateEnd(&zs);
	return zr == Z_STREAM_END ? 0 : -1;
}

int edu_inflate(const void *in, size_t len, struct edu_buf *out)
{
	if (inflate_with(15 + 32, in, len, out) == 0)	/* zlib or gzip header */
		return 0;
	return inflate_with(-15, in, len, out);		/* raw DEFLATE */
}

int edu_sw_compress(const void *in, size_t len, int level, struct edu_buf *out)
{
	uLongf dlen = compressBound(len);

	out->len = 0;
	if (buf_reserve(out, dlen))
		return -1;
	if (compress2(out->data, &dlen, in, len, level) != Z_OK)
		return -1;
	out->len = dlen;
	return 0;
}

/* --- corpora ---------------------------------------------------------------- */

static uint64_t xorshift(uint64_t *s)
{
	uint64_t x = *s;

	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	return *s = x;
}

static const char *const words[] = {
	"the", "kernel", "driver", "device", "interrupt", "memory", "of", "and",
	"buffer", "stream", "a", "to", "is", "register", "read", "write", "in",
	"process", "queue", "wait", "lock", "data", "compress", "level", "for",
};

const char *edu_corpus_name(enum edu_corpus c)
{
	static const char *const names[] = { "zeros", "text", "logs", "random" };

	return c < EDU_CORPUS_COUNT ? names[c] : "?";
}

void edu_corpus_fill(enum edu_corpus c, uint8_t *dst, size_t len, uint64_t seed)
{
	uint64_t s = seed ? seed : 0x9e3779b97f4a7c15ull;
	size_t i = 0;

	switch (c) {
	case EDU_CORPUS_ZEROS:
		memset(dst, 0, len);
		return;
	case EDU_CORPUS_RANDOM:
		for (; i < len; i++)
			dst[i] = (uint8_t)xorshift(&s);
		return;
	case EDU_CORPUS_TEXT:
		while (i < len) {
			const char *w = words[xorshift(&s) % (sizeof(words) / sizeof(*words))];
			size_t wl = strlen(w);

			for (size_t k = 0; k < wl && i < len; k++)
				dst[i++] = w[k];
			if (i < len)
				dst[i++] = (xorshift(&s) % 12) ? ' ' : '\n';
		}
		return;
	case EDU_CORPUS_LOGS: {
		static const char *const lvl[] = { "INFO", "WARN", "DEBUG", "ERROR" };
		uint64_t t = 1700000000;
		char line[160];

		while (i < len) {
			int n;

			t += xorshift(&s) % 3;
			n = snprintf(line, sizeof(line),
				     "%llu %s edu[%u]: req=%llu bytes=%u lat_us=%u\n",
				     (unsigned long long)t, lvl[xorshift(&s) % 4],
				     (unsigned)(xorshift(&s) % 64),
				     (unsigned long long)(xorshift(&s) % 100000),
				     (unsigned)(xorshift(&s) % 65536),
				     (unsigned)(xorshift(&s) % 5000));
			for (int k = 0; k < n && i < len; k++)
				dst[i++] = line[k];
		}
		return;
	}
	default:
		memset(dst, 0, len);
	}
}

long long edu_sysfs_read(const char *path)
{
	FILE *f = fopen(path, "r");
	long long v;

	if (!f)
		return -1;
	if (fscanf(f, "%lld", &v) != 1)
		v = -1;
	fclose(f);
	return v;
}
