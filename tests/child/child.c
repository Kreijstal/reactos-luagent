/* A tiny child process for the spawn tests. It is built for the same target
 * as luagent, so the tests do not depend on a target-side Python (a
 * cross-built luagent running under wine cannot spawn the host's python3).
 *
 *   child outerr     write "out" to stdout and "err" to stderr, no newline
 *   child sleep MS   sleep MS milliseconds, then exit 0
 *   child line TEXT  print TEXT followed by a newline
 */
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L /* nanosleep */
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

static void sleep_ms(long ms)
{
#ifdef _WIN32
    Sleep((DWORD) ms);
#else
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
#endif
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "outerr") == 0) {
        fputs("out", stdout);
        fflush(stdout);
        fputs("err", stderr);
        fflush(stderr);
        return 0;
    }
    if (argc >= 3 && strcmp(argv[1], "sleep") == 0) {
        sleep_ms(strtol(argv[2], NULL, 10));
        return 0;
    }
    if (argc >= 3 && strcmp(argv[1], "line") == 0) {
        puts(argv[2]);
        return 0;
    }
    fputs("usage: child outerr | sleep MS | line TEXT\n", stderr);
    return 2;
}
