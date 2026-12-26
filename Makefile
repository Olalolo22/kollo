CC     ?= cc
CFLAGS ?= -O2 -g
FLAGS   = -std=c11 -D_GNU_SOURCE -Wall -Wextra -Wshadow -pthread $(CFLAGS)
HEADERS = $(wildcard src/*.h)

build/table_test: test/table_test.c src/table.c src/base.c $(HEADERS)
	@mkdir -p build
	$(CC) $(FLAGS) -o $@ $(filter %.c,$^)
