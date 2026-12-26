#include "table.h"

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

// SipHash-1-3 with a random seed. Keys come from strangers, and with a
// predictable hash they could pick keys that all land in one slot.
static u64 hash(const u8 seed[16], const char *p, size_t n) {
	u64 k0, k1, m;
	memcpy(&k0, seed, 8);
	memcpy(&k1, seed + 8, 8);
	u64 a = k0 ^ 0x736f6d6570736575, b = k1 ^ 0x646f72616e646f6d;
	u64 c = k0 ^ 0x6c7967656e657261, d = k1 ^ 0x7465646279746573;
#define ROTL(x, r) ((x) << (r) | (x) >> (64 - (r)))
#define ROUND()                                                                                    \
	(a += b, b = ROTL(b, 13) ^ a, a = ROTL(a, 32), c += d, d = ROTL(d, 16) ^ c, a += d,            \
	 d = ROTL(d, 21) ^ a, c += b, b = ROTL(b, 17) ^ c, c = ROTL(c, 32))
	u64 last = (u64)n << 56;
	for (; n >= 8; n -= 8, p += 8) {
		memcpy(&m, p, 8);
		d ^= m;
		ROUND();
		a ^= m;
	}
	m = 0;
	memcpy(&m, p, n);
	last |= m;
	d ^= last;
	ROUND();
	a ^= last;
	c ^= 0xff;
	ROUND();
	ROUND();
	ROUND();
	return a ^ b ^ c ^ d;
}

// table_init asks for address space for four billion slots. Linux only hands
// out real memory for the parts we touch, so an empty table costs next to
// nothing and the array never has to be copied somewhere bigger.
void table_init(struct table *t) {
	*t = (struct table){.reserved = (size_t)1 << 32, .low = 1024};
	random_bytes(t->seed, sizeof t->seed);
	for (;; t->reserved /= 2) {
		t->slot = mmap(NULL, t->reserved * sizeof *t->slot, PROT_READ | PROT_WRITE,
		               MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (t->slot != MAP_FAILED)
			return;
		if (t->reserved <= t->low * 2) // some systems don't allow big promises
			die("out of memory");
	}
}

void table_free(struct table *t) {
	for (size_t i = 0; i < table_slots(t); i++)
		for (struct entry *e = t->slot[i], *next; e; e = next) {
			next = e->next;
			free(e);
		}
	munmap(t->slot, t->reserved * sizeof *t->slot);
}

static size_t place(const struct table *t, u64 h) {
	size_t i = h & (t->low - 1);
	return i < t->split ? h & (2 * t->low - 1) : i;
}

// look returns the link that points at the key, or the empty link at the end
// of the chain where it would go.
static struct entry **look(const struct table *t, const char *key, u32 klen, u64 h) {
	struct entry **at = &t->slot[place(t, h)];
	for (; *at; at = &(*at)->next)
		if ((*at)->hash == h && (*at)->klen == klen && !memcmp((*at)->data, key, klen))
			break;
	return at;
}

struct entry *table_find(const struct table *t, const char *key, u32 klen) {
	return *look(t, key, klen, hash(t->seed, key, klen));
}

// grow divides the next slot in line between itself and a new one at the end.
static void grow(struct table *t) {
	if (table_slots(t) == t->reserved)
		return; // out of address space: chains get longer, nothing breaks
	struct entry *e = t->slot[t->split], *next;
	struct entry **stay = &t->slot[t->split], **move = &t->slot[t->split + t->low];
	for (; e; e = next) {
		next = e->next;
		struct entry ***to = e->hash & t->low ? &move : &stay;
		**to = e;
		*to = &e->next;
	}
	*stay = *move = NULL;
	if (++t->split == t->low) {
		t->low *= 2;
		t->split = 0;
	}
}

void table_set(struct table *t, const char *key, u32 klen, const char *val, u32 vlen, u64 version) {
	u64 h = hash(t->seed, key, klen);
	struct entry **at = look(t, key, klen, h), *e = *at;
	bool fresh = !e;
	if (fresh || e->vlen != vlen)
		*at = e = must(realloc(e, sizeof *e + klen + vlen));
	if (fresh) {
		e->next = NULL;
		e->hash = h;
		e->klen = klen;
		memcpy(e->data, key, klen);
	}
	e->vlen = vlen;
	e->version = version;
	memcpy(e->data + klen, val, vlen);
	if (fresh && ++t->count > table_slots(t))
		grow(t);
}
