// The hash table that holds everything.
//
// It grows one slot at a time (linear hashing). Every new key splits one slot
// in two, so the work of growing is spread evenly and there is never a moment
// when the whole table has to move.
#pragma once
#include "base.h"

struct entry {
	struct entry *next;
	u64 hash;
	u64 version; // which write touched it last, see journal.h
	u32 klen, vlen;
	char data[]; // the key, then the value
};

struct table {
	struct entry **slot;
	size_t reserved;   // slots we have address space for
	size_t low, split; // slots before split have been divided, the rest not yet
	size_t count;
	u8 seed[16];
};

void table_init(struct table *t);
void table_free(struct table *t);
struct entry *table_find(const struct table *t, const char *key, u32 klen);
void table_set(struct table *t, const char *key, u32 klen, const char *val, u32 vlen, u64 version);

static inline const char *entry_value(const struct entry *e) { return e->data + e->klen; }
static inline size_t table_slots(const struct table *t) { return t->low + t->split; }
