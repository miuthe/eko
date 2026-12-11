/*
 * Demo ECU: an ordinary QNX I2C and CAN client. It would run unchanged on real
 * hardware with the same sensors.
 *
 * Every 10 ms it reads both sensors with a kernel-enforced timeout, validates
 * them, and runs a small safety state machine:
 *
 *   OK        fresh, plausible data
 *   DEGRADED  running on the last good data
 *   SAFE      no good data for 100 ms: outputs must be forced to a safe value
 *
 * It returns to OK, and uses new data again, after 10 good cycles in a row.
 * Its state goes out on the CAN bus at 10 Hz.
 */
#include "proto.h"

#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <hw/i2c.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/can_dcmd.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <time.h>
#include <unistd.h>

#define PERIOD_NS      10000000u    /* 100 Hz */
#define IO_TIMEOUT_NS  3000000u     /* per transaction */
#define LATE_US        1000.0       /* per transaction */
#define SAFE_CYCLES    10           /* 100 ms without good data */
#define GOOD_CYCLES    10
#define LATE_CYCLES    2            /* one late but valid reading is tolerated */
#define STUCK_CYCLES   20           /* 200 ms of identical IMU samples */
#define CAN_CYCLES     10           /* publish at 10 Hz */
#define MAX_CYCLES     60000        /* 10 minutes of log */
#define PRIORITY       30

typedef enum { ST_OK, ST_DEGRADED, ST_SAFE } state_t;
typedef enum { D_NONE, D_LATE, D_TIMEOUT, D_ERROR, D_CORRUPT, D_STUCK,
               D_NO_DRIVER, D_COUNT } diag_t;

static const char *const state_names[] = ECU_STATE_NAMES;
static const char *const diag_names[D_COUNT] = {
    "none", "late", "timeout", "bus-error", "corrupt", "stuck", "no-driver",
};

typedef struct {
    double  t_ms;                   /* CLOCK_MONOTONIC */
    float   io_us;                  /* both transactions */
    float   jitter_us;
    float   accel_x, temp_c;
    uint8_t state, diag;
} record_t;

typedef struct {
    state_t  state;
    double   accel_x, temp;         /* values in use: the last good ones */
    int      good, bad;             /* consecutive cycles */
    uint64_t trouble;               /* ClockCycles() when OK was lost */

    /* Previous readings, good or not, to tell whether new ones make sense. */
    uint8_t  last_accel[6];
    int      repeats;
    double   last_temp;
    int      have_temp;
} ecu_t;

static volatile sig_atomic_t g_stop;
static double                g_cycles_per_us;
static int                   g_fd = -1;
static int                   g_can_fd = -1;
static long                  g_can_sent, g_can_failed;
static record_t              g_log[MAX_CYCLES];

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static diag_t read_regs(uint32_t addr, uint8_t reg, uint8_t *out, size_t len)
{
    struct {
        i2c_sendrecv_t hdr;
        uint8_t        data[IMU_BURST_LEN];
    } m;
    uint64_t timeout = IO_TIMEOUT_NS;
    uint64_t start;
    int      rc;

    if (g_fd == -1) {
        g_fd = open(EKO_I2C_PATH, O_RDWR);
        if (g_fd == -1) {
            return D_NO_DRIVER;
        }
    }
    memset(&m, 0, sizeof(m));
    m.hdr.slave.addr = addr;
    m.hdr.slave.fmt  = I2C_ADDRFMT_7BIT;
    m.hdr.send_len   = 1;
    m.hdr.recv_len   = (uint32_t)len;
    m.hdr.stop       = 1;
    m.data[0]        = reg;

    start = ClockCycles();
    /* Applies to the next kernel call only: the MsgSend inside devctl(). */
    (void)TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                       NULL, &timeout, NULL);
    rc = devctl(g_fd, DCMD_I2C_SENDRECV, &m, sizeof(m), NULL);

    if (rc == EBADF || rc == ESRCH || rc == ENXIO) {
        /* The driver may have died: reconnect on the next read. */
        (void)close(g_fd);
        g_fd = -1;
        return rc == ENXIO ? D_ERROR : D_NO_DRIVER;
    }
    if (rc == ETIMEDOUT || rc == EINTR) {
        return D_TIMEOUT;
    }
    if (rc != EOK) {
        return D_ERROR;
    }
    memcpy(out, m.data, len);
    return (double)(ClockCycles() - start) / g_cycles_per_us > LATE_US ? D_LATE : D_NONE;
}

