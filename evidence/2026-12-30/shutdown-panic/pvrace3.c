// pvrace3 <受害进程的线程数 T> <受害进程的映射份数 M> <断开进程数 D> <每个断开进程的映射份数 L> <页数 N> [exit]
// 受害进程：同一个文件私有映射 M 份，T 个线程不停地一起读当前页的每一份；最后逐份写它（写时复制，自己不触发断开）。
// 断开进程：各有 L 份私有映射（对象引用数 > 1），一份一份地写当前页，每写一次内核就断开源页在所有进程里的映射。
// 普通用户即可运行，不碰任何驱动。跑完停住等着被查，收到 SIGKILL 才走。
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
extern char **environ;
#define PG 4096ul
#define F "/tmp/pvrace3.pg"
typedef struct { _Atomic long page, ready, cut, wrote, last, again, done; } ctl_t; // page：当前页号（1 起）
static ctl_t *C; static int T, M, D, L; static long N; static char **al; static volatile unsigned sink;
static inline unsigned long tsc(void) { unsigned a, d; __asm__ volatile("rdtsc" : "=a"(a), "=d"(d)); return (unsigned long)d << 32 | a; }
#define W(c) while (!(c)) __builtin_ia32_pause()
static void *victim(void *v) { long t = (long)v; unsigned x = 0;
    for (long i = 0; i < N; i++) { atomic_fetch_add(&C->ready, 1); W(atomic_load(&C->page) > i);
        while (atomic_load_explicit(&C->cut, memory_order_relaxed) < (long)D * (i + 1)) for (int m = 0; m < M; m++) x += *(volatile char *)(al[m] + i * PG + t * 64); // 一起读
        if (t == 0) { for (int m = 0; m < M; m++) *(volatile char *)(al[m] + i * PG) = 1; atomic_store(&C->wrote, i + 1); }                                     // 逐份写时复制
        while (atomic_load_explicit(&C->last, memory_order_relaxed) < i + 1) for (int m = 0; m < M; m++) x += *(volatile char *)(al[m] + i * PG + t * 64);
        for (int m = 0; m < M; m++) x += *(volatile char *)(al[m] + i * PG + t * 64); atomic_fetch_add(&C->again, 1); W(atomic_load(&C->again) >= (long)T * (i + 1)); }
    sink = x; return 0; }
static char *priv(int fd, int split) { char *a = mmap(0, (N + 3) * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0); a[(N + 2) * PG] = 1; if (split) mprotect(a + (N + 1) * PG, PG, PROT_READ); return a; }
static void child(char k) {
    int nul = open("/dev/null", O_RDWR); dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); int fd = open(F, O_RDWR); int n = k == 'v' ? M : L + 1; al = malloc(sizeof(char *) * n);
    for (int m = 0; m < n; m++) al[m] = priv(fd, k != 'v');
    if (k == 'v') { pthread_t th[64]; for (long t = 0; t < T; t++) pthread_create(&th[t], 0, victim, (void *)t); for (int t = 0; t < T; t++) pthread_join(th[t], 0); atomic_store(&C->done, 1); while (1) pause(); }
    unsigned long r = tsc() | 1;
    for (long i = 0; i < N; i++) { atomic_fetch_add(&C->ready, 1); W(atomic_load(&C->page) > i);
        for (int m = 0; m < L; m++) { r = r * 6364136223846793005ull + 1442695040888963407ull; unsigned long e = tsc() + (r >> 40) % 30000; while (tsc() < e) __builtin_ia32_pause(); al[m][i * PG] = 1; }
        atomic_fetch_add(&C->cut, 1); W(atomic_load(&C->wrote) > i); if (k == '0') { al[L][i * PG] = 1; atomic_store(&C->last, i + 1); } }
    while (1) pause();
}
int main(int c, char **v) {
    T = atoi(v[1]); M = atoi(v[2]); D = atoi(v[3]); L = atoi(v[4]); N = atol(v[5]); int fd = open("/tmp/pvrace3.ctl", O_RDWR | O_CREAT, 0644); ftruncate(fd, 4096); C = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (c > 6) { child(v[6][0]); return 0; }
    memset(C, 0, sizeof *C); int pf = open(F, O_RDWR | O_CREAT | O_TRUNC, 0644); char b[PG]; memset(b, 7, PG); for (long i = 0; i < N + 3; i++) pwrite(pf, b, PG, i * PG);
    char *w = mmap(0, (N + 3) * PG, PROT_READ, MAP_SHARED, pf, 0); unsigned x = 0; for (long i = 0; i < N + 3; i++) x += w[i * PG]; sink = x; munmap(w, (N + 3) * PG);
    pid_t pr[64]; struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i <= D; i++) { char k[2] = {i == D ? 'v' : '0' + i, 0}; char *av[] = {v[0], v[1], v[2], v[3], v[4], v[5], k, 0}; posix_spawn(&pr[i], v[0], 0, 0, av, environ); }
    for (long i = 0; i < N; i++) { W(atomic_load(&C->ready) >= (long)(T + D) * (i + 1)); atomic_store(&C->page, i + 1); }
    int w8 = 0; while (!atomic_load(&C->done) && w8++ < 600) usleep(100000); clock_gettime(CLOCK_MONOTONIC, &t1);
    printf("受害进程 %d 线程 × %d 份，断开进程 %d × %d 份，%ld 页，%.1f s，完成 %ld；受害进程 %d，断开进程", T, M, D, L, N, (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9, C->done, pr[D]); for (int i = 0; i < D; i++) printf(" %d", pr[i]); printf("\n"); return 0;
}
