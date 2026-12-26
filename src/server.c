// The loop: one thread that talks to every client and runs every command.
#include <arpa/inet.h>
#include <errno.h>
#include <getopt.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include "commands.h"
#include "file.h"
#include "journal.h"

enum {
	READ_SIZE = 16 << 10,
	MAX_WAITING = 1 << 20, // stop listening to a client that leaves this much unread
};

struct conn {
	struct client c;
	int fd;
	u32 asked; // what epoll is watching for
	struct buf in;
	size_t used, sent;
	bool stuck;    // the next command has to wait for the disk
	bool finished; // the client has nothing more to say
	bool hang_up;  // we have nothing more to say
	bool closed;
	bool listed;
	struct conn *prev, *next;
};

static int poller, bell, timer, clients, max_clients;
static volatile sig_atomic_t stopping;

// Everyone who is waiting for the disk, one way or another.
static struct conn waiting = {.prev = &waiting, .next = &waiting};
static int waiters;

// Closed connections are freed at the end of a round, because this round's
// events may still mention them.
static struct conn *closed;

static void list(struct conn *k, bool want) {
	waiters += want - k->listed;
	if (want && !k->listed) {
		k->next = &waiting;
		k->prev = waiting.prev;
		k->prev->next = waiting.prev = k;
	} else if (!want && k->listed) {
		k->prev->next = k->next;
		k->next->prev = k->prev;
	}
	k->listed = want;
}

static void drop(struct conn *k) {
	if (k->closed)
		return;
	list(k, false);
	close(k->fd);
	k->closed = true;
	k->next = closed;
	closed = k;
	clients--;
}

static size_t unsent(const struct conn *k) { return k->c.out.len - k->sent; }

// run_commands works through what the client sent. It returns true if it
// stopped early because the client isn't reading its replies.
static bool run_commands(struct conn *k) {
	static struct arg words[MAX_ARGS];
	while (!k->hang_up) {
		if (unsent(k) >= MAX_WAITING)
			return true;
		int n;
		size_t used;
		const char *why;
		enum parsed got = parse(k->in.p + k->used, k->in.len - k->used, words, &n, &used, &why);
		if (got == UNFINISHED)
			break;
		if (got == NONSENSE) {
			reply(&k->c.out, why);
			k->hang_up = true;
			break;
		}
		k->stuck = n && !client_run(&k->c, words, n);
		if (k->stuck)
			break;
		k->used += used;
	}
	return false;
}

// send_replies returns false if the connection is gone.
static bool send_replies(struct conn *k) {
	size_t may = client_sendable(&k->c);
	while (k->sent < may) {
		ssize_t n = send(k->fd, k->c.out.p + k->sent, may - k->sent, MSG_NOSIGNAL);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			return errno == EAGAIN;
		k->sent += n;
	}
	return true;
}

// tidy_buffers drops what has been dealt with.
static void tidy_buffers(struct conn *k) {
	struct buf *in = &k->in, *out = &k->c.out;
	buf_drop(in, k->used);
	k->used = 0;
	if (k->sent == out->len || k->sent > MAX_WAITING) {
		buf_drop(out, k->sent);
		for (int i = 0; i < k->c.gates; i++)
			k->c.gate[i].from -= k->sent;
		k->sent = 0;
	}
	// One big message shouldn't cost memory for as long as the client stays.
	if (!in->len && in->cap > 4 * READ_SIZE)
		buf_free(in);
	if (!out->len && out->cap > 4 * READ_SIZE)
		buf_free(out);
}

// serve moves a connection as far along as it can go right now.
static void serve(struct conn *k) {
	bool early;
	do {
		early = run_commands(k);
		if (!send_replies(k)) {
			drop(k);
			return;
		}
	} while (early && unsent(k) < MAX_WAITING);
	tidy_buffers(k);

	if ((k->hang_up || (k->finished && !k->stuck)) && !unsent(k)) {
		drop(k);
		return;
	}
	list(k, k->stuck || k->c.gates);
	u32 want = 0;
	if (!k->stuck && !early && !k->finished && !k->hang_up)
		want |= EPOLLIN;
	if (client_sendable(&k->c) > k->sent)
		want |= EPOLLOUT;
	if (want != k->asked) {
		epoll_ctl(poller, EPOLL_CTL_MOD, k->fd, &(struct epoll_event){want, {.ptr = k}});
		k->asked = want;
	}
}

static void on_client(struct conn *k, u32 events) {
	if (k->closed)
		return;
	if (events & EPOLLIN && k->asked & EPOLLIN) {
		ssize_t n = recv(k->fd, buf_room(&k->in, READ_SIZE), READ_SIZE, 0);
		if (n > 0)
			k->in.len += n;
		else if (n == 0)
			k->finished = true;
		else if (errno != EAGAIN && errno != EINTR)
			events |= EPOLLERR;
	}
	if (events & (EPOLLERR | EPOLLHUP)) {
		drop(k);
		return;
	}
	serve(k);
}

static void on_newcomer(int listener) {
	int fd = accept4(listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
	if (fd < 0)
		return;
	if (clients == max_clients) {
		static const char no[] = "-ERR max number of clients reached\r\n";
		send(fd, no, sizeof no - 1, MSG_NOSIGNAL);
		close(fd);
		return;
	}
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &(int){1}, sizeof(int));
	setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &(int){1}, sizeof(int));
	struct conn *k = must(calloc(1, sizeof *k));
	k->fd = fd;
	k->asked = EPOLLIN;
	if (epoll_ctl(poller, EPOLL_CTL_ADD, fd, &(struct epoll_event){EPOLLIN, {.ptr = k}}))
		die("epoll: %s", strerror(errno));
	clients++;
}

static u64 now(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000000ull + t.tv_nsec;
}

