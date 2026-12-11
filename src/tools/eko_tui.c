/*
 * eko-tui: full-screen ASCII console.
 *
 * Shows the devices, the application's state (from its CAN frames) and the IMU
 * signal as any I2C client sees it, and injects faults at the press of a key.
 */
#include "proto.h"

#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <hw/i2c.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/can_dcmd.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define FRAME_MS      50            /* 20 frames per second */
#define STATUS_FRAMES 5             /* refresh device status every 250 ms */
#define IO_TIMEOUT_NS 20000000u
#define PLOT_W        70
#define PLOT_H        9             /* odd, so that 0 g has its own row */
#define PLOT_G        0.5           /* full scale */
#define LOG_LINES     4
#define SILENT_MS     1000.0

#define RED    "\033[1;31m"
#define GREEN  "\033[1;32m"
#define YELLOW "\033[1;33m"
#define CYAN   "\033[1;36m"
#define DIM    "\033[2m"
#define OFF    "\033[0m"

typedef struct {
    char   kind;                    /* ' ' none, '*' value, 'x' failed read */
    double value;
} sample_t;

typedef struct {
    char key;
    const char *node;
    const char *command;
    const char *label;
} action_t;

static const action_t actions[] = {
    { '1', "i2c0", "fault imu delay 2000", "latency"  },
    { '2', "i2c0", "fault imu errno EIO",  "errors"   },
    { '3', "i2c0", "fault imu bitflip 8",  "bitflips" },
    { '4', "i2c0", "fault imu hang 500",   "hang"     },
    { '5', "i2c0", "fault imu stuck",      "stuck"    },
    { '6', "can0", "fault can drop",       "CAN loss" },
    { 'k', EKO_SUPERVISOR, "kill i2c0",   "kill I2C driver" },
    { 'l', EKO_SUPERVISOR, "kill can0",   "kill CAN driver" },
};

#define N_ACTIONS (sizeof(actions) / sizeof(actions[0]))

static const char *const state_names[]  = ECU_STATE_NAMES;
static const char *const state_colors[] = { GREEN, YELLOW, RED };

static volatile sig_atomic_t g_stop;
static struct termios        g_saved;
static int                   g_raw;

static char     g_out[16384];
static size_t   g_len;
static sample_t g_plot[PLOT_W];
static char     g_log[LOG_LINES][72];
static double   g_start_ms;

static int      g_i2c_fd = -1, g_can_fd = -1;
static double   g_read_us;
static int      g_app_state = -1;   /* -1 until a frame is seen */
static double   g_app_ms, g_app_accel, g_app_temp;
static long     g_frames, g_lost;
static int      g_have_seq;
static uint16_t g_seq;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static double now_ms(void)
{
    struct timespec ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

static int be16(const uint8_t *p)
{
    return (int16_t)(uint16_t)(((unsigned)p[0] << 8) | p[1]);
}

/* ---- output --------------------------------------------------------------- */

static void emit(const char *fmt, ...)
{
    va_list ap;
    int     n;

    va_start(ap, fmt);
    n = vsnprintf(g_out + g_len, sizeof(g_out) - g_len, fmt, ap);
    va_end(ap);
    if (n > 0) {
        g_len += (size_t)n;
        if (g_len >= sizeof(g_out)) {
            g_len = sizeof(g_out) - 1;
        }
    }
}

static void end_line(void)
{
    emit(OFF "\033[K\r\n");
}

static void flush_screen(void)
{
    size_t done = 0;

    while (done < g_len) {
        ssize_t n = write(STDOUT_FILENO, g_out + done, g_len - done);

        if (n <= 0) {
            if (n == -1 && errno == EINTR) {
                continue;
            }
            g_stop = 1;             /* the terminal is gone */
            break;
        }
        done += (size_t)n;
    }
    g_len = 0;
}

static void add_log(const char *fmt, ...)
{
    char    text[56];
    va_list ap;

    va_start(ap, fmt);
    (void)vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    memmove(g_log[0], g_log[1], sizeof(g_log) - sizeof(g_log[0]));
    (void)snprintf(g_log[LOG_LINES - 1], sizeof(g_log[0]), "%7.2fs  %s",
                   (now_ms() - g_start_ms) / 1e3, text);
}

/* ---- devices -------------------------------------------------------------- */

static size_t read_node(const char *node, char *buf, size_t size)
{
    char    path[64];
    ssize_t n;
    size_t  len = 0;
    int     fd;

    (void)snprintf(path, sizeof(path), EKO_CTL_DIR "/%s", node);
    fd = open(path, O_RDONLY);
    if (fd != -1) {
        while (len + 1 < size && (n = read(fd, buf + len, size - len - 1)) > 0) {
            len += (size_t)n;
        }
        (void)close(fd);
    }
    buf[len] = '\0';
    return len;
}

static int write_node(const char *node, const char *command)
{
    char path[64];
    int  fd, rc = EOK;

    (void)snprintf(path, sizeof(path), EKO_CTL_DIR "/%s", node);
    fd = open(path, O_WRONLY);
    if (fd == -1) {
        return errno;
    }
    if (write(fd, command, strlen(command)) == -1) {
        rc = errno;
    }
    (void)close(fd);
    return rc;
}

/* Bounds the next kernel call, so a faulty driver never freezes the screen. */
static void set_timeout(void)
{
    uint64_t ns = IO_TIMEOUT_NS;

    (void)TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                       NULL, &ns, NULL);
}

