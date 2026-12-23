/* Names Horizon's newlib lacks (included before every source). */
#ifndef NX_COMPAT_H
#define NX_COMPAT_H
#include <time.h>
#ifndef CLOCK_THREAD_CPUTIME_ID
#define CLOCK_THREAD_CPUTIME_ID CLOCK_MONOTONIC
#endif
#ifndef CLOCK_PROCESS_CPUTIME_ID
#define CLOCK_PROCESS_CPUTIME_ID CLOCK_MONOTONIC
#endif
#endif
