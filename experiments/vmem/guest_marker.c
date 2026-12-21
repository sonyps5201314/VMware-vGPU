// 客体端：锁定一页匿名内存，写入 magic 与随机 nonce，之后每毫秒递增计数器，
// 同时观察宿主是否写入了 host 字段（用于验证宿主→客体方向，只读映射时应保持 0）。
//   clang -O2 -o guest_marker guest_marker.c && ./guest_marker 20
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

struct probe {
	char magic[16];
	uint8_t nonce[32];
	volatile uint64_t counter;
	volatile uint64_t host;
};

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
	const double seconds = argc > 1 ? atof(argv[1]) : 20;
	struct probe *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (p == MAP_FAILED || mlock(p, 4096) != 0) {
		perror("mmap/mlock");
		return 1;
	}
	memcpy(p->magic, "JKVMEMPROBE-v1\0", 16);
	arc4random_buf(p->nonce, sizeof p->nonce);
	printf("NONCE ");
	for (size_t i = 0; i < sizeof p->nonce; i++)
		printf("%02x", p->nonce[i]);
	printf("\n");
	fflush(stdout);
	const double start = now();
	uint64_t seen = 0;
	while (now() - start < seconds) {
		p->counter++;
		if (p->host != seen) {
			seen = p->host;
			printf("HOST %llu at counter %llu (+%.3fs)\n", (unsigned long long)seen,
			       (unsigned long long)p->counter, now() - start);
			fflush(stdout);
		}
		usleep(1000);
	}
	printf("DONE counter %llu host %llu\n", (unsigned long long)p->counter, (unsigned long long)p->host);
	return 0;
}
