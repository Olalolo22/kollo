CC     ?= cc
CFLAGS ?= -O2 -g
FLAGS   = -std=c11 -D_GNU_SOURCE -Wall -Wextra -Wshadow -pthread $(CFLAGS)
HEADERS = $(wildcard src/*.h)

kollo: $(wildcard src/*.c) $(HEADERS)
	$(CC) $(FLAGS) -o $@ $(filter %.c,$^)

build/table_test: test/c/table_test.c src/table.c src/base.c $(HEADERS)
	@mkdir -p build
	$(CC) $(FLAGS) -o $@ $(filter %.c,$^)

build/load: test/c/load.c
	@mkdir -p build
	$(CC) $(FLAGS) -o $@ $<

build/fakedisk.so: test/c/fakedisk.c
	@mkdir -p build
	$(CC) $(FLAGS) -shared -fPIC -o $@ $< -ldl

# The same program with the compiler's own checks built in: one build that
# notices bad memory use, one that notices threads getting in each other's way.
build/kollo-memory: $(wildcard src/*.c) $(HEADERS)
	@mkdir -p build
	$(CC) $(FLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -o $@ $(filter %.c,$^)

build/kollo-threads: $(wildcard src/*.c) $(HEADERS)
	@mkdir -p build
	$(CC) $(FLAGS) -O1 -fsanitize=thread -o $@ $(filter %.c,$^)
