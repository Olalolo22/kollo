#include "base.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <unistd.h>

static void say(const char *fmt, va_list ap) {
	char line[1024];
	int n = snprintf(line, sizeof line, "kollo: ");
	int m = vsnprintf(line + n, sizeof line - n - 1, fmt, ap);
	n += m < (int)sizeof line - n - 1 ? m : (int)sizeof line - n - 2;
	line[n++] = '\n';
	if (write(2, line, n) < 0) {
		// Nowhere left to complain to.
	}
}

void note(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	say(fmt, ap);
	va_end(ap);
}

// die leaves at once, with no clean-up. Any thread may call it, and the files
// are built so that stopping at any moment is safe.
void die(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	say(fmt, ap);
	va_end(ap);
	_exit(1);
}

void *must(void *p) {
	if (!p)
		die("out of memory");
	return p;
}

void random_bytes(void *p, size_t n) {
	for (char *at = p; n;) {
		ssize_t got = getrandom(at, n, 0);
		if (got < 0 && errno != EINTR)
			die("no random numbers: %s", strerror(errno));
		if (got > 0) {
			at += got;
			n -= got;
		}
	}
}

char *buf_room(struct buf *b, size_t n) {
	if (b->cap - b->len < n) {
		size_t cap = b->cap ? b->cap : 256;
		while (cap - b->len < n)
			cap *= 2;
		b->p = must(realloc(b->p, cap));
		b->cap = cap;
	}
	return b->p + b->len;
}

void buf_add(struct buf *b, const void *p, size_t n) {
	if (!n)
		return;
	memcpy(buf_room(b, n), p, n);
	b->len += n;
}

void buf_drop(struct buf *b, size_t n) {
	if (!n)
		return;
	b->len -= n;
	memmove(b->p, b->p + n, b->len);
}

void buf_free(struct buf *b) {
	free(b->p);
	*b = (struct buf){0};
}
