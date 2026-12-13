#ifndef MACGL_COMPAT_H
#define MACGL_COMPAT_H

/* Functions the 10.6 SDK lacks, implemented in toolchain/compat.c. */
#include <sys/types.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int clockid_t;
#define CLOCK_REALTIME 0
#define CLOCK_MONOTONIC 6
#define CLOCK_MONOTONIC_RAW 4
#define CLOCK_PROCESS_CPUTIME_ID 12
#define CLOCK_THREAD_CPUTIME_ID 16

int clock_gettime(clockid_t clock, struct timespec *ts);

char *strndup(const char *s, size_t n);
size_t strnlen(const char *s, size_t n);

#ifdef __cplusplus
}
#endif

#endif