static void sample_imu(void)
{
    struct {
        i2c_sendrecv_t hdr;
        uint8_t        data[IMU_BURST_LEN];
    } m;
    sample_t s = { .kind = 'x' };
    int      rc;

    if (g_i2c_fd == -1) {
        g_i2c_fd = open(EKO_I2C_PATH, O_RDWR);
    }
    if (g_i2c_fd != -1) {
        uint64_t start;

        memset(&m, 0, sizeof(m));
        m.hdr.slave.addr = IMU_ADDR;
        m.hdr.slave.fmt  = I2C_ADDRFMT_7BIT;
        m.hdr.send_len   = 1;
        m.hdr.recv_len   = IMU_BURST_LEN;
        m.hdr.stop       = 1;
        m.data[0]        = IMU_REG_ACCEL_XOUT;
        start = ClockCycles();
        set_timeout();
        rc = devctl(g_i2c_fd, DCMD_I2C_SENDRECV, &m, sizeof(m), NULL);
        g_read_us = (double)(ClockCycles() - start) * 1e6 /
                    (double)SYSPAGE_ENTRY(qtime)->cycles_per_sec;
        if (rc == EOK) {
            s.kind  = '*';
            s.value = be16(m.data) / IMU_LSB_PER_G;
        } else if (rc != EIO && rc != ETIMEDOUT && rc != EINTR) {
            (void)close(g_i2c_fd);  /* the driver restarted */
            g_i2c_fd = -1;
        }
    }
    memmove(&g_plot[0], &g_plot[1], sizeof(g_plot) - sizeof(g_plot[0]));
    g_plot[PLOT_W - 1] = s;
}

static void handle_frame(const CAN_MSG *m)
{
    uint16_t seq;

    if (m->mid != ECU_CAN_ID || m->len != ECU_CAN_LEN || m->dat[0] > 2) {
        return;
    }
    g_frames++;
    seq = (uint16_t)be16(&m->dat[6]);
    if (g_have_seq && seq > g_seq) {
        g_lost += seq - g_seq - 1;
    }
    g_seq = seq;
    g_have_seq = 1;
    if (g_app_state != m->dat[0]) {
        add_log("application: %s", state_names[m->dat[0]]);
    }
    g_app_state = m->dat[0];
    g_app_accel = be16(&m->dat[2]) / 1000.0;
    g_app_temp  = be16(&m->dat[4]) / 100.0;
    g_app_ms    = now_ms();
}

static void drain_can(void)
{
    if (g_can_fd == -1) {
        g_can_fd = open(EKO_CAN_RX_PATH, O_RDWR);
    }
    for (int i = 0; g_can_fd != -1 && i < 64; i++) {
        CAN_MSG m;
        int     rc;

        memset(&m, 0, sizeof(m));
        set_timeout();
        rc = devctl(g_can_fd, CAN_DEVCTL_RX_FRAME_RAW_NOBLOCK, &m, sizeof(m), NULL);
        if (rc == EOK) {
            handle_frame(&m);
            continue;
        }
        if (rc != EAGAIN && rc != ETIMEDOUT) {
            (void)close(g_can_fd);
            g_can_fd = -1;
        }
        break;
    }
}

