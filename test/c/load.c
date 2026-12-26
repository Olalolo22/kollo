// Keeps a store busy and times every answer.
//
//	load port readers writers seconds keys value-size
//
// Fills the store first. Then each reader and each writer asks for or sets a
// random key, waits for the answer, and goes again. For both, it prints how
// many a second, then in milliseconds: what half of them stay under, what 99%
// stay under, and the worst.
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static double now(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static int by_size(const void *a, const void *b) {
	float x = *(const float *)a, y = *(const float *)b;
	return (x > y) - (x < y);
}

static int port, keys, size;
static char value[1 << 16];

static int dial(void) {
	struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof a)) {
		perror("connect");
		exit(1);
	}
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &(int){1}, sizeof(int));
	return fd;
}

static int set(char *out, int key) {
	return sprintf(out, "*3\r\n$3\r\nSET\r\n$12\r\nkey:%08d\r\n$%d\r\n%s\r\n", key, size, value);
}

static void need(int fd, char *p, int n) {
	for (int got; n; p += got, n -= got)
		if ((got = recv(fd, p, n, 0)) <= 0) {
			fprintf(stderr, "the store hung up\n");
			exit(1);
		}
}

static int fd_of[1024];
static double since[1024];
static float *took[2];
static size_t count[2];

int main(int argc, char **argv) {
	if (argc != 7)
		return 2;
	port = atoi(argv[1]);
	int readers = atoi(argv[2]), writers = atoi(argv[3]);
	double seconds = atof(argv[4]);
	keys = atoi(argv[5]);
	size = atoi(argv[6]);
	memset(value, 'x', size);
	static char out[1 << 17], in[1 << 17];

	int fill = dial();
	for (int k = 0; k < keys;) {
		int batch = 0, n = 0;
		for (; k < keys && batch < 500 && n < (1 << 17) - size - 100; batch++)
			n += set(out + n, k++);
		if (write(fill, out, n) != n)
			return 1;
		need(fill, in, 5 * batch);
	}

	enum { MOST = 20000000 };
	took[0] = malloc(MOST * sizeof(float));
	took[1] = malloc(MOST * sizeof(float));
	int poller = epoll_create1(0), all = readers + writers;
	int answer = sprintf(in, "$%d\r\n%s\r\n", size, value);
	for (int i = 0; i < all; i++) {
		fd_of[i] = dial();
		epoll_ctl(poller, EPOLL_CTL_ADD, fd_of[i], &(struct epoll_event){EPOLLIN, {.fd = i}});
	}
	double start = now(), end = start + seconds * 1e3;
	for (int i = 0, n = all; n >= 0;) {
		struct epoll_event ev[128];
		if (i < all) { // everyone's first question
			n = 1;
			ev[0].data.fd = i;
		} else if ((n = epoll_wait(poller, ev, 128, 1000)) < 0) {
			return 1;
		}
		double at = now();
		if (at > end)
			break;
		for (int e = 0; e < n; e++) {
			int who = ev[e].data.fd, w = who >= readers;
			if (i >= all) {
				need(fd_of[who], in, w ? 5 : answer);
				if (count[w] < MOST)
					took[w][count[w]++] = at - since[who];
			}
			int k = rand() % keys;
			int len = w ? set(out, k) : sprintf(out, "*2\r\n$3\r\nGET\r\n$12\r\nkey:%08d\r\n", k);
			since[who] = now();
			if (write(fd_of[who], out, len) != len)
				return 1;
		}
		i += i < all;
	}
	seconds = (now() - start) / 1e3;
	for (int w = 0; w < 2; w++) {
		if (!count[w])
			continue;
		qsort(took[w], count[w], sizeof(float), by_size);
		printf("%s %.0f %.3f %.3f %.3f\n", w ? "writes" : "reads", count[w] / seconds, took[w][count[w] / 2],
		       took[w][count[w] * 99 / 100], took[w][count[w] - 1]);
	}
}
