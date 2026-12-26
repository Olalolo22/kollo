#include "journal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "file.h"

struct log {
	int fd;
	u64 number, mark;
	size_t at; // where the next frame goes
};

// What the threads share. Touch it only while holding the lock.
static struct {
	pthread_mutex_t lock;
	pthread_cond_t for_scribe, for_tidier, for_loop;

	bool loaded;

	// The frame on its way to disk. Leave it alone while busy is set.
	bool busy;
	struct buf *frame;
	struct log to;
	u64 number;

	// The log after this one, made ahead of time.
	bool ready;
	struct log next;
	int trouble; // errno from the last try at making it

	// Finished logs, waiting to be tidied.
	u64 last_log, last_frame;
	size_t bytes;
} shared = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .for_scribe = PTHREAD_COND_INITIALIZER,
    .for_tidier = PTHREAD_COND_INITIALIZER,
    .for_loop = PTHREAD_COND_INITIALIZER,
};

// The last frame on disk. The one thing the loop may look at without the lock.
static _Atomic u64 landed;

// Set once, before the threads start.
static int dir, wake;
static size_t log_size;

static void ring(void) {
	u64 one = 1;
	if (write(wake, &one, sizeof one) < 0) {
		// Only fails if the bell is already ringing.
	}
}

// ---- The scribe ----

static void *scribe(void *unused) {
	(void)unused;
	pthread_mutex_lock(&shared.lock);
	for (;;) {
		while (!shared.busy)
			pthread_cond_wait(&shared.for_scribe, &shared.lock);
		struct buf *b = shared.frame;
		struct log to = shared.to;
		u64 number = shared.number;
		pthread_mutex_unlock(&shared.lock);

		frame_finish(b, to.mark, number);
		int err = write_at(to.fd, b->p, b->len, to.at);
		if (!err && fdatasync(to.fd))
			err = errno;
		// There is no second try. After a failed flush Linux may drop the
		// data and still report success the next time we ask. Memory is now
		// ahead of the disk, and the only honest thing left is to stop.
		if (err)
			die("the disk did not take a write, stopping: %s", strerror(err));

		pthread_mutex_lock(&shared.lock);
		shared.busy = false;
		landed = number;
		pthread_cond_signal(&shared.for_loop);
		ring();
	}
	return NULL;
}

// ---- The tidier ----

static void log_name(char out[32], u64 n) { sprintf(out, "log-%016llu", (unsigned long long)n); }
static void snap_name(char out[32], u64 n) { sprintf(out, "snap-%016llu", (unsigned long long)n); }

// flush_folder makes new and changed names in the folder permanent. Flushing a
// file saves what's in it, but not the fact that it exists.
static int flush_folder(void) { return fsync(dir) ? errno : 0; }

