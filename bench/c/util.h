#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/prctl.h>

static inline int64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ll + t.tv_nsec; }
static inline void sleep_until(int64_t ns) {
    struct timespec t = {ns / 1000000000ll, ns % 1000000000ll};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL)) {}
}
static inline void precise_timers(void) { prctl(PR_SET_TIMERSLACK, 1ul); }

/* --name VALUE from the command line, else the default (fails when it is NULL). */
static inline const char *opt(int argc, char **argv, const char *name, const char *dflt) {
    for (int i = 1; i + 1 < argc; i++) if (!strncmp(argv[i], "--", 2) && !strcmp(argv[i] + 2, name)) return argv[i + 1];
    if (!dflt) { fprintf(stderr, "%s: --%s is missing\n", argv[0], name); exit(2); }
    return dflt;
}
static inline double num(int argc, char **argv, const char *name, const char *dflt) { return atof(opt(argc, argv, name, dflt)); }
