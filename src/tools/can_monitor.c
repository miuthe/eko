/* Prints CAN frames, decodes those of demo-ecu and counts the missing ones. */
#include "proto.h"

#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/can_dcmd.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>

#define READ_TIMEOUT_NS 200000000u

static const char *const state_names[] = ECU_STATE_NAMES;

static int be16(const uint8_t *p)
{
    return (int16_t)(uint16_t)(((unsigned)p[0] << 8) | p[1]);
}

static double now_seconds(void)
{
    struct timespec ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void print_frame(const CAN_MSG *m)
{
    printf("%03x [%u]", (unsigned)m->mid, (unsigned)m->len);
    for (unsigned i = 0; i < m->len && i < CAN_MSG_DATA_MAX_CAN; i++) {
        printf(" %02x", m->dat[i]);
    }
    if (m->mid == ECU_CAN_ID && m->len == ECU_CAN_LEN && m->dat[0] < 3) {
        printf("  %-8s accel_x=%+.3f g  temp=%.2f C", state_names[m->dat[0]],
               be16(&m->dat[2]) / 1000.0, be16(&m->dat[4]) / 100.0);
    }
    printf("\n");
    (void)fflush(stdout);
}

int main(int argc, char *argv[])
{
    double   end = 1e18;
    long     frames = 0, lost = 0;
    int      fd = -1, have_seq = 0, opt;
    uint16_t seq = 0;

    while ((opt = getopt(argc, argv, "t:")) != -1) {
        if (opt != 't' || atoi(optarg) <= 0) {
            (void)fprintf(stderr, "usage: can-monitor [-t seconds]\n");
            return 2;
        }
        end = now_seconds() + atoi(optarg);
    }

    while (now_seconds() < end) {
        uint64_t timeout = READ_TIMEOUT_NS;
        CAN_MSG  m;
        int      rc;

        if (fd == -1) {
            fd = open(EKO_CAN_RX_PATH, O_RDWR);
            if (fd == -1) {
                (void)usleep(50000);
                continue;
            }
        }
        memset(&m, 0, sizeof(m));
        (void)TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                           NULL, &timeout, NULL);
        rc = devctl(fd, CAN_DEVCTL_RX_FRAME_RAW_BLOCK, &m, sizeof(m), NULL);
        if (rc == ETIMEDOUT || rc == EINTR) {
            continue;
        }
        if (rc != EOK) {
            (void)close(fd);          /* the driver restarted */
            fd = -1;
            continue;
        }
        frames++;
        if (m.mid == ECU_CAN_ID && m.len == ECU_CAN_LEN) {
            uint16_t n = (uint16_t)be16(&m.dat[6]);

            if (have_seq) {
                lost += (uint16_t)(n - seq - 1u);
            }
            seq = n;
            have_seq = 1;
        }
        print_frame(&m);
    }
    printf("CAN frames=%ld lost=%ld\n", frames, lost);
    return 0;
}
