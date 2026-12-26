// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal version of the Flash web server design: one event loop serves the
 * requests, and helper threads load the pages that are not in memory, so that
 * the event loop never waits for the disk.
 *
 * Before the event loop touches a page it must know if the page is present:
 *   none    - it does not check, and may block (the simple server)
 *   mincore - it asks the kernel with a system call (what Flash does)
 *   ept     - it reads the PTE from the exposed page table
 *
 * The slow disk is simulated with userfaultfd: a missing page is filled
 * DISK_US microseconds after the first access to it.
 *
 * Build: gcc -O2 -pthread flash.c -o flash        Run: ./flash (as root)
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define PAGE		4096UL
#define PAGES		32768UL		/* all the content: 128 MB */
#define HOT		8192UL		/* pages that are always in memory */
#define DISK_US		2000
#define WORKERS		4		/* helper threads, and disk threads */
#define ROUNDS		5
#define QUERIES		100000		/* experiment 1 */
#define HOT_REQUESTS	200000		/* experiment 2 */
#define RATE		5000		/* experiment 3: requests per second */
#define REQUESTS	10000
#define COLD_EVERY	100		/* 1% of the requests need the disk */

enum { NONE, MINCORE, EPT, PAGEMAP, MODES };
static const char * const names[] = { "none", "mincore", "ept", "pagemap" };

static volatile unsigned long *ept;
static char *content;
static int uffd, pagemap_fd;

static void die(const char *what)
{
	perror(what);
	exit(1);
}

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

/* ---- simulated disk ---- */

static void load_page(unsigned long page)
{
	static __thread unsigned long data[PAGE / sizeof(long)] __attribute__((aligned(4096)));
	struct uffdio_copy copy = {
		.dst = (unsigned long)content + page * PAGE,
		.src = (unsigned long)data,
		.len = PAGE,
	};

	data[0] = page;
	if (ioctl(uffd, UFFDIO_COPY, &copy))
		die("UFFDIO_COPY");
}

static void *disk_thread(void *arg)
{
	struct uffd_msg msg;

	while (read(uffd, &msg, sizeof(msg)) == sizeof(msg)) {
		if (msg.event != UFFD_EVENT_PAGEFAULT)
			continue;
		usleep(DISK_US);
		load_page((msg.arg.pagefault.address - (unsigned long)content) / PAGE);
	}
	return arg;
}

/* ---- is this page in memory? ---- */

static inline int present(int mode, unsigned long page)
{
	char *addr = content + page * PAGE;
	unsigned char vec;
	uint64_t entry;

	switch (mode) {
	case EPT:
		return ept[(unsigned long)addr / PAGE] & 1;
	case MINCORE:
		if (mincore(addr, PAGE, &vec))
			die("mincore");
		return vec & 1;
	case PAGEMAP:
		if (pread(pagemap_fd, &entry, 8, (unsigned long)addr / PAGE * 8) != 8)
			die("pagemap");
		return entry >> 63;
	}
	return 1;
}

/* ---- server ---- */

struct request {
	unsigned long page;
	uint64_t arrival;
	struct request *next;
};

struct queue {
	pthread_mutex_t lock;
	pthread_cond_t ready;
	struct request *head, **tail;
	atomic_int length;
};

static struct queue to_load, loaded;

static void push(struct queue *q, struct request *r)
{
	r->next = NULL;
	pthread_mutex_lock(&q->lock);
	*q->tail = r;
	q->tail = &r->next;
	atomic_fetch_add(&q->length, 1);
	pthread_cond_signal(&q->ready);
	pthread_mutex_unlock(&q->lock);
}

static struct request *pop(struct queue *q)
{
	struct request *r;

	pthread_mutex_lock(&q->lock);
	while (!q->head)
		pthread_cond_wait(&q->ready, &q->lock);
	r = q->head;
	q->head = r->next;
	if (!q->head)
		q->tail = &q->head;
	atomic_fetch_sub(&q->length, 1);
	pthread_mutex_unlock(&q->lock);
	return r;
}

/* A helper waits for the disk instead of the event loop. */
static void *helper_thread(void *arg)
{
	for (;;) {
		struct request *r = pop(&to_load);

		(void)*(volatile char *)(content + r->page * PAGE);
		push(&loaded, r);
	}
	return arg;
}

/* "Send" the page, and check that we sent the right one. */
static void serve(unsigned long page)
{
	static unsigned long out[PAGE / sizeof(long)];

	memcpy(out, content + page * PAGE, PAGE);
	atomic_signal_fence(memory_order_seq_cst);
	if (*(volatile unsigned long *)out != page) {
		fprintf(stderr, "wrong content for page %lu\n", page);
		exit(1);
	}
}

static int compare(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;

	return (x > y) - (x < y);
}

static double median(double *v)
{
	qsort(v, ROUNDS, sizeof(*v), compare);
	return v[ROUNDS / 2];
}

/* Experiment 1: cost of one check, in ns. */
static double query_cost(int mode)
{
	unsigned int seed = 1;
	uint64_t start = now_ns();

	for (int i = 0; i < QUERIES; i++)
		if (!present(mode, rand_r(&seed) % HOT))
			die("a hot page is missing");
	return (double)(now_ns() - start) / QUERIES;
}

