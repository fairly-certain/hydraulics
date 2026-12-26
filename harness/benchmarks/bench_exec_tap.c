#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/*
 * Transparent execv tap for Phase 7 Cradle E2E benchmarking.
 * Redirects stdout/stderr to CRADLE_BENCH_TTY (a PTY slave opened by bench_cradle.py)
 * so both C stdio (scrcpy) and Blood stdio (hydraulics) emit line-buffered output
 * with zero buffering bias, records exact CLOCK_MONOTONIC exec timestamp + PID
 * to CRADLE_BENCH_META, optionally appends CRADLE_BENCH_EXTRA_ARGS (space-separated,
 * e.g. "--no-control --no-audio" for safe physical phone tests), and execv's
 * CRADLE_BENCH_TARGET while preserving argv[0] for accurate `ps` matching.
 */
int main(int argc, char **argv) {
    const char *target = getenv("CRADLE_BENCH_TARGET");
    if (!target || !target[0]) {
        fprintf(stderr, "bench_exec_tap: CRADLE_BENCH_TARGET not set\n");
        return 126;
    }

    /* Check if this is an IPC/metadata subcommand (sessions / focus / doctor / version / legacy):
     * pass straight through transparently without redirecting stdout/stderr or logging! */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "sessions") == 0 ||
            strcmp(argv[i], "focus") == 0 ||
            strcmp(argv[i], "doctor") == 0 ||
            strcmp(argv[i], "version") == 0 ||
            strcmp(argv[i], "--list-sessions") == 0 ||
            strcmp(argv[i], "--focus-serial") == 0 ||
            strncmp(argv[i], "--focus-serial=", 15) == 0 ||
            strcmp(argv[i], "--version") == 0 ||
            strcmp(argv[i], "-v") == 0 ||
            strcmp(argv[i], "-V") == 0 ||
            strcmp(argv[i], "--help") == 0) {
            execv(target, argv);
            fprintf(stderr, "bench_exec_tap: execv(%s) failed: %s\n", target, strerror(errno));
            return 127;
        }
    }

    const char *tty_path = getenv("CRADLE_BENCH_TTY");
    if (tty_path && tty_path[0]) {
        int fd = open(tty_path, O_WRONLY | O_NOCTTY);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            if (fd > STDERR_FILENO) {
                close(fd);
            }
        }
    }

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    unsigned long long now_ns =
        (unsigned long long)ts.tv_sec * 1000000000ULL + (unsigned long long)ts.tv_nsec;

    const char *meta_path = getenv("CRADLE_BENCH_META");
    if (meta_path && meta_path[0]) {
        int mfd = open(meta_path, O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (mfd >= 0) {
            char line[256];
            int n = snprintf(line, sizeof(line), "exec pid=%ld mono_ns=%llu argv0=%s\n",
                             (long)getpid(), now_ns, argc > 0 ? argv[0] : "");
            if (n > 0) {
                size_t wlen = (size_t)n;
                if (wlen >= sizeof(line)) {
                    wlen = sizeof(line) - 1;
                    line[wlen - 1] = '\n';
                }
                ssize_t _w = write(mfd, line, wlen);
                (void)_w;
            }
            close(mfd);
        }
    }

    const char *extra = getenv("CRADLE_BENCH_EXTRA_ARGS");
    int extra_cap = 16;
    char *extra_copy = NULL;
    char **new_argv = (char **)calloc((size_t)(argc + extra_cap + 2), sizeof(char *));
    if (!new_argv) {
        return 126;
    }

    int out_i = 0;
    for (int i = 0; i < argc; i++) {
        new_argv[out_i++] = argv[i];
    }
    if (extra && extra[0]) {
        extra_copy = strdup(extra);
        if (extra_copy) {
            char *saveptr = NULL;
            char *tok = strtok_r(extra_copy, " \t", &saveptr);
            while (tok && out_i < argc + extra_cap) {
                new_argv[out_i++] = tok;
                tok = strtok_r(NULL, " \t", &saveptr);
            }
        }
    }
    new_argv[out_i] = NULL;

    execv(target, new_argv);
    fprintf(stderr, "bench_exec_tap: execv(%s) failed: %s\n", target, strerror(errno));
    free(extra_copy);
    free(new_argv);
    return 127;
}
