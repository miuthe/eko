/*
 * ekod: supervisor of the virtual devices.
 *
 * Reads a scenario file, runs each device in its own eko-worker process,
 * restarts any worker that dies, and plays a timeline of faults.
 *
 *   /dev/eko/ctl   read: status of all devices; write: "kill NAME"
 *
 * One thread per device blocks in waitpid(), so a death is noticed at once and
 * devices cannot delay each other.
 */
#include "ctlnode.h"
#include "ini.h"
#include "proto.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_DEVICES     4
#define MAX_EVENTS      64
#define READY_TIMEOUT   2000    /* ms */
#define SHORT_LIFE_MS   500.0   /* a worker that dies sooner is crash-looping */
#define MAX_SHORT_LIVES 5

extern char **environ;

typedef enum { DEV_STARTING, DEV_UP, DEV_DOWN, DEV_FAILED } dev_state_t;

static const char *const state_names[] = { "starting", "up", "down", "FAILED" };

typedef struct {
    /* Fixed after start-up. */
    char        name[16];
    char        type[8];
    char        config[64];
    unsigned    uid;

    /* Protected by g_lock. */
    dev_state_t state;
    pid_t       pid;
    unsigned    restarts;
    double      recovery_ms;    /* of the last restart */
    uint64_t    killed_at;      /* ClockCycles() of a deliberate kill, or 0 */
} device_t;

typedef struct {
    uint32_t at_ms;
    char     command[80];
} event_t;

static device_t        g_dev[MAX_DEVICES];
static size_t          g_ndev;
static event_t         g_event[MAX_EVENTS];
static size_t          g_nevents, g_next_event;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static const char     *g_worker = "./eko-worker";
static FILE           *g_log;
static bool            g_stopping;

static double cycles_to_ms(uint64_t cycles)
{
    return (double)cycles * 1e3 / (double)SYSPAGE_ENTRY(qtime)->cycles_per_sec;
}

static double now_ms(void)
{
    struct timespec ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

static void sleep_ms(double ms)
{
    if (ms > 0.0) {
        struct timespec ts = {
            .tv_sec  = (time_t)(ms / 1e3),
            .tv_nsec = (long)((ms - (double)(time_t)(ms / 1e3) * 1e3) * 1e6),
        };

        (void)clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL);
    }
}

/* One event to the console and to the CSV log. */
static void log_event(const char *device, const char *event, const char *fmt, ...)
{
    char    detail[128];
    va_list ap;

    va_start(ap, fmt);
    (void)vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);

    (void)pthread_mutex_lock(&g_lock);
    printf("ekod: %-6s %-8s %s\n", device, event, detail);
    (void)fflush(stdout);
    if (g_log != NULL) {
        (void)fprintf(g_log, "%.1f,%s,%s,%s\n", now_ms(), device, event, detail);
        (void)fflush(g_log);
    }
    (void)pthread_mutex_unlock(&g_lock);
}

static void set_state(device_t *d, dev_state_t state)
{
    (void)pthread_mutex_lock(&g_lock);
    d->state = state;
    (void)pthread_mutex_unlock(&g_lock);
}

/* ---- workers ------------------------------------------------------------- */

/* Returns EOK or an errno. */
static int spawn_worker(device_t *d, pid_t *pid)
{
    char              user[32];
    char             *argv[12];
    int               n = 0;
    int               rc;
    posix_spawnattr_t attr;
    sigset_t          none;

    argv[n++] = (char *)g_worker;
    argv[n++] = "-t";
    argv[n++] = d->type;
    argv[n++] = "-n";
    argv[n++] = d->name;
    if (d->config[0] != '\0') {
        argv[n++] = "-c";
        argv[n++] = d->config;
    }
    if (d->uid > 0) {
        (void)snprintf(user, sizeof(user), "%u:%u", d->uid, d->uid);
        argv[n++] = "-U";
        argv[n++] = user;
    }
    argv[n] = NULL;

    /* ekod blocks signals in all its threads; its children must not. */
    (void)sigemptyset(&none);
    rc = posix_spawnattr_init(&attr);
    if (rc != EOK) {
        return rc;
    }
    (void)posix_spawnattr_setsigmask(&attr, &none);
    (void)posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK);
    rc = posix_spawn(pid, g_worker, NULL, &attr, argv, environ);
    (void)posix_spawnattr_destroy(&attr);
    return rc;
}

