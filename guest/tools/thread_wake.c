// How long a thread blocked in the kernel takes to run again once another thread wakes it, in
// this guest: the waiter blocks on a semaphore; the waker spins `idle` microseconds (so the
// waiter's CPU has gone idle), stamps the time and signals. The waiter stamps as it returns.
// A spinning waiter is the control: the same hop with nothing to wake.
//
//   clang -O2 -o thread_wake thread_wake.c && ./thread_wake [rounds] [idle_us]
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

static mach_timebase_info_data_t timebase;
static dispatch_semaphore_t sem;
static _Atomic uint64_t signaled;
static _Atomic int go;
static int rounds = 2000;
static uint64_t *lat;
static int spinning;

static uint64_t ns(uint64_t t) { return t * timebase.numer / timebase.denom; }

static void spin_us(uint64_t us)
{
	const uint64_t end = mach_absolute_time() + us * 1000 * timebase.denom / timebase.numer;
	while (mach_absolute_time() < end)
		;
}

static void *waiter(void *arg)
{
	(void)arg;
	for (int i = 0; i < rounds; i++) {
		if (spinning) {
			while (atomic_load_explicit(&go, memory_order_acquire) == 0)
				;
			atomic_store_explicit(&go, 0, memory_order_relaxed);
		} else {
			dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
		}
		lat[i] = mach_absolute_time() - atomic_load_explicit(&signaled, memory_order_acquire);
	}
	return NULL;
}

static int cmp(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? -1 : x > y;
}

static void run(const char *name, int spin, uint64_t idle)
{
	spinning = spin;
	pthread_t t;
	pthread_create(&t, NULL, waiter, NULL);
	for (int i = 0; i < rounds; i++) {
		spin_us(idle);
		atomic_store_explicit(&signaled, mach_absolute_time(), memory_order_release);
		if (spin)
			atomic_store_explicit(&go, 1, memory_order_release);
		else
			dispatch_semaphore_signal(sem);
		// The waiter stamps before the next round's spin ends: idle is far longer than a wake.
	}
	pthread_join(t, NULL);
	qsort(lat, rounds, sizeof lat[0], cmp);
	printf("%-28s n %d  p50 %6.1f  p90 %6.1f  p99 %6.1f  min %6.1f  max %7.1f us\n", name, rounds,
	       ns(lat[rounds / 2]) / 1e3, ns(lat[rounds * 9 / 10]) / 1e3, ns(lat[rounds * 99 / 100]) / 1e3,
	       ns(lat[0]) / 1e3, ns(lat[rounds - 1]) / 1e3);
}

int main(int argc, char **argv)
{
	if (argc > 1)
		rounds = atoi(argv[1]);
	uint64_t idle = argc > 2 ? strtoull(argv[2], NULL, 10) : 1000;
	mach_timebase_info(&timebase);
	lat = calloc(rounds, sizeof lat[0]);
	sem = dispatch_semaphore_create(0);
	char name[64];
	snprintf(name, sizeof name, "spin, idle %llu us", (unsigned long long)idle);
	run(name, 1, idle);
	snprintf(name, sizeof name, "semaphore, idle %llu us", (unsigned long long)idle);
	run(name, 0, idle);
	snprintf(name, sizeof name, "semaphore, idle 20 us");
	run(name, 0, 20);
	return 0;
}
