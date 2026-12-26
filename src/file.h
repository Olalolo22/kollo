// How kollo's files look on disk. There are two kinds, built the same way.
//
//	log       every write since the last tidy-up, in order
//	snapshot  the last value of every key, as of some point in the log
//
// Both start with a head, followed by frames. A frame is one trip to the disk
// and carries a checksum, so after a crash it is either all there or it
// doesn't count. That is also what makes a transaction all or nothing.
//
// Inside a frame are records: "this key now has this value". They never say
// "add 3", so reading one twice does no harm.
#pragma once
#include "base.h"

enum {
	HEAD_SIZE = 64,
	FRAME_SIZE = 24,             // what a frame costs on top of its records
	RECORD_SIZE = 8,             // what a record costs on top of its key and value
	MAX_RECORDS = 16 << 20,      // most bytes of records in one frame
};

enum kind { LOG = 1, SNAPSHOT = 2 };

struct head {
	char magic[8];
	u64 kind;
	u64 number; // log 7 is the seventh log; snapshot 7 holds logs 1 to 7
	u64 mark;   // random, and every frame in the file starts with it
	u64 upto;   // snapshot: the last log frame it includes
	u64 frames; // snapshot: how many frames it has
	u32 unused[3];
	u32 sum;
};

struct frame {
	u64 mark;
	u64 number; // log frames count up for ever, across files
	u32 len;
	u32 sum;
};

_Static_assert(sizeof(struct head) == HEAD_SIZE && sizeof(struct frame) == FRAME_SIZE, "no gaps");

struct record {
	const char *key, *val;
	u32 klen, vlen;
};

// Frames start on a multiple of eight, so a search for them can take big steps.
static inline size_t frame_bytes(size_t records) { return (FRAME_SIZE + records + 7) & ~(size_t)7; }

// Writing. Every function here returns 0 or an errno.
struct head head_new(enum kind kind, u64 number);
int head_write(int fd, struct head h);
int write_at(int fd, const char *p, size_t n, u64 at);
void record_add(struct buf *b, const char *key, u32 klen, const char *val, u32 vlen);

// A frame is built in a buf that begins with FRAME_SIZE bytes left free.
void frame_begin(struct buf *b);
void frame_finish(struct buf *b, u64 mark, u64 number);

// Reading.
struct reader {
	int fd;
	int err; // set if the disk refused to give us something
	struct head head;
	struct buf b;
	size_t pos; // how far into b we are
	u64 at;   // where in the file b ends
};

// reader_open returns 0, an errno, or -1 if the file isn't what it should be.
int reader_open(struct reader *r, int dir, const char *name, enum kind kind, u64 number);
void reader_close(struct reader *r);

// frame_next finds the frame with this number if it comes next and is whole.
// The records stay valid until the next call.
bool frame_next(struct reader *r, u64 number, const char **records, size_t *len);

// frame_later looks through the rest of the file for any whole frame with this
// number or a higher one.
bool frame_later(struct reader *r, u64 number);

// reader_offset is where the next frame would start.
static inline u64 reader_offset(const struct reader *r) { return r->at - (r->b.len - r->pos); }

// record_next takes one record off the front of *p. It returns false at the
// end, and also sets *bad if what's there makes no sense.
bool record_next(const char **p, size_t *len, struct record *out, bool *bad);
