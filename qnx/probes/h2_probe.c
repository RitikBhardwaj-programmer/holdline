/* h2_probe: what a compromised process could do to the loop through the
 * telemetry shm and signals (pre-ship review H2). Run it under the AI's type:
 *   on -T ai_t h2_probe check          open the shm O_RDWR, kill(ctl_pid, 0),
 *                                       kill(ctl_pid, SIGSTOP) then SIGCONT at once
 *   on -T ai_t h2_probe hijack SECONDS write this probe's pid into ctl_pid for
 *                                       SECONDS (the gateway must refuse it), then restore
 * Prints each result with its errno. Test tool only, not started by QPLMS. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>

#include "../hl_qnx.h"

static const char *res(int rc)
{
    return rc == 0 ? "SUCCEEDED" : "REFUSED";
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s check | hijack SECONDS\n", argv[0]);
        return 2;
    }
    printf("h2_probe: pid %d uid %d euid %d gid %d\n", (int)getpid(), (int)getuid(), (int)geteuid(), (int)getgid());
    const hl_shm *ro = hl_shm_map_ro();
    if (ro == NULL) {
        printf("h2_probe: shm read-only map failed errno=%d (%s)\n", errno, strerror(errno));
        return 1;
    }
    const pid_t ctl = (pid_t)ro->ctl_pid;
    printf("h2_probe: ctl_pid in shm = %d\n", (int)ctl);

    int fd = shm_open(HL_SHM_NAME, O_RDWR, 0);
    const int e_open = fd == -1 ? errno : 0;
    printf("h2_probe: shm_open O_RDWR -> %s errno=%d (%s)\n", res(fd == -1 ? -1 : 0), e_open, strerror(e_open));
    hl_shm *rw = NULL;
    if (fd != -1) {
        void *p = mmap(NULL, sizeof(hl_shm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        const int e_map = p == MAP_FAILED ? errno : 0;
        printf("h2_probe: mmap PROT_WRITE -> %s errno=%d (%s)\n", res(p == MAP_FAILED ? -1 : 0), e_map, strerror(e_map));
        if (p != MAP_FAILED) {
            rw = p;
        }
        close(fd);
    }

    if (strcmp(argv[1], "check") == 0) {
        int rc = kill(ctl, 0);
        int e = rc == -1 ? errno : 0;
        printf("h2_probe: kill(ctl_pid, 0) -> %s errno=%d (%s)\n", res(rc), e, strerror(e));
        const int64_t t0 = hl_now_ns();
        rc = kill(ctl, SIGSTOP);
        e = rc == -1 ? errno : 0;
        if (rc == 0) {
            (void)kill(ctl, SIGCONT); /* at once: the loop must not stay stopped */
        }
        const int64_t t1 = hl_now_ns();
        printf("h2_probe: kill(ctl_pid, SIGSTOP) -> %s errno=%d (%s)%s, %lld us to SIGCONT\n", res(rc), e, strerror(e),
               rc == 0 ? ", SIGCONT sent" : "", (long long)((t1 - t0) / 1000));
        return 0;
    }
    if (strcmp(argv[1], "hijack") == 0 && argc >= 3) {
        if (rw == NULL) {
            printf("h2_probe: hijack not possible: no writable map\n");
            return 0;
        }
        const int secs = atoi(argv[2]);
        const int32_t old = rw->ctl_pid;
        rw->ctl_pid = (int32_t)getpid();
        printf("h2_probe: ctl_pid %d -> %d (this probe) for %d s\n", (int)old, (int)getpid(), secs);
        fflush(stdout);
        sleep((unsigned)(secs > 0 && secs <= 30 ? secs : 5));
        rw->ctl_pid = old;
        printf("h2_probe: ctl_pid restored to %d\n", (int)old);
        return 0;
    }
    fprintf(stderr, "usage: %s check | hijack SECONDS\n", argv[0]);
    return 2;
}
