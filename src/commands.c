#include "commands.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "file.h"
#include "journal.h"

enum { MAX_WATCH = 1024 };

struct table table;

// The newest write that the reply being built gives away. If a reply shows
// something that isn't on disk yet, the reply has to wait too. Otherwise a
// client could act on a value that a power cut then takes back.
static u64 seen;

static struct entry *find(const struct arg *key) {
	struct entry *e = table_find(&table, key->p, key->n);
	if (e && e->version > seen)
		seen = e->version;
	return e;
}

static void put(const struct arg *key, const char *val, u32 n) {
	seen = journal_set(key->p, key->n, val, n);
	table_set(&table, key->p, key->n, val, n, seen);
}

static void ping(struct client *c, const struct arg *v, int n) {
	if (n == 1)
		reply(&c->out, "+PONG");
	else if (n > 2)
		reply(&c->out, "-ERR wrong number of arguments for 'ping' command");
	else
		reply_bulk(&c->out, v[1].p, v[1].n);
}

static void get(struct client *c, const struct arg *v, int n) {
	(void)n;
	const struct entry *e = find(&v[1]);
	if (e)
		reply_bulk(&c->out, entry_value(e), e->vlen);
	else
		reply(&c->out, "$-1");
}

static void set(struct client *c, const struct arg *v, int n) {
	if (n == 4 && (v[3].n != 2 || strncasecmp(v[3].p, "nx", 2))) {
		reply(&c->out, "-ERR syntax error, kollo only knows SET key value [NX]");
		return;
	}
	if (n == 4 && find(&v[1])) {
		reply(&c->out, "$-1");
		return;
	}
	put(&v[1], v[2].p, v[2].n);
	reply(&c->out, "+OK");
}

static void incrby(struct client *c, const struct arg *v, int n) {
	(void)n;
	int64_t add, now = 0;
	const struct entry *e = find(&v[1]);
	if (!parse_int(v[2].p, v[2].n, &add) || (e && !parse_int(entry_value(e), e->vlen, &now))) {
		reply(&c->out, "-ERR value is not an integer or out of range");
		return;
	}
	if (__builtin_add_overflow(now, add, &now)) {
		reply(&c->out, "-ERR increment or decrement would overflow");
		return;
	}
	char text[24];
	put(&v[1], text, sprintf(text, "%lld", (long long)now));
	reply_int(&c->out, now);
}

static void forget_watches(struct client *c) {
	while (c->watching)
		free(c->watch[--c->watching].key);
}

static void watch(struct client *c, const struct arg *v, int n) {
	if (c->multi) {
		reply(&c->out, "-ERR WATCH inside MULTI is not allowed");
		return;
	}
	for (int i = 1; i < n; i++) {
		int k = 0;
		while (k < c->watching &&
		       (c->watch[k].klen != v[i].n || memcmp(c->watch[k].key, v[i].p, v[i].n)))
			k++;
		if (k < c->watching)
			continue; // the first look is the one that counts
		if (c->watching == MAX_WATCH) {
			reply(&c->out, "-ERR kollo watches at most 1024 keys at a time");
			return;
		}
		if (!c->watch)
			c->watch = must(malloc(MAX_WATCH * sizeof *c->watch));
		const struct entry *e = table_find(&table, v[i].p, v[i].n);
		struct watch *w = &c->watch[c->watching++];
		*w = (struct watch){must(malloc(v[i].n + 1)), v[i].n, e ? e->version : 0};
		memcpy(w->key, v[i].p, v[i].n);
	}
	reply(&c->out, "+OK");
}

static void unwatch(struct client *c, const struct arg *v, int n) {
	(void)v, (void)n;
	forget_watches(c);
	reply(&c->out, "+OK");
}

static void multi(struct client *c, const struct arg *v, int n) {
	(void)v, (void)n;
	if (c->multi) {
		reply(&c->out, "-ERR MULTI calls can not be nested");
		return;
	}
	c->multi = true;
	reply(&c->out, "+OK");
}

static void end_transaction(struct client *c) {
	forget_watches(c);
	c->multi = c->spoiled = false;
	c->queued = 0;
	c->queue_cost = 0;
	buf_free(&c->queue);
}

static void exec(struct client *c, const struct arg *v, int n);

static const struct command {
	const char *name;
	void (*run)(struct client *c, const struct arg *v, int n);
	int least, most; // words, counting the name
	bool at_once;    // runs even between MULTI and EXEC
} commands[] = {
    {"ping", ping, 1, MAX_ARGS, false}, // Redis only counts the words when it runs
    {"get", get, 2, 2, false},
    {"set", set, 3, 4, false},
    {"incrby", incrby, 3, 3, false},
    {"watch", watch, 2, MAX_ARGS, true},
    {"unwatch", unwatch, 1, 1, false},
    {"multi", multi, 1, 1, true},
    {"exec", exec, 1, 1, true},
};

static const struct command *lookup(const struct arg *name) {
	for (size_t i = 0; i < sizeof commands / sizeof *commands; i++)
		if (strlen(commands[i].name) == name->n && !strncasecmp(commands[i].name, name->p, name->n))
			return &commands[i];
	return NULL;
}