/* Experiment 2: requests per second when everything is in memory. */
static double hot_throughput(int mode)
{
	unsigned int seed = 2;
	uint64_t start = now_ns();

	for (int i = 0; i < HOT_REQUESTS; i++) {
		unsigned long page = rand_r(&seed) % HOT;

		if (!present(mode, page))
			die("a hot page is missing");
		serve(page);
	}
	return HOT_REQUESTS * 1e9 / (now_ns() - start);
}

/*
 * Experiment 3: requests arrive at a fixed rate and 1% of them need the disk.
 * Latency is counted from the arrival time, so waiting in line is included.
 */
static void mixed_latency(int mode, double *p50, double *p99)
{
	static struct request requests[REQUESTS];
	static double latency[REQUESTS];
	unsigned int seed = 3;
	int next = 0, done = 0, hot = 0;
	uint64_t start;

	/* the kernel drops the cold pages, and the server is not told */
	if (madvise(content + HOT * PAGE, (PAGES - HOT) * PAGE, MADV_DONTNEED))
		die("madvise");

	start = now_ns() + 1000000;
	while (done < REQUESTS) {
		struct request *r;

		if (atomic_load(&loaded.length)) {
			r = pop(&loaded);
			serve(r->page);
			done++;
			continue;
		}
		if (next == REQUESTS || now_ns() < start + next * (1000000000ULL / RATE))
			continue;

		r = &requests[next];
		r->arrival = start + next * (1000000000ULL / RATE);
		if (next % COLD_EVERY == COLD_EVERY / 2)
			r->page = HOT + next / COLD_EVERY * 37 % (PAGES - HOT);
		else
			r->page = rand_r(&seed) % HOT;
		next++;

		if (!present(mode, r->page)) {
			push(&to_load, r);
			continue;
		}
		serve(r->page);
		done++;
		if (r->page < HOT)
			latency[hot++] = (now_ns() - r->arrival) / 1000.0;
	}
	qsort(latency, hot, sizeof(*latency), compare);
	*p50 = latency[hot / 2];
	*p99 = latency[hot * 99 / 100];
}

static void setup(void)
{
	struct uffdio_api api = { .api = UFFD_API };
	struct uffdio_register reg = { .mode = UFFDIO_REGISTER_MODE_MISSING };
	pthread_t thread;
	int fd;

	fd = open("/dev/ept", O_RDONLY);
	if (fd < 0)
		die("/dev/ept");
	ept = mmap(NULL, 1UL << 39, PROT_READ, MAP_PRIVATE, fd, 0);
	if (ept == MAP_FAILED)
		die("mmap ept");
	close(fd);
	pagemap_fd = open("/proc/self/pagemap", O_RDONLY);
	if (pagemap_fd < 0)
		die("pagemap");

	content = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (content == MAP_FAILED)
		die("mmap content");
	madvise(content, PAGES * PAGE, MADV_NOHUGEPAGE);

	uffd = syscall(SYS_userfaultfd, O_CLOEXEC | UFFD_USER_MODE_ONLY);
	if (uffd < 0 || ioctl(uffd, UFFDIO_API, &api))
		die("userfaultfd");
	reg.range.start = (unsigned long)content;
	reg.range.len = PAGES * PAGE;
	if (ioctl(uffd, UFFDIO_REGISTER, &reg))
		die("UFFDIO_REGISTER");

	for (unsigned long page = 0; page < HOT; page++)
		load_page(page);

	to_load.tail = &to_load.head;
	loaded.tail = &loaded.head;
	pthread_mutex_init(&to_load.lock, NULL);
	pthread_mutex_init(&loaded.lock, NULL);
	pthread_cond_init(&to_load.ready, NULL);
	pthread_cond_init(&loaded.ready, NULL);
	for (int i = 0; i < WORKERS; i++)
		if (pthread_create(&thread, NULL, disk_thread, NULL) ||
		    pthread_create(&thread, NULL, helper_thread, NULL))
			die("pthread_create");
}

int main(void)
{
	double cost[MODES][ROUNDS], rate[MODES][ROUNDS];
	double p50[MODES][ROUNDS], p99[MODES][ROUNDS];

	setup();
	for (int r = 0; r < ROUNDS; r++) {
		for (int mode = NONE; mode < MODES; mode++)
			cost[mode][r] = query_cost(mode);
		for (int mode = NONE; mode <= EPT; mode++)
			rate[mode][r] = hot_throughput(mode);
		for (int mode = NONE; mode <= EPT; mode++)
			mixed_latency(mode, &p50[mode][r], &p99[mode][r]);
	}

	printf("Median of %d rounds\n\n", ROUNDS);
	printf("1. Cost of one check (ns, loop overhead subtracted)\n");
	{
		double base = median(cost[NONE]);

		for (int mode = MINCORE; mode < MODES; mode++)
			printf("   %-8s %8.0f\n", names[mode], median(cost[mode]) - base);
	}
	printf("\n2. Requests per second, all pages in memory\n");
	for (int mode = NONE; mode <= EPT; mode++)
		printf("   %-8s %8.0f\n", names[mode], median(rate[mode]));
	printf("\n3. Latency of requests for pages in memory, 1%% other requests need the disk (us)\n");
	printf("   %-8s %8s %8s\n", "", "p50", "p99");
	for (int mode = NONE; mode <= EPT; mode++)
		printf("   %-8s %8.1f %8.1f\n", names[mode], median(p50[mode]), median(p99[mode]));
	return 0;
}