/* ---- screen --------------------------------------------------------------- */

static void draw_devices(char *status)
{
    char *save = NULL;
    int   lines = 0;

    for (char *line = strtok_r(status, "\n", &save); line != NULL;
         line = strtok_r(NULL, "\n", &save)) {
        char     name[16], state[16];
        unsigned restarts;
        int      pid;
        double   recovery;

        if (sscanf(line, " %15s %15s pid=%d restarts=%u last_recovery=%lfms", name, state,
                   &pid, &restarts, &recovery) != 5) {
            continue;
        }
        emit("   /dev/%-6s %s[%-8s]" OFF "  pid %-9d restarts %-4u last recovery %.2f ms",
             name, strcmp(state, "up") == 0 ? GREEN : RED, state, pid, restarts, recovery);
        end_line();
        lines++;
    }
    if (lines == 0) {
        emit("   " RED "ekod is not running");
        end_line();
    }
}

static void draw_application(void)
{
    if (g_app_state < 0) {
        emit("   waiting for CAN frames...");
    } else if (now_ms() - g_app_ms > SILENT_MS) {
        emit("   demo-ecu    " RED "[SILENT  ]" OFF "  no CAN frame for %.1f s",
             (now_ms() - g_app_ms) / 1e3);
    } else {
        emit("   demo-ecu    %s[%-8s]" OFF "  accel %+.3f g   temp %.2f C   frames %ld lost %ld",
             state_colors[g_app_state], state_names[g_app_state], g_app_accel, g_app_temp,
             g_frames, g_lost);
    }
    end_line();
}

static void draw_plot(void)
{
    for (int row = 0; row < PLOT_H; row++) {
        double level = PLOT_G * (1.0 - 2.0 * row / (PLOT_H - 1));

        if (row % 4 == 0) {
            emit(DIM " %+.2f |" OFF, level);
        } else {
            emit(DIM "       |" OFF);
        }
        for (int x = 0; x < PLOT_W; x++) {
            const sample_t *s = &g_plot[x];
            int             at = -1;

            if (s->kind == '*') {
                double v = s->value / PLOT_G;

                v  = v > 1.0 ? 1.0 : (v < -1.0 ? -1.0 : v);
                at = (int)((1.0 - v) * (PLOT_H - 1) / 2.0 + 0.5);
            }
            if (s->kind == 'x' && row == PLOT_H / 2) {
                emit(RED "x" OFF);
            } else if (at == row) {
                /* Off-scale values are implausible: mark them. */
                int wild = s->value > PLOT_G || s->value < -PLOT_G;

                emit("%s%c" OFF, wild ? YELLOW : CYAN, wild ? '!' : '*');
            } else {
                emit("%c", row == PLOT_H / 2 ? '-' : ' ');
            }
        }
        end_line();
    }
}

static void draw_faults(const char *i2c, const char *can)
{
    const char *const text[] = { i2c, can };
    int               n = 0;

    emit("   faults: ");
    for (size_t t = 0; t < 2; t++) {
        const char *p = text[t];

        while ((p = strstr(p, "fault   ")) != NULL) {
            const char *end;
            int         len;

            p += 8;
            end = strstr(p, " rate=");
            len = (int)strcspn(p, "\n");
            if (end != NULL && end - p < len) {
                emit("%s%s%.*s" OFF, n > 0 ? ", " : "", YELLOW, (int)(end - p), p);
                n++;
            }
        }
    }
    if (n == 0) {
        emit(GREEN "none");
    }
    end_line();
}

