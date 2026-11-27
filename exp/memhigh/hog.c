// hog: allocate memory as fast as the kernel allows.
// Usage: hog THREADS TOTAL_MB OUT
// Maps TOTAL_MB of anonymous 4 KB-page memory, split evenly between THREADS
// threads (pinned to the CPUs of the process's affinity mask, one each), and
// each thread writes one byte per page of its share. Never frees; holds the
// memory until killed. Each thread timestamps every MB it finishes.
// Prints "armed" once its own bookkeeping memory is touched, then waits for
// SIGUSR1; prints "done" when all threads finish and writes OUT with one line
// per MB: unix_us thread mb_done_by_thread.
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static int nthreads;
static size_t per_mb;
static char *base;
static uint64_t **stamps;
static int cpus[256];
static volatile int go;

static uint64_t now_us(void) {
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	return ts.tv_sec * 1000000ULL + ts.tv_nsec / 1000;
}

static void on_usr1(int s) { (void)s; go = 1; }

static void *worker(void *arg) {
	long id = (long)arg;
	cpu_set_t set;
	CPU_ZERO(&set);
	CPU_SET(cpus[id], &set);
	pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
	while (!go) usleep(100);
	char *p = base + id * (per_mb << 20);
	for (size_t mb = 0; mb < per_mb; mb++) {
		for (size_t off = 0; off < (1 << 20); off += 4096) p[(mb << 20) + off] = 1;
		stamps[id][mb] = now_us();
	}
	return NULL;
}

int main(int argc, char **argv) {
	if (argc != 4) { fprintf(stderr, "usage: %s THREADS TOTAL_MB OUT\n", argv[0]); return 1; }
	nthreads = atoi(argv[1]);
	per_mb = (size_t)atol(argv[2]) / nthreads;
	cpu_set_t aff;
	sched_getaffinity(0, sizeof(aff), &aff);
	int n = 0;
	for (int c = 0; c < CPU_SETSIZE && n < nthreads; c++)
		if (CPU_ISSET(c, &aff)) cpus[n++] = c;
	if (n < nthreads) { fprintf(stderr, "affinity mask has only %d CPUs\n", n); return 1; }
	signal(SIGUSR1, on_usr1);
	base = mmap(NULL, nthreads * (per_mb << 20), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (base == MAP_FAILED) { perror("mmap"); return 1; }
	madvise(base, nthreads * (per_mb << 20), MADV_NOHUGEPAGE);
	stamps = malloc(nthreads * sizeof(*stamps));
	pthread_t th[nthreads];
	for (long i = 0; i < nthreads; i++) {
		stamps[i] = malloc(per_mb * sizeof(uint64_t));
		memset(stamps[i], 0, per_mb * sizeof(uint64_t));  // touched now, not during the run
		pthread_create(&th[i], NULL, worker, (void *)i);
	}
	FILE *out = fopen(argv[3], "w");
	if (!out) { perror(argv[3]); return 1; }
	printf("armed\n");
	fflush(stdout);
	for (int i = 0; i < nthreads; i++) pthread_join(th[i], NULL);
	printf("done\n");
	fflush(stdout);
	for (int i = 0; i < nthreads; i++)
		for (size_t mb = 0; mb < per_mb; mb++) fprintf(out, "%lu %d %zu\n", stamps[i][mb], i, mb + 1);
	fclose(out);
	pause();
	return 0;
}
