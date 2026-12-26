// Small things every file needs.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;

// The files on disk hold numbers the way this machine keeps them in memory.
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "kollo's files are little-endian");

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
_Noreturn void die(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// must passes a fresh allocation through, or stops the program.
void *must(void *p);
void random_bytes(void *p, size_t n);

// buf is a string that grows.
struct buf {
	char *p;
	size_t len, cap;
};

// buf_room makes space for n more bytes and returns where they go. It doesn't
// count them as added: do that by raising len.
char *buf_room(struct buf *b, size_t n);
void buf_add(struct buf *b, const void *p, size_t n);
void buf_drop(struct buf *b, size_t n); // takes the first n bytes away
void buf_free(struct buf *b);
