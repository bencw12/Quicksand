// Kernel anonymous-memory allocation rate: mmap SIZE_MB of anonymous memory
// and touch it sequentially, timing only the touching.
// Usage: bench_page_touch SIZE_MB MODE [REPS=5]
//   MODE touch:  write one byte per 4 KB page (page fault + kernel zeroing only)
//        memset: write every byte (fault + zeroing + a user-space fill)
//        thp-touch / thp-memset: the same with MADV_HUGEPAGE (2 MB pages);
//        the plain modes use MADV_NOHUGEPAGE.
// Prints one line per repetition: seconds and GB/s. Each repetition maps fresh
// memory and unmaps it afterwards.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

static double now(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(int argc, char **argv) {
	if (argc < 3) {
		fprintf(stderr, "usage: %s SIZE_MB touch|memset|thp-touch|thp-memset [REPS]\n", argv[0]);
		return 1;
	}
	size_t len = (size_t)atol(argv[1]) << 20;
	const char *mode = argv[2];
	int reps = argc > 3 ? atoi(argv[3]) : 5;
	int thp = !strncmp(mode, "thp-", 4), fill = strstr(mode, "memset") != NULL;

	for (int r = 0; r < reps; r++) {
		// 2 MB of slack so the region can start on a huge-page boundary.
		char *raw = mmap(NULL, len + (2 << 20), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (raw == MAP_FAILED) { perror("mmap"); return 1; }
		char *p = (char *)(((unsigned long)raw + (2 << 20) - 1) & ~((2UL << 20) - 1));
		if (madvise(p, len, thp ? MADV_HUGEPAGE : MADV_NOHUGEPAGE)) perror("madvise");
		double t = now();
		if (fill)
			memset(p, 0xab, len);
		else
			for (size_t i = 0; i < len; i += 4096) p[i] = 1;
		t = now() - t;
		printf("%s %zu MB: %.1f ms, %.2f GB/s\n", mode, len >> 20, t * 1e3, len / t / (1 << 30));
		munmap(raw, len + (2 << 20));
	}
	return 0;
}