/* True once the worker's control node answers; false if it never does. */
static bool wait_ready(const device_t *d, pid_t pid)
{
    char path[64];

    (void)snprintf(path, sizeof(path), EKO_CTL_DIR "/%s", d->name);
    for (int i = 0; i < READY_TIMEOUT; i++) {
        siginfo_t info;
        int       fd = open(path, O_RDONLY);

        if (fd != -1) {
            (void)close(fd);
            return true;
        }
        memset(&info, 0, sizeof(info));
        if (waitid(P_PID, (id_t)pid, &info, WEXITED | WNOHANG | WNOWAIT) == 0 &&
            info.si_pid == pid) {
            return false;       /* it died; left for waitpid() to collect */
        }
        sleep_ms(1.0);
    }
    return false;
}

static void *device_thread(void *arg)
{
    device_t *d = arg;
    int       short_lives = 0;
    bool      restart = false;
    uint64_t  down_at = 0;

    for (;;) {
        pid_t  pid;
        int    status = 0;
        bool   stopping, deliberate;
        double started = now_ms();
        int    rc;

        (void)pthread_mutex_lock(&g_lock);
        if (g_stopping) {
            (void)pthread_mutex_unlock(&g_lock);
            return NULL;
        }
        rc = spawn_worker(d, &pid);
        if (rc == EOK) {
            d->pid = pid;
            d->state = DEV_STARTING;
        }
        (void)pthread_mutex_unlock(&g_lock);
        if (rc != EOK) {
            log_event(d->name, "error", "cannot start %s: %s", g_worker, strerror(rc));
            set_state(d, DEV_FAILED);
            return NULL;
        }

        if (wait_ready(d, pid)) {
            (void)pthread_mutex_lock(&g_lock);
            d->state = DEV_UP;
            if (restart) {
                d->restarts++;
                d->recovery_ms = cycles_to_ms(ClockCycles() - down_at);
            }
            (void)pthread_mutex_unlock(&g_lock);
            if (restart) {
                log_event(d->name, "restart", "pid %d back in %.2f ms", (int)pid,
                          d->recovery_ms);
            } else {
                log_event(d->name, "start", "pid %d ready in %.2f ms", (int)pid,
                          now_ms() - started);
            }
        } else {
            (void)kill(pid, SIGKILL);
        }

        while (waitpid(pid, &status, 0) == -1 && errno == EINTR) {
            /* retry */
        }
        (void)pthread_mutex_lock(&g_lock);
        d->pid       = -1;
        d->state     = DEV_DOWN;
        deliberate   = d->killed_at != 0;
        down_at      = deliberate ? d->killed_at : ClockCycles();
        d->killed_at = 0;
        stopping     = g_stopping;
        (void)pthread_mutex_unlock(&g_lock);
        if (stopping) {
            return NULL;
        }

        if (WIFSIGNALED(status)) {
            log_event(d->name, "death", "killed by signal %d", WTERMSIG(status));
        } else {
            log_event(d->name, "death", "exit status %d", WEXITSTATUS(status));
        }

        if (!deliberate) {
            short_lives = now_ms() - started < SHORT_LIFE_MS ? short_lives + 1 : 0;
        }
        if (short_lives >= MAX_SHORT_LIVES) {
            log_event(d->name, "failed", "crash loop, giving up");
            set_state(d, DEV_FAILED);
            return NULL;
        }
        restart = true;
    }
}

static int kill_device(const char *name)
{
    int status = ESRCH;

    (void)pthread_mutex_lock(&g_lock);
    for (size_t i = 0; i < g_ndev; i++) {
        if (strcmp(g_dev[i].name, name) == 0 && g_dev[i].pid > 0) {
            g_dev[i].killed_at = ClockCycles();
            status = kill(g_dev[i].pid, SIGKILL) == 0 ? EOK : errno;
        }
    }
    (void)pthread_mutex_unlock(&g_lock);
    return status;
}

/* ---- commands ------------------------------------------------------------ */

static int write_control(const char *name, const char *command)
{
    char path[64];
    int  fd, status = EOK;

    (void)snprintf(path, sizeof(path), EKO_CTL_DIR "/%s", name);
    fd = open(path, O_WRONLY);
    if (fd == -1) {
        return errno;
    }
    if (write(fd, command, strlen(command)) == -1) {
        status = errno;
    }
    (void)close(fd);
    return status;
}

