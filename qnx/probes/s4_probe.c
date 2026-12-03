/* s4_probe: calls the chaos devctls directly, to show what a build or a caller gets.
 *   s4_probe adv-try [logfile]     HL_DCMD_ADV_CTL TRY_PUMP on /dev/advisor
 *   s4_probe sensor-off [logfile]  HL_DCMD_SENSOR_INJECT 0 on /dev/sensor
 * The optional logfile gets the output (QPLMS starts a probe without a terminal).
 * Prints the devctl() return value (an errno, 0 = done). Expected: ENOTTY (25) from a
 * build without -DHOLDLINE_CHAOS, EPERM (1) from a chaos build because this is not the gateway. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "../hl_qnx.h"

/* QPLMS starts the servers and the probe together: wait up to 5 s for the path. */
static int open_retry(const char *path, int flags)
{
    int fd = open(path, flags);
    for (int i = 0; fd == -1 && errno == ENOENT && i < 50; i++) {
        usleep(100000);
        fd = open(path, flags);
    }
    return fd;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s adv-try|sensor-off\n", argv[0]);
        return 2;
    }
    if (argc > 2 && freopen(argv[2], "a", stdout) == NULL) {
        return 1;
    }
    int rc;
    if (strcmp(argv[1], "adv-try") == 0) {
        int fd = open_retry(HL_DEV_ADVISOR, O_RDWR);
        if (fd == -1) {
            perror("open " HL_DEV_ADVISOR);
            return 1;
        }
        hl_adv_ctl c = { HL_ADV_OP_TRY_PUMP, 0, 0, 0 };
        rc = devctl(fd, HL_DCMD_ADV_CTL, &c, sizeof c, NULL);
    } else {
        int fd = open_retry(HL_DEV_SENSOR, O_RDONLY);
        if (fd == -1) {
            perror("open " HL_DEV_SENSOR);
            return 1;
        }
        int32_t m = 0;
        rc = devctl(fd, HL_DCMD_SENSOR_INJECT, &m, sizeof m, NULL);
    }
    printf("%s: devctl returned %d (%s)\n", argv[1], rc, rc == 0 ? "done" : strerror(rc));
    return rc == 0 ? 0 : 1;
}
