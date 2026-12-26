#include "resp.h"

#include <stdio.h>
#include <string.h>

bool parse_int(const char *p, size_t n, int64_t *out) {
	bool minus = n && *p == '-';
	size_t i = minus;
	if (n == i || n > 20)
		return false;
	if (p[i] == '0') {
		*out = 0;
		return n == 1;
	}
	u64 v = 0;
	for (; i < n; i++) {
		unsigned digit = (unsigned char)p[i] - '0';
		if (digit > 9 || __builtin_mul_overflow(v, (u64)10, &v) || __builtin_add_overflow(v, digit, &v))
			return false;
	}
	if (v > (u64)INT64_MAX + minus)
		return false;
	*out = minus ? (int64_t)-v : (int64_t)v;
	return true;
}

// Commands typed by hand: words with spaces between them.
static enum parsed parse_inline(const char *p, size_t len, struct arg *args, int *n, size_t *used,
                                const char **why) {
	const char *end = memchr(p, '\n', len < MAX_INLINE ? len : MAX_INLINE);
	if (!end) {
		*why = "-ERR Protocol error: too big inline request";
		return len < MAX_INLINE ? UNFINISHED : NONSENSE;
	}
	*used = end - p + 1;
	if (end > p && end[-1] == '\r')
		end--;
	for (*n = 0;;) {
		while (p < end && (*p == ' ' || *p == '\t'))
			p++;
		if (p == end)
			return PARSED;
		const char *word = p;
		for (; p < end && *p != ' ' && *p != '\t'; p++)
			if (*p == '"' || *p == '\'') {
				*why = "-ERR Protocol error: kollo doesn't do quotes in typed commands";
				return NONSENSE;
			}
		if (*n == MAX_ARGS) {
			*why = "-ERR Protocol error: too many words";
			return NONSENSE;
		}
		args[(*n)++] = (struct arg){word, p - word};
	}
}

// line_int reads a number and its line ending.
static enum parsed line_int(const char *p, size_t len, size_t *at, int64_t *out) {
	enum { LONGEST = 32 };
	size_t left = len - *at;
	const char *from = p + *at, *end = memchr(from, '\r', left < LONGEST ? left : LONGEST);
	if (!end)
		return left < LONGEST ? UNFINISHED : NONSENSE;
	if (end + 1 == p + len)
		return UNFINISHED;
	if (end[1] != '\n' || !parse_int(from, end - from, out))
		return NONSENSE;
	*at = end + 2 - p;
	return PARSED;
}

enum parsed parse(const char *p, size_t len, struct arg args[MAX_ARGS], int *n, size_t *used,
                  const char **why) {
	*n = 0;
	if (!len)
		return UNFINISHED;
	if (*p != '*')
		return parse_inline(p, len, args, n, used, why);
	size_t at = 1;
	int64_t count, size;
	enum parsed got = line_int(p, len, &at, &count);
	if (got == PARSED && count > MAX_ARGS)
		got = NONSENSE;
	if (got != PARSED) {
		*why = "-ERR Protocol error: invalid multibulk length";
		return got;
	}
	for (; *n < count; (*n)++) {
		if (at == len)
			return UNFINISHED;
		if (p[at] != '$') {
			*why = "-ERR Protocol error: expected '$'";
			return NONSENSE;
		}
		at++;
		got = line_int(p, len, &at, &size);
		if (got == PARSED && (size < 0 || size > MAX_ARG || at + size > MAX_COMMAND))
			got = NONSENSE;
		if (got != PARSED) {
			*why = "-ERR Protocol error: invalid bulk length";
			return got;
		}
		if (len - at < (size_t)size + 2)
			return UNFINISHED;
		if (memcmp(p + at + size, "\r\n", 2)) {
			*why = "-ERR Protocol error: a word was longer than it said";
			return NONSENSE;
		}
		args[*n] = (struct arg){p + at, size};
		at += size + 2;
	}
	*used = at;
	return PARSED;
}

void reply(struct buf *b, const char *line) {
	buf_add(b, line, strlen(line));
	buf_add(b, "\r\n", 2);
}

static void reply_head(struct buf *b, char kind, long long n) {
	b->len += snprintf(buf_room(b, 32), 32, "%c%lld\r\n", kind, n);
}

void reply_int(struct buf *b, int64_t n) { reply_head(b, ':', n); }
void reply_list(struct buf *b, int n) { reply_head(b, '*', n); }

void reply_bulk(struct buf *b, const char *p, u32 n) {
	reply_head(b, '$', n);
	buf_add(b, p, n);
	buf_add(b, "\r\n", 2);
}
