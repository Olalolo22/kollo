#include "file.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

static const char MAGIC[8] = "kollo\0\0\1";

// CRC-32C, eight bytes at a time.
static u32 crc_table[8][256];

__attribute__((constructor)) static void crc_init(void) {
	for (u32 i = 0; i < 256; i++) {
		u32 c = i;
		for (int k = 0; k < 8; k++)
			c = c & 1 ? c >> 1 ^ 0x82f63b78 : c >> 1;
		crc_table[0][i] = c;
	}
	for (u32 i = 0; i < 256; i++)
		for (int k = 1; k < 8; k++)
			crc_table[k][i] = crc_table[k - 1][i] >> 8 ^ crc_table[0][crc_table[k - 1][i] & 255];
}

static u32 crc(u32 c, const void *data, size_t n) {
	const u8 *p = data;
	c = ~c;
	for (; n >= 8; n -= 8, p += 8) {
		u64 w;
		memcpy(&w, p, 8);
		w ^= c;
		c = 0;
		for (int k = 0; k < 8; k++)
			c ^= crc_table[7 - k][w >> 8 * k & 255];
	}
	while (n--)
		c = c >> 8 ^ crc_table[0][(c ^ *p++) & 255];
	return ~c;
}

// The sum covers the number and the length as well as the records. Without
// them, a run of zeros looks like a perfectly good empty frame.
static u32 frame_sum(const struct frame *f, const char *records) {
	u32 c = crc(0, &f->number, sizeof f->number);
	c = crc(c, &f->len, sizeof f->len);
	return crc(c, records, f->len);
}

static u32 head_sum(const struct head *h) { return crc(0, h, offsetof(struct head, sum)); }

struct head head_new(enum kind kind, u64 number) {
	struct head h = {.kind = kind, .number = number};
	memcpy(h.magic, MAGIC, sizeof MAGIC);
	while (!h.mark) // zero is what an unwritten frame starts with
		random_bytes(&h.mark, sizeof h.mark);
	return h;
}

int head_write(int fd, struct head h) {
	h.sum = head_sum(&h);
	return write_at(fd, (char *)&h, sizeof h, 0);
}

int write_at(int fd, const char *p, size_t n, u64 at) {
	while (n) {
		ssize_t put = pwrite(fd, p, n, at);
		if (put < 0 && errno != EINTR)
			return errno;
		if (put > 0) {
			p += put;
			n -= put;
			at += put;
		}
	}
	return 0;
}

void record_add(struct buf *b, const char *key, u32 klen, const char *val, u32 vlen) {
	char *p = buf_room(b, RECORD_SIZE + (size_t)klen + vlen);
	memcpy(p, &klen, 4);
	memcpy(p + 4, &vlen, 4);
	memcpy(p + 8, key, klen);
	memcpy(p + 8 + klen, val, vlen);
	b->len += RECORD_SIZE + (size_t)klen + vlen;
}

void frame_begin(struct buf *b) {
	b->len = 0;
	buf_room(b, FRAME_SIZE);
	b->len = FRAME_SIZE;
}

void frame_finish(struct buf *b, u64 mark, u64 number) {
	struct frame f = {.mark = mark, .number = number, .len = b->len - FRAME_SIZE};
	f.sum = frame_sum(&f, b->p + FRAME_SIZE);
	memcpy(b->p, &f, sizeof f);
	size_t pad = frame_bytes(f.len) - b->len;
	memset(buf_room(b, pad), 0, pad);
	b->len += pad;
}

// ahead makes sure the next n bytes of the file are in memory.
static bool ahead(struct reader *r, size_t n) {
	struct buf *b = &r->b;
	if (b->len - r->pos >= n)
		return true;
	memmove(b->p, b->p + r->pos, b->len - r->pos);
	b->len -= r->pos;
	r->pos = 0;
	size_t want = n > 1 << 20 ? n : 1 << 20;
	buf_room(b, want);
	while (b->len < n) {
		ssize_t got = pread(r->fd, b->p + b->len, b->cap - b->len, r->at);
		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0) {
			r->err = got ? errno : 0;
			return false;
		}
		b->len += got;
		r->at += got;
	}
	return true;
}

int reader_open(struct reader *r, int dir, const char *name, enum kind kind, u64 number) {
	*r = (struct reader){.fd = openat(dir, name, O_RDONLY | O_CLOEXEC)};
	if (r->fd < 0)
		return errno;
	if (!ahead(r, HEAD_SIZE)) {
		int err = r->err ? r->err : -1;
		reader_close(r);
		return err;
	}
	memcpy(&r->head, r->b.p, HEAD_SIZE);
	r->pos = HEAD_SIZE;
	if (memcmp(r->head.magic, MAGIC, sizeof MAGIC) || r->head.sum != head_sum(&r->head) ||
	    r->head.kind != kind || r->head.number != number) {
		reader_close(r);
		return -1;
	}
	return 0;
}

void reader_close(struct reader *r) {
	if (r->fd >= 0)
		close(r->fd);
	r->fd = -1;
	buf_free(&r->b);
}

// whole checks for a complete frame right where we are.
static bool whole(struct reader *r, struct frame *f) {
	if (!ahead(r, FRAME_SIZE))
		return false;
	memcpy(f, r->b.p + r->pos, sizeof *f);
	return f->mark == r->head.mark && f->len <= MAX_RECORDS && ahead(r, FRAME_SIZE + f->len) &&
	       f->sum == frame_sum(f, r->b.p + r->pos + FRAME_SIZE);
}

bool frame_next(struct reader *r, u64 number, const char **records, size_t *len) {
	struct frame f;
	if (!whole(r, &f) || f.number != number || !ahead(r, frame_bytes(f.len)))
		return false;
	*records = r->b.p + r->pos + FRAME_SIZE;
	*len = f.len;
	r->pos += frame_bytes(f.len);
	return true;
}

bool frame_later(struct reader *r, u64 number) {
	struct frame f;
	for (; ahead(r, FRAME_SIZE); r->pos += 8)
		if (whole(r, &f) && f.number >= number)
			return true;
	return false;
}

bool record_next(const char **p, size_t *len, struct record *out, bool *bad) {
	*bad = false;
	if (!*len)
		return false;
	if (*len < RECORD_SIZE) {
		*bad = true;
		return false;
	}
	memcpy(&out->klen, *p, 4);
	memcpy(&out->vlen, *p + 4, 4);
	size_t size = RECORD_SIZE + (size_t)out->klen + out->vlen;
	if (*len < size) {
		*bad = true;
		return false;
	}
	out->key = *p + RECORD_SIZE;
	out->val = out->key + out->klen;
	*p += size;
	*len -= size;
	return true;
}
