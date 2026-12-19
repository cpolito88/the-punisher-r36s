/*
 * rt_support.c - support functions the lifted code needs and win32hle does not provide.
 */
#include <stdint.h>
#include <time.h>

/* rdtsc (217 uses in pun.exe, timing and profiling): the lifted code calls __rdtsc().
 * Monotonic counter in nanoseconds, i.e. a 1 GHz CPU: same behaviour on x86-64 and aarch64. */
extern int g_prof_rdtsc;
void punisher_prof_rdtsc(void);
uint64_t __rdtsc(void) {
    if (g_prof_rdtsc) punisher_prof_rdtsc();
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
