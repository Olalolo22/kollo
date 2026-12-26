// Fills the table while checking it against the truth, then fills another one
// against the clock to find the worst pause a single new key can cause.
//
//	table_test [keys]
#include "../../src/table.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static int by_size(const void *a, const void *b) {
	float x = *(const float *)a, y = *(const float *)b;
	return (x > y) - (x < y);
}

static void put(struct table *t, size_t i, const char *val) {
	char key[32];
	int k = sprintf(key, "key:%zu", i);
	table_set(t, key, k, val, strlen(val), 1);
}

static void expect(const struct table *t, size_t i, const char *want) {
	char key[32];
	int k = sprintf(key, "key:%zu", i);
	const struct entry *e = table_find(t, key, k);
	if (!e || e->vlen != strlen(want) || memcmp(entry_value(e), want, e->vlen))
		die("key %zu is missing or wrong with %zu keys in the table", i, t->count);
}

int main(int argc, char **argv) {
	size_t n = argc > 1 ? strtoull(argv[1], NULL, 10) : 300000;
	struct table t;
	char val[32];

	// Read a random older key after every insert, so one that goes missing
	// half way through a round of growing can't hide.
	table_init(&t);
	size_t some = n < 300000 ? n : 300000;
	for (size_t i = 0; i < some; i++) {
		sprintf(val, "%zu", i);
		put(&t, i, val);
		size_t r = (size_t)rand() % (i + 1);
		sprintf(val, "%zu", r);
		expect(&t, r, val);
	}
	for (size_t i = 0; i < some; i++)
		put(&t, i, "a longer value than before");
	for (size_t i = 0; i < some; i++)
		expect(&t, i, "a longer value than before");
	if (t.count != some)
		die("%zu keys in the table, expected %zu", t.count, some);
	size_t seen = 0, longest = 0;
	for (size_t s = 0; s < table_slots(&t); s++) {
		size_t chain = 0;
		for (struct entry *e = t.slot[s]; e; e = e->next)
			chain++;
		seen += chain;
		longest = chain > longest ? chain : longest;
	}
	if (seen != some)
		die("walking the slots finds %zu keys, expected %zu", seen, some);
	table_free(&t);
	printf("%zu keys: all there after every step of growing, longest chain %zu\n", some, longest);

	table_init(&t);
	float *took = must(calloc(n, sizeof *took));
	for (size_t i = 0; i < n; i++) {
		double at = now();
		put(&t, i, "https://example.com/a/page");
		took[i] = now() - at;
	}
	enum { ASK = 1000000 };
	char(*ask)[24] = must(malloc(ASK * sizeof *ask));
	for (size_t i = 0; i < ASK; i++)
		sprintf(ask[i], "key:%zu", (size_t)rand() % n);
	double at = now();
	for (size_t i = 0; i < ASK; i++)
		if (!table_find(&t, ask[i], strlen(ask[i])))
			die("%s is missing", ask[i]);
	double lookup = (now() - at) * 1e6 / ASK;
	qsort(took, n, sizeof *took, by_size);
	printf("%zu keys: insert typically %.4f ms, worst %.3f ms; lookup %.0f ns\n", n, took[n / 2],
	       took[n - 1], lookup);
	table_free(&t);
	free(took);
	free(ask);
}