static void draw(const char *status, const char *i2c, const char *can)
{
    char copy[1024];

    (void)snprintf(copy, sizeof(copy), "%s", status);
    emit("\033[H" CYAN " eKo" OFF " | crash-test console for QNX 8.0 %38.1f s",
         (now_ms() - g_start_ms) / 1e3);
    end_line();
    emit(" ==============================================================================");
    end_line();
    draw_devices(copy);
    draw_application();
    draw_faults(i2c, can);
    emit(" IMU X acceleration read from " EKO_I2C_PATH ", in g   * value  x failed  ! off scale");
    end_line();
    draw_plot();
    emit("   last read: %7.0f us", g_read_us);
    end_line();
    emit(" ------------------------------------------------------------------------------");
    end_line();
    for (int i = 0; i < LOG_LINES; i++) {
        emit(" %s", g_log[i]);
        end_line();
    }
    emit(" 1 latency  2 errors  3 bitflips  4 hang  5 stuck  6 CAN loss");
    end_line();
    emit(" " RED "k" OFF " kill I2C driver   " RED "l" OFF " kill CAN driver   "
         GREEN "c" OFF " clear faults   q quit\033[K\033[J");
    flush_screen();
}

/* ---- input ----------------------------------------------------------------- */

static void handle_key(char key)
{
    if (key == 'q' || key == 3) {
        g_stop = 1;
    } else if (key == 'c') {
        int rc  = write_node("i2c0", "clear");
        int rc2 = write_node("can0", "clear");

        if (rc == EOK) {
            rc = rc2;
        }
        add_log("you: clear faults%s%s", rc ? " - " : "", rc ? strerror(rc) : "");
    }
    for (size_t i = 0; i < N_ACTIONS; i++) {
        if (actions[i].key == key) {
            int rc = write_node(actions[i].node, actions[i].command);

            add_log("you: %s%s%s", actions[i].label, rc ? " - " : "",
                    rc ? strerror(rc) : "");
        }
    }
}

static void setup_terminal(void)
{
    struct termios t;

    if (isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &g_saved) == 0) {
        t = g_saved;
        t.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
        t.c_cc[VMIN]  = 0;
        t.c_cc[VTIME] = 0;
        g_raw = tcsetattr(STDIN_FILENO, TCSANOW, &t) == 0;
    }
    emit("\033[?1049h\033[?25l\033[2J");    /* alternate screen, no cursor */
    flush_screen();
}

static void restore_terminal(void)
{
    emit("\033[?25h\033[?1049l");
    flush_screen();
    if (g_raw) {
        (void)tcsetattr(STDIN_FILENO, TCSANOW, &g_saved);
    }
}

int main(int argc, char *argv[])
{
    static char      status[1024], i2c[2048], can[2048];
    struct sigaction sa = { .sa_handler = on_signal };
    struct pollfd    in = { .fd = STDIN_FILENO, .events = POLLIN };
    double           limit_ms = 1e18, next;
    unsigned         frame = 0;
    int              opt;

    while ((opt = getopt(argc, argv, "t:")) != -1) {
        if (opt != 't' || atoi(optarg) <= 0) {
            (void)fprintf(stderr, "usage: eko-tui [-t seconds]\n");
            return 2;
        }
        limit_ms = atoi(optarg) * 1e3;
    }
    (void)sigaction(SIGINT, &sa, NULL);
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)sigaction(SIGHUP, &sa, NULL);
    for (int i = 0; i < PLOT_W; i++) {
        g_plot[i].kind = ' ';
    }

    g_start_ms = next = now_ms();
    setup_terminal();
    while (!g_stop && now_ms() - g_start_ms < limit_ms) {
        double wait;

        if (frame++ % STATUS_FRAMES == 0) {
            (void)read_node(EKO_SUPERVISOR, status, sizeof(status));
            (void)read_node("i2c0", i2c, sizeof(i2c));
            (void)read_node("can0", can, sizeof(can));
        }
        sample_imu();
        drain_can();
        draw(status, i2c, can);

        next += FRAME_MS;
        while (!g_stop && (wait = next - now_ms()) > 0.0) {
            char key;

            if (poll(&in, 1, (int)wait + 1) > 0) {
                if (read(STDIN_FILENO, &key, 1) == 1) {
                    handle_key(key);
                } else {
                    in.fd = -1;             /* end of file: no more keys */
                }
            }
        }
        if (now_ms() - next > 1000.0) {
            next = now_ms();                /* do not replay a long pause */
        }
    }
    restore_terminal();
    return 0;
}
