// The eight commands, and what kollo remembers about each client between them.
#pragma once
#include "resp.h"
#include "table.h"

// From this byte of the output on, nothing may be sent until that frame is on
// disk.
struct gate {
	size_t from;
	u64 frame;
};

struct watch {
	char *key;
	u32 klen;
	u64 version; // 0 if the key didn't exist
};

struct client {
	struct buf out;
	// A reply can only depend on the frame being saved or the one being
	// filled, so there are never more than two gates.
	struct gate gate[2];
	int gates;

	bool multi;       // between MULTI and EXEC
	bool spoiled;     // one of the queued commands was refused
	struct buf queue; // the queued commands, back to back
	int queued;
	size_t queue_cost; // most bytes of records they can need

	struct watch *watch;
	int watching;
};

extern struct table table;

// client_run runs one command and adds the reply to c->out. It returns false,
// having done nothing at all, if the command has to wait for the disk to catch
// up. Try the same command again after the next journal_collect.
bool client_run(struct client *c, const struct arg *v, int n);

// client_release opens the gates for frames that are on disk by now.
void client_release(struct client *c);

// client_sendable is how much of the output may leave.
static inline size_t client_sendable(const struct client *c) {
	return c->gates ? c->gate[0].from : c->out.len;
}

void client_free(struct client *c);