// make_log creates an empty log, full of zeros up to its final size. Writing
// over space that is already there needs one trip to the disk instead of two
// or more, and it means a full disk shows up here, not half way through a save.
static int make_log(u64 number, struct log *out) {
	static const char zeros[1 << 20];
	char tmp[] = "log.tmp", name[32];
	log_name(name, number);
	int fd = openat(dir, tmp, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return errno;
	struct head h = head_new(LOG, number);
	int err = head_write(fd, h);
	for (size_t at = HEAD_SIZE; !err && at < log_size; at += sizeof zeros)
		err = write_at(fd, zeros, log_size - at < sizeof zeros ? log_size - at : sizeof zeros, at);
	if (!err && fsync(fd))
		err = errno;
	if (!err && renameat(dir, tmp, dir, name))
		err = errno;
	if (!err)
		err = flush_folder();
	if (err) {
		close(fd);
		unlinkat(dir, tmp, 0);
		return err;
	}
	*out = (struct log){.fd = fd, .number = number, .mark = h.mark, .at = HEAD_SIZE};
	return 0;
}

// Only the tidier uses these.
static u64 newest_log;     // highest log number made so far
static u64 snap;           // the snapshot on disk, 0 if there is none
static u64 snap_upto;      // the last frame it includes
static size_t snap_bytes;
static time_t retry_log, retry_fold;

static time_t clock_now(void) {
	struct timespec t;
	clock_gettime(CLOCK_REALTIME, &t);
	return t.tv_sec;
}

// Call with the lock held. It lets go while it works.
static void prepare_next(void) {
	pthread_mutex_unlock(&shared.lock);
	struct log l;
	int err = make_log(newest_log + 1, &l);
	pthread_mutex_lock(&shared.lock);
	if (err && err != shared.trouble)
		note("can't make the next log, writes will be refused once this one is full: %s", strerror(err));
	if (!err && shared.trouble)
		note("the disk has room again");
	shared.trouble = err;
	if (err) {
		retry_log = clock_now() + 1;
	} else {
		newest_log++;
		shared.next = l;
		shared.ready = true;
	}
	ring();
}

static bool wants_log(void) {
	return !shared.ready && (!shared.trouble || clock_now() >= retry_log);
}

// Tidying rewrites the whole snapshot, so it waits until there is about as
// much new log as there is snapshot. Then the disk never holds much more than
// a few times what's needed, and never does much more than twice the work.
static bool wants_fold(void) {
	if (shared.last_log == snap || clock_now() < retry_fold)
		return false;
	size_t enough = snap_bytes < 8 * log_size ? snap_bytes : 8 * log_size;
	if (enough < log_size)
		enough = log_size;
	return shared.bytes >= enough || shared.last_log - snap >= 32 || shared.trouble;
}

// A snapshot being written.
struct draft {
	int fd, err;
	struct head head;
	struct buf b;
	u64 at;
};

static void draft_flush(struct draft *d) {
	if (d->err || d->b.len == FRAME_SIZE)
		return;
	frame_finish(&d->b, d->head.mark, ++d->head.frames);
	d->err = write_at(d->fd, d->b.p, d->b.len, d->at);
	d->at += d->b.len;
	frame_begin(&d->b);
	// Flush as we go. Left to pile up, one giant flush at the end would make
	// the scribe queue behind it.
	if (!d->err && fdatasync(d->fd))
		d->err = errno;
	// This can take a while, and the loop may need its next log meanwhile.
	pthread_mutex_lock(&shared.lock);
	if (wants_log())
		prepare_next();
	pthread_mutex_unlock(&shared.lock);
}

static void draft_add(struct draft *d, const char *key, u32 klen, const char *val, u32 vlen) {
	if (d->b.len > 256 << 10)
		draft_flush(d);
	record_add(&d->b, key, klen, val, vlen);
}

// replay_frame puts one frame's records in the table.
static bool replay_frame(struct table *t, const char *p, size_t len) {
	struct record r;
	bool bad;
	while (record_next(&p, &len, &r, &bad))
		table_set(t, r.key, r.klen, r.val, r.vlen, 1);
	return !bad;
}

// fold boils the old snapshot and the finished logs down to a new snapshot.
// It works from files alone and never looks at the live table, so the loop
// doesn't notice. It returns NULL, or what went wrong.
static const char *fold(u64 last_log, u64 last_frame) {
	static char why[128];
	char name[32], tmp[] = "snap.tmp";
	struct reader r;
	struct record rec;
	const char *p;
	size_t len;
	bool bad;
	int err;

	// First the logs: what is the last value of each key they mention?
	struct table fresh;
	table_init(&fresh);
	u64 frame = snap_upto;
	for (u64 n = snap + 1; n <= last_log; n++) {
		log_name(name, n);
		if ((err = reader_open(&r, dir, name, LOG, n))) {
			snprintf(why, sizeof why, "%s: %s", name, err > 0 ? strerror(err) : "not a kollo log");
			table_free(&fresh);
			return why;
		}
		while (frame_next(&r, frame + 1, &p, &len) && replay_frame(&fresh, p, len))
			frame++;
		reader_close(&r);
	}
	if (frame != last_frame) {
		snprintf(why, sizeof why, "the logs end at frame %llu, not %llu", (unsigned long long)frame,
		         (unsigned long long)last_frame);
		table_free(&fresh);
		return why;
	}

	// Then the old snapshot, minus every key that has a newer value.
	struct draft d = {.head = head_new(SNAPSHOT, last_log)};
	d.head.upto = last_frame;
	d.at = HEAD_SIZE;
	d.fd = openat(dir, tmp, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (d.fd < 0)
		d.err = errno;
	frame_begin(&d.b);
	const char *wrong = NULL;
	if (snap && !d.err) {
		snap_name(name, snap);
		if (reader_open(&r, dir, name, SNAPSHOT, snap)) {
			wrong = "the old snapshot can't be read";
		} else {
			u64 n = 0;
			while (!d.err && n < r.head.frames && frame_next(&r, n + 1, &p, &len)) {
				while (record_next(&p, &len, &rec, &bad))
					if (!table_find(&fresh, rec.key, rec.klen))
						draft_add(&d, rec.key, rec.klen, rec.val, rec.vlen);
				if (bad)
					break;
				n++;
			}
			if (!d.err && n != r.head.frames)
				wrong = "the old snapshot is damaged";
			reader_close(&r);
		}
	}
	for (size_t i = 0; i < table_slots(&fresh) && !d.err && !wrong; i++)
		for (struct entry *e = fresh.slot[i]; e; e = e->next)
			draft_add(&d, e->data, e->klen, entry_value(e), e->vlen);
	table_free(&fresh);
	draft_flush(&d);
	buf_free(&d.b);

	// The new file has to be complete and permanent before the old ones go.
	if (!d.err)
		d.err = head_write(d.fd, d.head);
	if (!d.err && fsync(d.fd))
		d.err = errno;
	if (d.fd >= 0)
		close(d.fd);
	snap_name(name, last_log);
	if (!d.err && !wrong && renameat(dir, tmp, dir, name))
		d.err = errno;
	if (!d.err && !wrong)
		d.err = flush_folder();
	if (d.err || wrong) {
		unlinkat(dir, tmp, 0);
		return wrong ? wrong : strerror(d.err);
	}

	if (snap) {
		snap_name(name, snap);
		unlinkat(dir, name, 0);
	}
	for (u64 n = snap + 1; n <= last_log; n++) {
		log_name(name, n);
		unlinkat(dir, name, 0);
	}
	snap = last_log;
	snap_upto = last_frame;
	snap_bytes = d.at;
	return NULL;
}

static void load(struct table *t);

static void *tidier(void *table) {
	load(table);
	setpriority(PRIO_PROCESS, syscall(SYS_gettid), 10); // the loop goes first

	pthread_mutex_lock(&shared.lock);
	for (;;) {
		if (wants_log()) {
			prepare_next();
		} else if (wants_fold()) {
			u64 last_log = shared.last_log, last_frame = shared.last_frame;
			size_t bytes = shared.bytes;
			pthread_mutex_unlock(&shared.lock);
			const char *why = fold(last_log, last_frame);
			pthread_mutex_lock(&shared.lock);
			if (why) {
				note("tidying failed, keeping every file and trying again later: %s", why);
				retry_fold = clock_now() + 10;
			} else {
				shared.bytes -= bytes;
			}
		} else {
			struct timespec soon = {.tv_sec = clock_now() + 1};
			pthread_cond_timedwait(&shared.for_tidier, &shared.lock, &soon);
		}
	}
	return NULL;
}

// ---- Starting up ----

static int by_number(const void *a, const void *b) {
	u64 x = *(const u64 *)a, y = *(const u64 *)b;
	return (x > y) - (x < y);
}

// save_again copies the good part of a log into a new file and puts that in
// its place. We can read everything in the old one, but that doesn't mean it's
// on the disk: the last run may have been stopped before a flush came back, or
// because one failed. This also drops any half-written frame at the end.
static void save_again(const char *name, u64 end) {
	int from = openat(dir, name, O_RDONLY | O_CLOEXEC);
	int to = openat(dir, "log.tmp", O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (from < 0 || to < 0)
		die("can't copy %s: %s", name, strerror(errno));
	char *part = must(malloc(1 << 20));
	for (u64 at = 0; at < end;) {
		size_t want = end - at < 1 << 20 ? end - at : 1 << 20;
		ssize_t got = pread(from, part, want, at);
		int err = got < 0 ? errno : got ? write_at(to, part, got, at) : EIO;
		if (err && err != EINTR)
			die("can't copy %s: %s", name, strerror(err));
		if (got > 0)
			at += got;
	}
	free(part);
	if (fsync(to) || renameat(dir, "log.tmp", dir, name))
		die("can't copy %s: %s", name, strerror(errno));
	close(from);
	close(to);
}

static void load_snapshot(struct table *t, u64 number) {
	char name[32];
	struct reader r;
	const char *p;
	size_t len;
	snap_name(name, number);
	int err = reader_open(&r, dir, name, SNAPSHOT, number);
	if (err)
		die("can't start: %s: %s", name, err > 0 ? strerror(err) : "damaged");
	for (u64 n = 1; n <= r.head.frames; n++)
		if (!frame_next(&r, n, &p, &len) || !replay_frame(t, p, len))
			die("can't start: %s is damaged at frame %llu of %llu", name, (unsigned long long)n,
			    (unsigned long long)r.head.frames);
	snap = number;
	snap_upto = r.head.upto;
	snap_bytes = reader_offset(&r);
	reader_close(&r);
}

static void load(struct table *t) {
	u64 *logs = NULL, *snaps = NULL;
	size_t nlogs = 0, nsnaps = 0;
	int again = openat(dir, ".", O_RDONLY | O_CLOEXEC);
	DIR *d = again < 0 ? NULL : fdopendir(again);
	if (!d)
		die("can't list the data folder: %s", strerror(errno));
	for (struct dirent *f; (f = readdir(d));) {
		unsigned long long n;
		char end;
		if (sscanf(f->d_name, "log-%16llu%c", &n, &end) == 1) {
			logs = must(realloc(logs, ++nlogs * sizeof *logs));
			logs[nlogs - 1] = n;
		} else if (sscanf(f->d_name, "snap-%16llu%c", &n, &end) == 1) {
			snaps = must(realloc(snaps, ++nsnaps * sizeof *snaps));
			snaps[nsnaps - 1] = n;
		}
	}
	closedir(d);
	if (nlogs)
		qsort(logs, nlogs, sizeof *logs, by_number);
	if (nsnaps)
		qsort(snaps, nsnaps, sizeof *snaps, by_number);

	if (nsnaps)
		load_snapshot(t, snaps[nsnaps - 1]);

	// Read the logs in order. Frames are numbered without gaps, and a frame is
	// only written once the one before it is safely on disk. So if a frame is
	// broken and there is another one after it, that isn't an unfinished write.
	// It was finished once, somebody was told it was saved, and it has been
	// damaged since. Carrying on would quietly lose it.
	u64 frame = snap_upto, end = 0;
	u64 last = snap; // the last log with anything in it
	size_t bytes = 0;
	char name[32], damaged[32] = "";
	for (size_t i = 0; i < nlogs; i++) {
		struct reader r;
		const char *p;
		size_t len;
		if (logs[i] <= snap)
			continue; // already in the snapshot
		log_name(name, logs[i]);
		int err = reader_open(&r, dir, name, LOG, logs[i]);
		if (err)
			die("can't start: %s: %s", name, err > 0 ? strerror(err) : "damaged");
		u64 before = frame;
		while (frame_next(&r, frame + 1, &p, &len)) {
			if (!replay_frame(t, p, len))
				die("can't start: frame %llu in %s makes no sense", (unsigned long long)frame + 1, name);
			frame++;
		}
		if (frame != before) {
			last = logs[i];
			end = reader_offset(&r);
			bytes += end;
			strcpy(damaged, name);
		}
		if (frame_later(&r, frame + 1))
			die("can't start: frame %llu is damaged or missing, but later ones are fine (look around %s). "
			    "Those writes were saved, so this is not a normal crash",
			    (unsigned long long)frame + 1, *damaged ? damaged : name);
		if (r.err)
			die("can't start: reading %s: %s", name, strerror(r.err));
		reader_close(&r);
	}

	log_name(name, last);
	if (last != snap)
		save_again(name, end);
	// The last run may have died between giving a file its name and making the
	// name permanent. Settle that before relying on any of them.
	int err = flush_folder();
	if (err)
		die("can't start: flushing the folder: %s", strerror(err));

	for (size_t i = 0; i + 1 < nsnaps; i++) {
		snap_name(name, snaps[i]);
		unlinkat(dir, name, 0);
	}
	for (size_t i = 0; i < nlogs; i++)
		if (logs[i] <= snap || logs[i] > last) {
			log_name(name, logs[i]);
			unlinkat(dir, name, 0);
		}
	unlinkat(dir, "log.tmp", 0);
	unlinkat(dir, "snap.tmp", 0);
	free(logs);
	free(snaps);

	struct log first;
	newest_log = last + 1;
	if ((err = make_log(newest_log, &first)))
		die("can't start: making a log: %s", strerror(err));
	pthread_mutex_lock(&shared.lock);
	shared.last_log = last;
	shared.last_frame = frame;
	shared.bytes = bytes;
	shared.next = first;
	shared.ready = shared.loaded = true;
	pthread_mutex_unlock(&shared.lock);
	ring();
}

// ---- The loop's side ----

static bool loaded;
static struct log now;            // the log we're writing to
static struct buf frames[2];      // one filling, one with the scribe
static struct buf *filling = &frames[0];
static u64 written = 1;           // version of the newest write; 1 is for everything loaded
static u64 pushed_version = 1, saved_version = 1;
static u64 pushed_frame, saved_frame; // equal, unless one is with the scribe

void journal_start(const char *folder, size_t size, struct table *t, int bell) {
	dir = openat(AT_FDCWD, folder, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dir < 0)
		die("can't open the data folder %s: %s", folder, strerror(errno));
	if (flock(dir, LOCK_EX | LOCK_NB))
		die("another kollo is already using %s", folder);
	log_size = size;
	wake = bell;
	frame_begin(filling);
	pthread_t id;
	if (pthread_create(&id, NULL, scribe, NULL) || pthread_create(&id, NULL, tidier, t))
		die("can't start a thread");
}

bool journal_loaded(void) { return loaded; }
bool journal_landed(void) { return landed > saved_frame; }
u64 journal_saved(void) { return saved_frame; }

// Call with the lock held.
static void take_next(void) {
	now = shared.next;
	shared.ready = false;
	pthread_cond_signal(&shared.for_tidier);
}

void journal_collect(void) {
	pthread_mutex_lock(&shared.lock);
	if (!loaded && shared.loaded) {
		loaded = true;
		pushed_frame = saved_frame = shared.last_frame;
		take_next();
	}
	if (!shared.busy) {
		saved_frame = pushed_frame;
		saved_version = pushed_version;
	}
	pthread_mutex_unlock(&shared.lock);
}

static bool fits(size_t records) { return now.at + frame_bytes(records) <= log_size; }

enum room journal_room(size_t bytes) {
	size_t most = log_size - HEAD_SIZE - FRAME_SIZE;
	if (most > MAX_RECORDS)
		most = MAX_RECORDS;
	if (bytes > most)
		return ROOM_NEVER;
	size_t records = filling->len - FRAME_SIZE + bytes;
	if (records > most)
		return ROOM_SOON; // this frame is full, the next one won't be
	if (fits(records))
		return ROOM_YES;
	pthread_mutex_lock(&shared.lock);
	enum room answer = shared.ready ? ROOM_YES : shared.trouble ? ROOM_NONE : ROOM_SOON;
	pthread_mutex_unlock(&shared.lock);
	return answer;
}

u64 journal_set(const char *key, u32 klen, const char *val, u32 vlen) {
	record_add(filling, key, klen, val, vlen);
	return ++written;
}

bool journal_push(void) {
	// The scribe may be done already without us having noticed. Wait for
	// journal_collect all the same, or replies to that frame are held up until
	// the next one is saved too.
	if (filling->len == FRAME_SIZE || saved_frame != pushed_frame)
		return false;
	size_t records = filling->len - FRAME_SIZE;
	int finished = -1;
	pthread_mutex_lock(&shared.lock);
	if (!fits(records)) {
		// journal_room promised that the next log is there. The scribe is
		// idle, so everything in this one is on disk.
		finished = now.fd;
		shared.last_log = now.number;
		shared.last_frame = pushed_frame;
		shared.bytes += now.at;
		take_next();
	}
	shared.frame = filling; // from here on it belongs to the scribe
	shared.to = now;
	shared.number = ++pushed_frame;
	shared.busy = true;
	pthread_cond_signal(&shared.for_scribe);
	pthread_mutex_unlock(&shared.lock);

	if (finished >= 0)
		close(finished);
	now.at += frame_bytes(records);
	pushed_version = written;
	filling = filling == &frames[0] ? &frames[1] : &frames[0];
	frame_begin(filling);
	return true;
}

u64 journal_frame(u64 version) {
	if (version <= saved_version)
		return 0;
	return version <= pushed_version ? pushed_frame : pushed_frame + 1;
}

void journal_finish(void) {
	while (loaded && (saved_frame != pushed_frame || filling->len != FRAME_SIZE)) {
		journal_push();
		pthread_mutex_lock(&shared.lock);
		while (shared.busy)
			pthread_cond_wait(&shared.for_loop, &shared.lock);
		pthread_mutex_unlock(&shared.lock);
		journal_collect();
	}
}