static double now_ms(void)
{
    struct timespec ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

static void put_be16(uint8_t *p, int v)
{
    p[0] = (uint8_t)(((unsigned)v >> 8) & 0xFFu);
    p[1] = (uint8_t)((unsigned)v & 0xFFu);
}

/* A CAN failure is counted but never disturbs the sensor loop. */
static void publish(state_t state, diag_t diag, double ax, double temp)
{
    static uint16_t sequence;
    uint64_t        timeout = IO_TIMEOUT_NS;
    CAN_MSG         m;
    int             rc;

    if (g_can_fd == -1) {
        g_can_fd = open(EKO_CAN_TX_PATH, O_RDWR);
        if (g_can_fd == -1) {
            g_can_failed++;
            return;
        }
    }
    memset(&m, 0, sizeof(m));
    m.mid    = ECU_CAN_ID;
    m.len    = ECU_CAN_LEN;
    m.dat[0] = (uint8_t)state;
    m.dat[1] = (uint8_t)diag;
    put_be16(&m.dat[2], (int)lround(ax * 1000.0));
    put_be16(&m.dat[4], (int)lround(temp * 100.0));
    put_be16(&m.dat[6], sequence++);

    (void)TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                       NULL, &timeout, NULL);
    rc = devctl(g_can_fd, CAN_DEVCTL_TX_FRAME_RAW, &m, sizeof(m), NULL);
    if (rc == EOK) {
        g_can_sent++;
        return;
    }
    g_can_failed++;
    if (rc == EBADF || rc == ESRCH || rc == ENXIO) {
        (void)close(g_can_fd);
        g_can_fd = -1;
    }
}

static int be16(const uint8_t *p)
{
    return (int16_t)(uint16_t)(((unsigned)p[0] << 8) | p[1]);
}

/*
 * Plausibility limits for a vehicle at rest on a test bench. A temperature must
 * also agree with the previous reading, which catches isolated glitches. Small
 * errors inside these limits cannot be detected.
 */
static int plausible(double ax, double ay, double az, double temp, double prev_temp,
                     int have_prev)
{
    return fabs(ax) < 0.5 && fabs(ay) < 0.5 && fabs(az - 1.0) < 0.2 &&
           temp > -40.0 && temp < 85.0 &&
           (!have_prev || fabs(temp - prev_temp) < 5.0);
}

/* The bus answered: but are these numbers believable? */
static diag_t check(ecu_t *e, const uint8_t *imu, const uint8_t *tmp, diag_t diag,
                    double *accel_x, double *temp)
{
    *accel_x = be16(imu) / IMU_LSB_PER_G;
    *temp    = be16(tmp) / 256.0;

    /* The TMP102 always sends its four low bits as zero. */
    if ((tmp[1] & 0x0Fu) != 0 ||
        !plausible(*accel_x, be16(imu + 2) / IMU_LSB_PER_G, be16(imu + 4) / IMU_LSB_PER_G,
                   *temp, e->last_temp, e->have_temp)) {
        diag = D_CORRUPT;
    }
    e->last_temp = *temp;
    e->have_temp = 1;

    /* A live accelerometer never repeats itself for long. */
    if (memcmp(e->last_accel, imu, sizeof(e->last_accel)) == 0) {
        e->repeats++;
    } else {
        e->repeats = 0;
    }
    memcpy(e->last_accel, imu, sizeof(e->last_accel));
    if (diag == D_NONE && e->repeats >= STUCK_CYCLES) {
        diag = D_STUCK;
    }
    return diag;
}

/* One step of the safety state machine. */
static void update(ecu_t *e, diag_t diag, double accel_x, double temp, int cycles,
                   uint64_t start, uint64_t now)
{
    const state_t before = e->state;
    const double  seconds = cycles / 100.0;

    if (diag == D_NONE) {
        e->bad = 0;
        if (++e->good >= GOOD_CYCLES) {
            e->state = ST_OK;
        }
        if (e->state == ST_OK) {
            e->accel_x = accel_x;
            e->temp    = temp;
        }
    } else {
        e->good = 0;
        if (++e->bad >= SAFE_CYCLES) {
            e->state = ST_SAFE;
        } else if (e->state == ST_OK && (diag != D_LATE || e->bad >= LATE_CYCLES)) {
            e->state = ST_DEGRADED;
        }
    }

    if (e->state == before) {
        if (cycles % 100 == 0 && cycles > 0) {
            printf("[%7.2fs] %-8s accel_x=%+.3f g  temp=%.2f C\n", seconds,
                   state_names[e->state], e->accel_x, e->temp);
        }
        return;
    }
    if (before == ST_OK) {
        e->trouble = start;
    }
    if (e->state == ST_OK) {
        printf("[%7.2fs] %-8s -> OK        after %.0f ms\n", seconds, state_names[before],
               (double)(now - e->trouble) / g_cycles_per_us / 1e3);
    } else {
        printf("[%7.2fs] %-8s -> %-8s  cause: %s\n", seconds, state_names[before],
               state_names[e->state], diag_names[diag]);
    }
}

static int compare_float(const void *a, const void *b)
{
    float x = *(const float *)a;
    float y = *(const float *)b;

    return (x > y) - (x < y);
}

static void print_percentiles(const char *what, float *v, int n)
{
    qsort(v, (size_t)n, sizeof(v[0]), compare_float);
    printf("%s p50=%.1fus p99=%.1fus max=%.1fus\n", what, v[n / 2], v[n * 99 / 100],
           v[n - 1]);
}

