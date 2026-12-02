/* Gate G3: kill the server behind a path with SIGKILL and measure how long
 * QPLMS takes to bring a new one back (the path opens again and is served
 * by a different pid).
 *
 *   g3_restart_time [-p path] [-w timeout_s]
 *
 * Prints: old pid, new pid, restart time in ms. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/neutrino.h>

static int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* pid of the process serving path, or -1 if it does not open. */
static pid_t server_pid(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd == -1) {
        return -1;
    }
    struct _server_info info;
    pid_t pid = -1;
    if (ConnectServerInfo(0, fd, &info) != -1) {
        pid = info.pid;
    }
    close(fd);
    return pid;
}

int main(int argc, char **argv)
{
    const char *path = "/dev/hl_hello";
    int timeout_s = 10;
    int opt;
    while ((opt = getopt(argc, argv, "p:w:")) != -1) {
        switch (opt) {
        case 'p': path = optarg; break;
        case 'w': timeout_s = atoi(optarg); break;
        default:
            fprintf(stderr, "usage: %s [-p path] [-w timeout_s]\n", argv[0]);
            return 2;
        }
    }

    pid_t old = server_pid(path);
    if (old == -1) {
        fprintf(stderr, "g3: %s is not served now: %s\n", path, strerror(errno));
        return 1;
    }
    const int64_t t0 = now_ns();
    if (kill(old, SIGKILL) == -1) {
        fprintf(stderr, "g3: kill %d: %s\n", (int)old, strerror(errno));
        return 1;
    }
    const int64_t limit = t0 + (int64_t)timeout_s * 1000000000LL;
    struct timespec nap = { 0, 1000000 }; /* poll every 1 ms */
    for (;;) {
        pid_t now = server_pid(path);
        if (now != -1 && now != old) {
            const int64_t dt = now_ns() - t0;
            printf("g3: old pid %d, new pid %d, restart %lld.%03lld ms, kill_t_ns=%lld\n", (int)old, (int)now,
                   (long long)(dt / 1000000), (long long)(dt / 1000 % 1000), (long long)t0);
            return 0;
        }
        if (now_ns() > limit) {
            fprintf(stderr, "g3: no new server after %d s\n", timeout_s);
            return 3;
        }
        nanosleep(&nap, NULL);
    }
}
