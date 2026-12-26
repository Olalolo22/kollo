// A fake disk for the tests. Loaded into kollo with LD_PRELOAD, it writes down
// everything kollo does to its files and everything it says to its clients, in
// the order it happened. With that list, power_test.go can work out what a
// real disk might hold if the power went out at any point.
//
// It can also misbehave. FAKEDISK names a folder, and these files in it have
// an effect as soon as they appear:
//
//	broken  every flush fails, as when a disk is dying
//	full    files can't get any bigger
//	slow    every flush takes this many microseconds longer
//	rot     one bit of the next save lands wrong, once, and nobody is told
//	kill    kollo is killed right after it renames something to a name that
//	        starts with this
//
// The list goes to a file called trace in the same folder. Each line in it is
// a small header, then the bytes. Lines are written just before the real thing
// happens, so after kill -9 the last line of each thread may be about something
// that never did. disk_test.go sorts that out.
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

enum what {
	START = 1,  // kollo started
	OPEN,       // file: a new handle. at: 1 if emptied. bytes: name
	WRITE,      // file, at, bytes
	FLUSHING,   // file (0 is the folder)
	FLUSHED,    // file
	UNFLUSHED,  // file: the flush failed
	RENAME,     // bytes: old name, zero, new name
	REMOVE,     // bytes: name
	SAY,        // file: the client's port. bytes: the replies
	UNSAID,     // file: the client's port. at: how many of those didn't fit
};

struct line {
	uint32_t what, file, thread, unused;
	uint64_t at, len;
};

enum { MAX_FD = 4096 };
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int trace = -1;
static const char *folder;
static uint32_t handles, handle[MAX_FD];
static uint16_t port[MAX_FD];

#define REAL(name) ((__typeof__(&name))dlsym(RTLD_NEXT, #name))

static uint32_t record(enum what what, uint32_t file, uint64_t at, const void *p, size_t n) {
	pthread_mutex_lock(&lock);
	if (what == OPEN)
		file = ++handles;
	struct line l = {what, file, gettid(), 0, at, n};
	struct iovec v[] = {{&l, sizeof l}, {(void *)p, n}};
	if (trace >= 0 && writev(trace, v, 2) != (ssize_t)(sizeof l + n))
		abort();
	pthread_mutex_unlock(&lock);
	return file;
}

__attribute__((constructor)) static void start(void) {
	folder = getenv("FAKEDISK") ? strdup(getenv("FAKEDISK")) : NULL; // Redis moves its environment
	if (!folder)
		abort();
	char path[4096];
	snprintf(path, sizeof path, "%s/trace", folder);
	trace = REAL(openat)(AT_FDCWD, path, O_WRONLY | O_APPEND | O_CLOEXEC);
	record(START, 0, 0, NULL, 0);
}

static char *order(const char *what) {
	static _Thread_local char text[32];
	char path[4096];
	snprintf(path, sizeof path, "%s/%s", folder, what);
	int fd = REAL(openat)(AT_FDCWD, path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return NULL;
	ssize_t n = read(fd, text, sizeof text - 1);
	close(fd);
	text[n > 0 ? n : 0] = 0;
	return text;
}

static int told_to(const char *what) {
	char *text = order(what);
	return text ? atoi(text) : 0;
}

// These are all the calls kollo uses to change files. power_test.go checks
// that the list it gets explains every byte in the real folder, so a new one
// can't be forgotten.

int openat(int dir, const char *name, int flags, ...) {
	va_list ap;
	va_start(ap, flags);
	mode_t mode = flags & O_CREAT ? va_arg(ap, mode_t) : 0;
	va_end(ap);
	int fd = REAL(openat)(dir, name, flags, mode);
	if (fd >= 0 && fd < MAX_FD)
		handle[fd] = flags & O_CREAT ? record(OPEN, 0, !!(flags & O_TRUNC), name, strlen(name)) : 0;
	return fd;
}

ssize_t pwrite(int fd, const void *p, size_t n, off_t at) {
	struct stat s;
	if (told_to("full") && !fstat(fd, &s) && at + (off_t)n > s.st_size) {
		errno = ENOSPC;
		return -1;
	}
	record(WRITE, handle[fd], at, p, n);
	if (at >= 64 && n < 4096 && told_to("rot")) {
		char bad[4096], path[4096];
		memcpy(bad, p, n);
		bad[n / 2] ^= 1;
		snprintf(path, sizeof path, "%s/rot", folder);
		unlink(path);
		return REAL(pwrite)(fd, bad, n, at);
	}
	return REAL(pwrite)(fd, p, n, at);
}

static int flush(int fd, int (*real)(int)) {
	record(FLUSHING, handle[fd], 0, NULL, 0);
	usleep(told_to("slow"));
	int failed = told_to("broken") || real(fd);
	record(failed ? UNFLUSHED : FLUSHED, handle[fd], 0, NULL, 0);
	if (failed)
		errno = EIO;
	return failed ? -1 : 0;
}

int fsync(int fd) { return flush(fd, REAL(fsync)); }
int fdatasync(int fd) { return flush(fd, REAL(fdatasync)); }

int renameat(int a, const char *from, int b, const char *to) {
	char names[512];
	int n = snprintf(names, sizeof names, "%s%c%s", from, 0, to);
	record(RENAME, 0, 0, names, n);
	int err = REAL(renameat)(a, from, b, to);
	char *start = order("kill");
	if (start && !strncmp(to, start, strlen(start)))
		raise(SIGKILL);
	return err;
}

int unlinkat(int dir, const char *name, int flags) {
	record(REMOVE, 0, 0, name, strlen(name));
	return REAL(unlinkat)(dir, name, flags);
}

int accept4(int listener, struct sockaddr *a, socklen_t *n, int flags) {
	struct sockaddr_in from = {0};
	socklen_t size = sizeof from;
	(void)a, (void)n;
	int fd = REAL(accept4)(listener, (struct sockaddr *)&from, &size, flags);
	if (fd >= 0 && fd < MAX_FD)
		port[fd] = ntohs(from.sin_port);
	return fd;
}

// What counts is the moment kollo decides to speak, so this goes on the list
// before the bytes leave.
ssize_t send(int fd, const void *p, size_t n, int flags) {
	record(SAY, port[fd], 0, p, n);
	ssize_t sent = REAL(send)(fd, p, n, flags);
	if (sent < (ssize_t)n)
		record(UNSAID, port[fd], n - (sent > 0 ? sent : 0), NULL, 0);
	return sent;
}
