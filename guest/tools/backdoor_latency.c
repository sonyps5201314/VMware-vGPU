// backdoor_latency：从客体用户态量 VMware 各类陷入的往返用时，给进程内后端选门铃方式作依据。
//
//   cpuid         一次 CPUID：每次都退出到 VMM、在 VMM 里就答完（不回 vmx 用户态），作基线。
//   GETVERSION    backdoor 命令 10（端口 0x5658 的 in）。
//   MESSAGE open  backdoor 命令 30 子命令 0：开一条 RPCI 通道。GuestMsg 在 vmx 用户态（Codex 时期的
//   MESSAGE close 子命令 6：关通道。                       研究：VMM 以请求 327 交 vmx 的 vCPU 线程）。
//
// 用法：backdoor_latency [轮数，缺省 20000]
//       backdoor_latency probe <命令号> [轮数，缺省 200]：量一个 vmx 不认识的命令号。耗时同 GETVERSION（约 5 us）
//       说明 VMM 把它交给了 vmx 用户态（进程内后端在 vmx 里登记的命令能收到），亚微秒说明 VMM 自己就拒了。
// 编译：cc -O2 -o backdoor_latency backdoor_latency.c
#include <mach/mach_time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BDOOR_MAGIC 0x564D5868u
#define BDOOR_PORT 0x5658u
#define CMD_GETVERSION 10u
#define CMD_MESSAGE 30u
#define MESSAGE_OPEN 0u
#define MESSAGE_CLOSE 6u
#define MESSAGE_SUCCESS 1u
#define RPCI_PROTOCOL 0x49435052u
#define GUESTMSG_FLAG_COOKIE 0x80000000u

typedef struct {
	uint32_t ax, bx, cx, dx, si, di;
} Regs;

static inline void backdoor(Regs *r) {
	__asm__ volatile("inl %%dx, %%eax"
	                 : "+a"(r->ax), "+b"(r->bx), "+c"(r->cx), "+d"(r->dx), "+S"(r->si), "+D"(r->di)
	                 :
	                 : "memory");
}

static inline void cpuid0(void) {
	uint32_t a = 0, b, c = 0, d;
	__asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d) : : "memory");
}

static mach_timebase_info_data_t tb;

static uint64_t ns(uint64_t ticks) {
	return ticks * tb.numer / tb.denom;
}

static int cmp(const void *a, const void *b) {
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? -1 : x > y;
}

static void report(const char *name, uint64_t *t, int n) {
	qsort(t, (size_t)n, sizeof *t, cmp);
	printf("%-14s n=%-6d min %7.2f  p50 %7.2f  p90 %7.2f  p99 %8.2f  max %9.2f us\n", name, n, t[0] / 1e3,
	       t[n / 2] / 1e3, t[n * 9 / 10] / 1e3, t[n * 99 / 100] / 1e3, t[n - 1] / 1e3);
}

int main(int argc, char **argv) {
	mach_timebase_info(&tb);
	if (argc > 2 && strcmp(argv[1], "probe") == 0) {
		uint32_t cmd = (uint32_t)strtoul(argv[2], NULL, 0);
		int k = argc > 3 ? atoi(argv[3]) : 200;
		if (k < 10) {
			k = 10;
		}
		uint64_t *p = malloc(sizeof(uint64_t) * (size_t)k);
		if (!p) {
			return 1;
		}
		Regs r = {0};
		for (int i = 0; i < k; i++) {
			r = (Regs){BDOOR_MAGIC, 0x11111111u, cmd, BDOOR_PORT, 0x22222222u, 0x33333333u};
			uint64_t a = mach_absolute_time();
			backdoor(&r);
			p[i] = ns(mach_absolute_time() - a);
		}
		printf("命令 %#x 返回 eax %#x ebx %#x ecx %#x edx %#x esi %#x edi %#x\n", cmd, r.ax, r.bx, r.cx, r.dx,
		       r.si, r.di);
		char name[32];
		snprintf(name, sizeof name, "probe %#x", cmd);
		report(name, p, k);
		return 0;
	}
	int n = argc > 1 ? atoi(argv[1]) : 20000;
	if (n < 100) {
		n = 100;
	}
	uint64_t *t = malloc(sizeof(uint64_t) * (size_t)n);
	uint64_t *u = malloc(sizeof(uint64_t) * (size_t)n);
	if (!t || !u) {
		return 1;
	}

	Regs v = {BDOOR_MAGIC, ~BDOOR_MAGIC, CMD_GETVERSION, BDOOR_PORT, 0, 0};
	backdoor(&v);
	if (v.bx != BDOOR_MAGIC) {
		printf("backdoor 不应答（ebx %#x）：不在 VMware 里或 backdoor 被限制\n", v.bx);
		return 1;
	}
	printf("VMware backdoor 版本 %u，产品类型 %u\n", v.ax, v.cx);

	for (int i = 0; i < n; i++) {
		uint64_t a = mach_absolute_time();
		cpuid0();
		t[i] = ns(mach_absolute_time() - a);
	}
	report("cpuid", t, n);

	for (int i = 0; i < n; i++) {
		Regs r = {BDOOR_MAGIC, ~BDOOR_MAGIC, CMD_GETVERSION, BDOOR_PORT, 0, 0};
		uint64_t a = mach_absolute_time();
		backdoor(&r);
		t[i] = ns(mach_absolute_time() - a);
	}
	report("GETVERSION", t, n);

	int m = n / 4;
	for (int i = 0; i < m; i++) {
		Regs r = {BDOOR_MAGIC, RPCI_PROTOCOL | GUESTMSG_FLAG_COOKIE, CMD_MESSAGE | (MESSAGE_OPEN << 16),
		          BDOOR_PORT, 0, 0};
		uint64_t a = mach_absolute_time();
		backdoor(&r);
		t[i] = ns(mach_absolute_time() - a);
		if (!((r.cx >> 16) & MESSAGE_SUCCESS)) {
			printf("开 RPCI 通道失败（ecx %#x）\n", r.cx);
			return 1;
		}
		Regs c = {BDOOR_MAGIC, 0, CMD_MESSAGE | (MESSAGE_CLOSE << 16), BDOOR_PORT | (r.dx & 0xFFFF0000u), r.si,
		          r.di};
		a = mach_absolute_time();
		backdoor(&c);
		u[i] = ns(mach_absolute_time() - a);
		if (!((c.cx >> 16) & MESSAGE_SUCCESS)) {
			printf("关 RPCI 通道失败（ecx %#x）\n", c.cx);
			return 1;
		}
	}
	report("MESSAGE open", t, m);
	report("MESSAGE close", u, m);
	return 0;
}
