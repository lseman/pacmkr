#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Fork from this small, freshly exec'd launcher so the measured child's RSS
 * high-water mark does not inherit the Python replay server's metadata heap. */
int main(int argc, char **argv) {
    if (argc < 3) return 125;
    struct timespec start, end;
    if (clock_gettime(CLOCK_MONOTONIC, &start)) return 125;
    pid_t child = fork();
    if (child < 0) return 125;
    if (!child) {
        execvp(argv[2], argv + 2);
        perror("benchmark exec");
        _exit(127);
    }
    int status;
    struct rusage usage;
    while (wait4(child, &status, 0, &usage) < 0)
        if (errno != EINTR) return 125;
    if (clock_gettime(CLOCK_MONOTONIC, &end)) return 125;
    FILE *file = fopen(argv[1], "w");
    if (!file) return 125;
    double ms = (end.tv_sec - start.tv_sec) * 1000.0 + (end.tv_nsec - start.tv_nsec) / 1000000.0;
    fprintf(file, "%.6f %ld\n", ms, usage.ru_maxrss);
    if (fclose(file)) return 125;
    return WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 125;
}