// Everything that changed in a round goes to disk together. But right after a
// frame has landed, the clients who were waiting for it are only just getting
// their answers and are about to send their next write. If the next frame
// leaves without them, they have to sit through two trips. So it waits until as
// many clients are on board as last time, or for an eighth of a trip, whichever
// comes first.
static u64 left_at, wait_until;
static int crowd;

static void save(void) {
	u64 t = now();
	if (waiters < crowd && t < wait_until) {
		timerfd_settime(timer, 0, &(struct itimerspec){.it_value.tv_nsec = wait_until - t}, NULL);
		return;
	}
	if (journal_push())
		left_at = t;
}

// on_bell runs when the scribe or the tidier has finished something.
static void on_bell(void) {
	u64 rings;
	if (read(bell, &rings, sizeof rings) < 0) {
		// Someone else's ring already brought us here.
	}
	bool was = journal_loaded();
	u64 saved = journal_saved();
	journal_collect();
	if (!was && journal_loaded())
		note("ready, %zu keys", table.count);
	if (was && journal_saved() != saved) {
		u64 t = now(), trip = t - left_at;
		crowd = waiters;
		wait_until = t + (trip < 80000000 ? trip : 80000000) / 8;
	}
	// Serving a client can put it back at the end of the list, so stop at the
	// one that was last when we started.
	struct conn *last = waiting.prev;
	for (struct conn *k = waiting.next, *next; k != &waiting; k = next) {
		next = k == last ? &waiting : k->next;
		client_release(&k->c);
		serve(k);
	}
}

// The timer only has to wake the loop, which then calls save.
static void on_timer(void) {
	u64 times;
	if (read(timer, &times, sizeof times) < 0) {
		// It was set again before we got here.
	}
}

static void on_signal(int sig) {
	(void)sig;
	stopping = 1;
	u64 one = 1;
	if (write(bell, &one, sizeof one) < 0) {
		// The bell is already ringing.
	}
}

static int listen_on(const char *bind_to, int port) {
	struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port)};
	if (inet_pton(AF_INET, bind_to, &a.sin_addr) != 1)
		die("%s is not an IPv4 address", bind_to);
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &(int){1}, sizeof(int)) ||
	    bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 511))
		die("can't listen on %s:%d: %s", bind_to, port, strerror(errno));
	return fd;
}

int main(int argc, char **argv) {
	const char *bind_to = "127.0.0.1", *folder = ".";
	long port = 6379, log_size = 64 << 20;
	static const struct option options[] = {{"bind", required_argument, NULL, 'b'},
	                                        {"port", required_argument, NULL, 'p'},
	                                        {"dir", required_argument, NULL, 'd'},
	                                        {"log-size", required_argument, NULL, 'l'},
	                                        {0}};
	for (int o; (o = getopt_long(argc, argv, "", options, NULL)) != -1;) {
		switch (o) {
		case 'b': bind_to = optarg; break;
		case 'p': port = atol(optarg); break;
		case 'd': folder = optarg; break;
		case 'l': log_size = atol(optarg); break;
		default: optind = argc + 1;
		}
	}
	if (optind != argc || port < 1 || port > 65535 || log_size < 4096 || log_size > 1 << 30) {
		fprintf(stderr, "usage: kollo [--bind 127.0.0.1] [--port 6379] [--dir .] [--log-size 67108864]\n");
		return 2;
	}

	struct rlimit files = {0};
	getrlimit(RLIMIT_NOFILE, &files);
	files.rlim_cur = files.rlim_max;
	setrlimit(RLIMIT_NOFILE, &files);
	max_clients = files.rlim_cur < 10032 ? (int)files.rlim_cur - 32 : 10000;

	int listener = listen_on(bind_to, port);
	poller = epoll_create1(EPOLL_CLOEXEC);
	bell = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	timer = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
	if (poller < 0 || bell < 0 || timer < 0 ||
	    epoll_ctl(poller, EPOLL_CTL_ADD, listener, &(struct epoll_event){EPOLLIN, {.ptr = &listener}}) ||
	    epoll_ctl(poller, EPOLL_CTL_ADD, bell, &(struct epoll_event){EPOLLIN, {.ptr = &bell}}) ||
	    epoll_ctl(poller, EPOLL_CTL_ADD, timer, &(struct epoll_event){EPOLLIN, {.ptr = &timer}}))
		die("epoll: %s", strerror(errno));
	sigaction(SIGTERM, &(struct sigaction){.sa_handler = on_signal}, NULL);
	sigaction(SIGINT, &(struct sigaction){.sa_handler = on_signal}, NULL);

	table_init(&table);
	journal_start(folder, log_size, &table, bell);

	while (!stopping) {
		struct epoll_event events[256];
		int n = epoll_wait(poller, events, 256, -1);
		if (n < 0 && errno != EINTR)
			die("epoll: %s", strerror(errno));
		for (int i = 0; i < n; i++) {
			void *who = events[i].data.ptr;
			if (who == &listener)
				on_newcomer(listener);
			else if (who == &bell)
				on_bell();
			else if (who == &timer)
				on_timer();
			else
				on_client(who, events[i].events);
			// Don't make writers wait for the rest of the round.
			if (journal_landed()) {
				on_bell();
				save();
			}
		}
		save();
		for (struct conn *k; (k = closed);) {
			closed = k->next;
			client_free(&k->c);
			buf_free(&k->in);
			free(k);
		}
	}

	// Asked to stop. Save what we accepted and tell those who were waiting.
	journal_finish();
	for (struct conn *k = waiting.next, *next; k != &waiting; k = next) {
		next = k->next;
		client_release(&k->c);
		send_replies(k);
	}
	note("stopped, everything is on disk");
	_exit(0);
}