/* A timeline command: "kill NAME", or "NAME fault ..." / "NAME clear ...". */
static void run_event(const char *line)
{
    char  copy[80];
    char *save = NULL;
    char *first, *rest;
    int   status;

    (void)snprintf(copy, sizeof(copy), "%s", line);
    first = strtok_r(copy, " ", &save);
    rest  = strtok_r(NULL, "", &save);
    if (first == NULL || rest == NULL) {
        return;
    }
    if (strcmp(first, "kill") == 0) {
        log_event(rest, "kill", "SIGKILL");
        status = kill_device(rest);
    } else {
        log_event(first, "inject", "%s", rest);
        status = write_control(first, rest);
    }
    if (status != EOK) {
        log_event(first, "error", "%s: %s", rest, strerror(status));
    }
}

static void *timeline_thread(void *arg)
{
    double start = now_ms();

    (void)arg;
    for (size_t i = 0; i < g_nevents; i++) {
        sleep_ms(start + g_event[i].at_ms - now_ms());
        run_event(g_event[i].command);
        (void)pthread_mutex_lock(&g_lock);
        g_next_event = i + 1;
        (void)pthread_mutex_unlock(&g_lock);
    }
    if (g_nevents > 0) {
        log_event("-", "timeline", "complete");
    }
    return NULL;
}

static size_t build_status(char *buf, size_t size)
{
    size_t len;

    (void)pthread_mutex_lock(&g_lock);
    len = (size_t)snprintf(buf, size, "ekod   pid=%d devices=%zu timeline=%zu/%zu\n",
                           (int)getpid(), g_ndev, g_next_event, g_nevents);
    for (size_t i = 0; i < g_ndev && len < size; i++) {
        const device_t *d = &g_dev[i];

        len += (size_t)snprintf(buf + len, size - len,
                                "  %-6s %-8s pid=%-8d restarts=%u last_recovery=%.2fms\n",
                                d->name, state_names[d->state], (int)d->pid, d->restarts,
                                d->recovery_ms);
    }
    (void)pthread_mutex_unlock(&g_lock);
    return len < size ? len : size - 1;
}

static int run_command(char *line)
{
    char       *save = NULL;
    const char *verb = strtok_r(line, " \t\r\n", &save);
    const char *name = strtok_r(NULL, " \t\r\n", &save);
    int         status;

    if (verb == NULL || name == NULL || strcmp(verb, "kill") != 0) {
        return EINVAL;
    }
    status = kill_device(name);
    if (status == EOK) {
        log_event(name, "kill", "SIGKILL");
    }
    return status;
}

/* ---- start-up and shutdown ----------------------------------------------- */

/* Waits for SIGTERM or SIGINT, then takes the workers down. */
static void *signal_thread(void *arg)
{
    sigset_t *set = arg;
    int       sig;

    while (sigwait(set, &sig) != 0) {
        /* retry */
    }
    (void)pthread_mutex_lock(&g_lock);
    g_stopping = true;
    for (size_t i = 0; i < g_ndev; i++) {
        if (g_dev[i].pid > 0) {
            (void)kill(g_dev[i].pid, SIGTERM);
        }
    }
    (void)pthread_mutex_unlock(&g_lock);
    exit(EXIT_SUCCESS);
}

static int copy_string(char *dst, size_t size, const char *src)
{
    if (src[0] == '\0' || strlen(src) >= size) {
        return -1;
    }
    memcpy(dst, src, strlen(src) + 1);
    return 0;
}

static int parse_number(const char *s, unsigned long max, unsigned long *out)
{
    char *end;

    if (*s < '0' || *s > '9') {
        return -1;
    }
    errno = 0;
    *out = strtoul(s, &end, 10);
    return errno != 0 || *end != '\0' || *out > max ? -1 : 0;
}

/* "[device NAME]" sections and a "[timeline]" of "milliseconds = command". */
static int set_value(void *ctx, const char *section, const char *key,
                     const char *value)
{
    unsigned long n;
    device_t     *d = NULL;

    (void)ctx;
    if (strcmp(section, "timeline") == 0) {
        event_t *e = &g_event[g_nevents];

        if (g_nevents == MAX_EVENTS || parse_number(key, 3600000, &n) != 0 ||
            (g_nevents > 0 && n < g_event[g_nevents - 1].at_ms) ||
            copy_string(e->command, sizeof(e->command), value) != 0) {
            return -1;
        }
        e->at_ms = (uint32_t)n;
        g_nevents++;
        return 0;
    }
    if (strncmp(section, "device ", 7) != 0) {
        return -1;
    }
    for (size_t i = 0; i < g_ndev; i++) {
        if (strcmp(g_dev[i].name, section + 7) == 0) {
            d = &g_dev[i];
        }
    }
    if (d == NULL) {
        if (g_ndev == MAX_DEVICES || strchr(section + 7, '/') != NULL ||
            strcmp(section + 7, EKO_SUPERVISOR) == 0 ||
            copy_string(g_dev[g_ndev].name, sizeof(g_dev[0].name), section + 7) != 0) {
            return -1;
        }
        d = &g_dev[g_ndev++];
        d->pid = -1;
    }
    if (strcmp(key, "type") == 0) {
        return copy_string(d->type, sizeof(d->type), value);
    }
    if (strcmp(key, "config") == 0) {
        return copy_string(d->config, sizeof(d->config), value);
    }
    if (strcmp(key, "uid") == 0 && parse_number(value, 65535, &n) == 0) {
        d->uid = (unsigned)n;
        return 0;
    }
    return -1;
}