static void report(int n, const char *csv)
{
    static float v[MAX_CYCLES];
    long         diags[D_COUNT] = { 0 };

    if (n == 0) {
        return;
    }
    for (int i = 0; i < n; i++) {
        diags[g_log[i].diag]++;
        v[i] = g_log[i].io_us;
    }
    printf("\ncycles=%d", n);
    for (int d = 0; d < D_COUNT; d++) {
        printf(" %s=%ld", diag_names[d], diags[d]);
    }
    printf("\nCAN    sent=%ld failed=%ld\n", g_can_sent, g_can_failed);
    print_percentiles("I/O   ", v, n);
    for (int i = 0; i < n; i++) {
        v[i] = g_log[i].jitter_us;
    }
    print_percentiles("jitter", v, n);

    if (csv != NULL) {
        FILE *fp = fopen(csv, "w");

        if (fp == NULL) {
            perror(csv);
            return;
        }
        (void)fprintf(fp, "t_ms,io_us,jitter_us,accel_x_g,temp_c,state,diag\n");
        for (int i = 0; i < n; i++) {
            const record_t *r = &g_log[i];

            (void)fprintf(fp, "%.1f,%.1f,%.1f,%.3f,%.2f,%s,%s\n", r->t_ms, r->io_us,
                          r->jitter_us, r->accel_x, r->temp_c,
                          state_names[r->state], diag_names[r->diag]);
        }
        (void)fclose(fp);
        printf("log written to %s\n", csv);
    }
}

int main(int argc, char *argv[])
{
    const char        *csv = NULL;
    struct sched_param sp = { .sched_priority = PRIORITY };
    struct sigaction   sa = { .sa_handler = on_signal };
    struct sigevent    ev;
    struct itimerspec  it = { .it_value = { .tv_nsec = PERIOD_NS },
                              .it_interval = { .tv_nsec = PERIOD_NS } };
    struct _pulse      pulse;
    timer_t            timer;
    ecu_t              ecu = { .state = ST_DEGRADED, .trouble = ClockCycles() };
    uint64_t           previous;
    int                cycles = 0, limit = MAX_CYCLES;
    int                opt, chid, coid;

    while ((opt = getopt(argc, argv, "o:t:")) != -1) {
        if (opt == 'o') {
            csv = optarg;
        } else if (opt == 't' && atoi(optarg) > 0 && atoi(optarg) <= MAX_CYCLES / 100) {
            limit = atoi(optarg) * 100;
        } else {
            (void)fprintf(stderr, "usage: demo-ecu [-t seconds (1-600)] [-o log.csv]\n");
            return 2;
        }
    }
    g_cycles_per_us = (double)SYSPAGE_ENTRY(qtime)->cycles_per_sec / 1e6;
    (void)setvbuf(stdout, NULL, _IOLBF, 0);
    (void)sigaction(SIGINT, &sa, NULL);
    (void)sigaction(SIGTERM, &sa, NULL);
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0) {
        (void)fprintf(stderr, "demo-ecu: running without real-time priority\n");
    }

    chid = ChannelCreate(_NTO_CHF_PRIVATE);
    coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    SIGEV_PULSE_INIT(&ev, coid, PRIORITY, _PULSE_CODE_MINAVAIL, 0);
    if (chid == -1 || coid == -1 || timer_create(CLOCK_MONOTONIC, &ev, &timer) == -1 ||
        timer_settime(timer, 0, &it, NULL) == -1) {
        perror("demo-ecu: timer");
        return 1;
    }
    printf("demo-ecu: reading %s at 100 Hz\n", EKO_I2C_PATH);
    previous = ClockCycles();

    while (!g_stop && cycles < limit) {
        uint8_t   imu[IMU_BURST_LEN] = { 0 }, tmp[2] = { 0 };
        record_t *r = &g_log[cycles];
        uint64_t  start, now;
        double    accel_x = 0.0, temp = 0.0;
        diag_t    diag, second;

        if (MsgReceivePulse(chid, &pulse, sizeof(pulse), NULL) == -1) {
            continue;                       /* interrupted by a signal */
        }
        start = ClockCycles();
        r->t_ms = now_ms();
        r->jitter_us = (float)fabs((double)(start - previous) / g_cycles_per_us -
                                   PERIOD_NS / 1000.0);
        previous = start;

        diag   = read_regs(IMU_ADDR, IMU_REG_ACCEL_XOUT, imu, sizeof(imu));
        second = read_regs(TEMP_ADDR, TEMP_REG_VALUE, tmp, sizeof(tmp));
        now    = ClockCycles();
        if (second > diag) {
            diag = second;
        }
        if (diag <= D_LATE) {
            diag = check(&ecu, imu, tmp, diag, &accel_x, &temp);
        }
        update(&ecu, diag, accel_x, temp, cycles, start, now);

        r->io_us   = (float)((double)(now - start) / g_cycles_per_us);
        r->accel_x = (float)ecu.accel_x;
        r->temp_c  = (float)ecu.temp;
        r->state   = (uint8_t)ecu.state;
        r->diag    = (uint8_t)diag;
        if (cycles % CAN_CYCLES == 0) {
            publish(ecu.state, diag, ecu.accel_x, ecu.temp);
        }
        cycles++;
    }
    report(cycles, csv);
    return 0;
}