// cost is the most bytes of records a command can need.
static size_t cost(const struct command *cmd, const struct arg *v) {
	if (cmd->run == set)
		return RECORD_SIZE + (size_t)v[1].n + v[2].n;
	if (cmd->run == incrby)
		return RECORD_SIZE + (size_t)v[1].n + 20;
	return 0;
}

// Queued commands are stored as: how many words, then each word's length and
// bytes.
static void queue_add(struct client *c, const struct arg *v, int n) {
	buf_add(&c->queue, &n, sizeof n);
	for (int i = 0; i < n; i++) {
		buf_add(&c->queue, &v[i].n, sizeof v[i].n);
		buf_add(&c->queue, v[i].p, v[i].n);
	}
	c->queued++;
}

static const char *queue_next(const char *p, struct arg *v, int *n) {
	memcpy(n, p, sizeof *n);
	p += sizeof *n;
	for (int i = 0; i < *n; i++) {
		memcpy(&v[i].n, p, sizeof v[i].n);
		v[i].p = p + sizeof v[i].n;
		p = v[i].p + v[i].n;
	}
	return p;
}

// All of a transaction's records go into one frame, and a frame is either on
// disk or it isn't. That is what makes it all or nothing in a crash.
static void exec(struct client *c, const struct arg *v, int n) {
	(void)v, (void)n;
	if (!c->multi) {
		reply(&c->out, "-ERR EXEC without MULTI");
		return;
	}
	bool changed = false;
	for (int i = 0; i < c->watching; i++) {
		const struct entry *e = find(&(struct arg){c->watch[i].key, c->watch[i].klen});
		changed |= (e ? e->version : 0) != c->watch[i].version;
	}
	if (c->spoiled) {
		reply(&c->out, "-EXECABORT Transaction discarded because of previous errors.");
	} else if (changed) {
		reply(&c->out, "*-1");
	} else {
		reply_list(&c->out, c->queued);
		static struct arg words[MAX_ARGS];
		const char *p = c->queue.p;
		for (int i = 0; i < c->queued; i++) {
			int count;
			p = queue_next(p, words, &count);
			lookup(&words[0])->run(c, words, count);
		}
	}
	end_transaction(c);
}

// hold keeps the output from this byte on until the version is on disk.
static void hold(struct client *c, size_t from, u64 version) {
	u64 frame = journal_frame(version);
	if (!frame || (c->gates && c->gate[c->gates - 1].frame >= frame))
		return;
	assert(c->gates < 2);
	c->gate[c->gates++] = (struct gate){from, frame};
}

void client_release(struct client *c) {
	while (c->gates && c->gate[0].frame <= journal_saved()) {
		c->gate[0] = c->gate[1];
		c->gates--;
	}
}

bool client_run(struct client *c, const struct arg *v, int n) {
	size_t from = c->out.len;
	seen = 0;
	const struct command *cmd = lookup(&v[0]);
	if (!cmd || n < cmd->least || n > cmd->most) {
		char line[128];
		if (!cmd)
			snprintf(line, sizeof line, "-ERR unknown command, kollo has eight: PING GET SET INCRBY "
			                            "WATCH UNWATCH MULTI EXEC");
		else if (cmd->run == set && n > cmd->most)
			snprintf(line, sizeof line, "-ERR syntax error, kollo only knows SET key value [NX]");
		else
			snprintf(line, sizeof line, "-ERR wrong number of arguments for '%s' command", cmd->name);
		c->spoiled |= c->multi;
		if (cmd && cmd->run == exec) { // however it's spelled, EXEC ends it
			snprintf(line, sizeof line, "-EXECABORT Transaction discarded because of: "
			                            "wrong number of arguments for 'exec' command");
			end_transaction(c);
		}
		reply(&c->out, line);
		return true;
	}
	// Until everything is back, "no such key" would be a lie, so say nothing.
	// MULTI and EXEC still count: if loading ends in the middle of a
	// transaction, the second half must not run on its own.
	if (!journal_loaded() && cmd->run != multi && cmd->run != exec) {
		c->spoiled |= c->multi;
		reply(&c->out, "-LOADING kollo is loading the dataset in memory");
		return true;
	}
	size_t need = cmd->run == exec && !c->spoiled ? c->queue_cost : cost(cmd, v);
	if (c->multi && !cmd->at_once) {
		if (c->queue.len > MAX_COMMAND) {
			c->spoiled = true;
			reply(&c->out, "-ERR the transaction is too big");
			return true;
		}
		c->queue_cost += need;
		queue_add(c, v, n);
		reply(&c->out, "+QUEUED");
		return true;
	}
	if (need) {
		enum room room = journal_room(need);
		if (room == ROOM_SOON)
			return false;
		if (room != ROOM_YES) {
			reply(&c->out, room == ROOM_NONE ? "-MISCONF the disk is full, so nothing was changed"
			                                 : "-ERR too big to save in one go, so nothing was changed");
			if (cmd->run == exec)
				end_transaction(c);
			return true;
		}
	}
	cmd->run(c, v, n);
	hold(c, from, seen);
	return true;
}

void client_free(struct client *c) {
	forget_watches(c);
	free(c->watch);
	buf_free(&c->queue);
	buf_free(&c->out);
}