static void start_thread(void *(*fn)(void *), void *arg)
{
    pthread_t thread;
    int       rc = pthread_create(&thread, NULL, fn, arg);

    if (rc != EOK) {
        (void)fprintf(stderr, "ekod: pthread_create: %s\n", strerror(rc));
        exit(EXIT_FAILURE);
    }
    (void)pthread_detach(thread);
}

/* Returns true if every device came up. */
static bool wait_all_up(void)
{
    for (int i = 0; i < READY_TIMEOUT; i++) {
        size_t up = 0;

        (void)pthread_mutex_lock(&g_lock);
        for (size_t k = 0; k < g_ndev; k++) {
            up += g_dev[k].state == DEV_UP;
        }
        (void)pthread_mutex_unlock(&g_lock);
        if (up == g_ndev) {
            return true;
        }
        sleep_ms(1.0);
    }
    return false;
}

static void die(const char *what)
{
    (void)fprintf(stderr, "ekod: %s: %s\n", what, strerror(errno));
    (void)kill(getpid(), SIGTERM);    /* take the workers down too */
    sleep_ms(1000.0);
    exit(EXIT_FAILURE);
}

int main(int argc, char *argv[])
{
    static sigset_t     signals;
    const char         *config = NULL;
    const char         *log = NULL;
    dispatch_t         *dpp;
    dispatch_context_t *ctp;
    int                 opt;

    while ((opt = getopt(argc, argv, "c:l:w:")) != -1) {
        switch (opt) {
        case 'c': config = optarg;   break;
        case 'l': log = optarg;      break;
        case 'w': g_worker = optarg; break;
        default:  config = NULL; optind = argc; break;
        }
    }
    if (config == NULL) {
        (void)fprintf(stderr, "usage: ekod -c scenario.ini [-l events.csv] "
                              "[-w path/to/eko-worker]\n");
        return EXIT_FAILURE;
    }
    if (ini_parse(config, set_value, NULL) != 0) {
        return EXIT_FAILURE;
    }
    for (size_t i = 0; i < g_ndev; i++) {
        if (g_dev[i].type[0] == '\0') {
            (void)fprintf(stderr, "%s: device %s needs a type\n", config, g_dev[i].name);
            return EXIT_FAILURE;
        }
    }
    if (g_ndev == 0) {
        (void)fprintf(stderr, "%s: no devices\n", config);
        return EXIT_FAILURE;
    }
    if (log != NULL) {
        g_log = fopen(log, "w");
        if (g_log == NULL) {
            perror(log);
            return EXIT_FAILURE;
        }
        (void)fprintf(g_log, "t_ms,device,event,detail\n");
    }

    /* Blocked here, inherited by every thread, collected by signal_thread. */
    (void)sigemptyset(&signals);
    (void)sigaddset(&signals, SIGTERM);
    (void)sigaddset(&signals, SIGINT);
    (void)pthread_sigmask(SIG_BLOCK, &signals, NULL);
    start_thread(signal_thread, &signals);

    for (size_t i = 0; i < g_ndev; i++) {
        start_thread(device_thread, &g_dev[i]);
    }
    if (!wait_all_up()) {
        errno = ETIMEDOUT;
        die("some devices did not start");
    }

    dpp = dispatch_create();
    if (dpp == NULL) {
        die("dispatch_create");
    }
    if (ctl_attach(dpp, EKO_CTL_DIR "/" EKO_SUPERVISOR, build_status,
                   run_command) == -1) {
        die("cannot register the control node");
    }
    ctp = dispatch_context_alloc(dpp);
    if (ctp == NULL) {
        die("dispatch_context_alloc");
    }
    start_thread(timeline_thread, NULL);

    for (;;) {
        dispatch_context_t *next = dispatch_block(ctp);

        if (next == NULL) {
            die("dispatch_block");
        }
        ctp = next;
        (void)dispatch_handler(ctp);
    }
}
