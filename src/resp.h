// The Redis protocol: reading commands and writing replies.
#pragma once
#include "base.h"

enum {
	MAX_ARG = 1 << 20,          // longest key or value
	MAX_ARGS = 1024,            // most words in one command
	MAX_COMMAND = 16 << 20,     // most bytes in one command
	MAX_INLINE = 64 << 10,
};

struct arg {
	const char *p;
	u32 n;
};

enum parsed { PARSED, UNFINISHED, NONSENSE };

// parse reads one command from the start of p. The words end up in args and
// *n says how many. They point into p. A blank line is a command of no words.
// For NONSENSE, *why is what to tell the client before hanging up.
enum parsed parse(const char *p, size_t len, struct arg args[MAX_ARGS], int *n, size_t *used,
                  const char **why);

// parse_int accepts exactly what Redis accepts: no spaces, no plus sign, no
// leading zeros, nothing that doesn't fit.
bool parse_int(const char *p, size_t n, int64_t *out);

void reply(struct buf *b, const char *line); // "+OK", "$-1", "-ERR what happened"
void reply_int(struct buf *b, int64_t n);
void reply_list(struct buf *b, int n);
void reply_bulk(struct buf *b, const char *p, u32 n);
