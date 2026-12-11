/*
 * eko-worker: hosts one virtual device in its own process.
 *
 *   /dev/NAME...     the device, with its standard QNX devctl() interface
 *   /dev/eko/NAME   control: write a fault command, read the status
 *
 * The process is single-threaded and never blocks on a client: a "hang" fault
 * keeps the client's rcvid and replies later, so control stays responsive.
 * Once its paths are registered, it gives up root for good.
 */
#include "worker.h"
#include "ctlnode.h"
#include "proto.h"

#include <errno.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/neutrino.h>
#include <sys/procmgr.h>
#include <sys/stat.h>
#include <sys/syspage.h>
#include <time.h>
#include <unistd.h>

#define MAX_HELD      32u      /* clients that can hang at the same time */
#define HANG_TICK_NS  5000000L
#define PULSE_PRIO    21
#define LAT_SAMPLES   4096u

typedef struct {
    rcvid_t  rcvid;
    uint64_t expires;          /* ClockCycles() value */
} held_t;

faults_t g_faults;

static const device_t        *g_device;
static char                   g_name[16];
static dispatch_t            *g_dpp;
static resmgr_connect_funcs_t g_connect_funcs;
static resmgr_io_funcs_t      g_io_funcs;

static uint64_t g_cps;         /* ClockCycles() increments per second */
static timer_t  g_hang_timer;
static held_t   g_held[MAX_HELD];
static size_t   g_nheld;

static uint32_t g_lat_ns[LAT_SAMPLES];
static uint64_t g_lat_count;

void worker_die(const char *what)
{
    (void)fprintf(stderr, "eko-worker %s: %s: %s\n", g_name, what, strerror(errno));
    exit(EXIT_FAILURE);
}

/* ---- hang fault: withheld replies ------------------------------------- */

static void set_hang_timer(long ns)
{
    struct itimerspec it = {
        .it_value    = { .tv_nsec = ns },
        .it_interval = { .tv_nsec = ns },
    };

    (void)timer_settime(g_hang_timer, 0, &it, NULL);
}

static void release_held(size_t i, int error)
{
    (void)MsgError(g_held[i].rcvid, error);
    g_held[i] = g_held[--g_nheld];
    if (g_nheld == 0) {
        set_hang_timer(0);
    }
}

static int hold_reply(resmgr_context_t *ctp, uint32_t ms)
{
    if (g_nheld == MAX_HELD) {
        return EBUSY;
    }
    g_held[g_nheld].rcvid   = ctp->rcvid;
    g_held[g_nheld].expires = ClockCycles() + g_cps / 1000u * ms;
    if (g_nheld++ == 0) {
        set_hang_timer(HANG_TICK_NS);
    }
    return _RESMGR_NOREPLY;
}

/* Pulse handler: the hang is over, report it as a bus timeout. */
static int hang_tick(message_context_t *ctp, int code, unsigned flags, void *handle)
{
    uint64_t now = ClockCycles();

    (void)ctp;
    (void)code;
    (void)flags;
    (void)handle;
    for (size_t i = g_nheld; i-- > 0;) {
        if (now >= g_held[i].expires) {
            release_held(i, ETIMEDOUT);
        }
    }
    return 0;
}

/* The client wants out (its timeout fired, a signal, or it died). */
static int io_unblock(resmgr_context_t *ctp, io_pulse_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_unblock_default(ctp, msg, ocb);

    if (status != (int)_RESMGR_DEFAULT) {
        return status;
    }
    if (g_device->cancel != NULL && g_device->cancel(ctp->rcvid)) {
        (void)MsgError(ctp->rcvid, EINTR);
        return _RESMGR_NOREPLY;
    }
    for (size_t i = 0; i < g_nheld; i++) {
        if (g_held[i].rcvid == ctp->rcvid) {
            release_held(i, EINTR);
            break;
        }
    }
    return _RESMGR_NOREPLY;
}

/* Sleep for the bulk of the delay, then spin for microsecond accuracy. */
static void delay_us(uint32_t us)
{
    uint64_t end = ClockCycles() + g_cps * us / 1000000u;

    if (us > 3000u) {
        uint64_t        ns = (uint64_t)(us - 2000u) * 1000u;
        struct timespec ts = {
            .tv_sec  = (time_t)(ns / 1000000000u),
            .tv_nsec = (long)(ns % 1000000000u),
        };

        (void)clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL);
    }
    while (ClockCycles() < end) {
        /* spin */
    }
}

int worker_common_faults(resmgr_context_t *ctp, size_t target)
{
    uint32_t param;

    if (fault_hit(&g_faults, target, FAULT_HANG, &param)) {
        return hold_reply(ctp, param);
    }
    if (fault_hit(&g_faults, target, FAULT_DELAY, &param)) {
        delay_us(param);
    }
    if (fault_hit(&g_faults, target, FAULT_ERRNO, &param)) {
        return (int)param;
    }
    return EOK;
}

/* ---- devctl plumbing ---------------------------------------------------- */

bool worker_has_payload(const resmgr_context_t *ctp, const io_devctl_t *msg,
                        size_t need)
{
    return (size_t)ctp->info.msglen >=
           (size_t)ctp->offset + sizeof(msg->i) + need;
}

int worker_reply(resmgr_context_t *ctp, io_devctl_t *msg, size_t nbytes,
                 size_t ret_val)
{
    memset(&msg->o, 0, sizeof(msg->o));
    msg->o.nbytes  = (uint32_t)nbytes;
    msg->o.ret_val = (int32_t)ret_val;
    return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + nbytes);
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    uint64_t start  = ClockCycles();
    int      status = iofunc_devctl_default(ctp, msg, ocb);

    if (status != (int)_RESMGR_DEFAULT) {
        return status;
    }
    status = g_device->devctl(ctp, msg, ocb);
    if (status != (int)_RESMGR_NOREPLY) {
        g_lat_ns[g_lat_count++ % LAT_SAMPLES] =
            (uint32_t)((ClockCycles() - start) * 1000000000u / g_cps);
    }
    return status;
}

void worker_attach(const char *path, iofunc_attr_t *attr)
{
    resmgr_attr_t rattr;

    memset(&rattr, 0, sizeof(rattr));
    rattr.nparts_max   = 1;
    rattr.msg_max_size = 2048;
    iofunc_attr_init(attr, S_IFCHR | 0666, NULL, NULL);
    if (resmgr_attach(g_dpp, &rattr, path, _FTYPE_ANY, 0, &g_connect_funcs,
                      &g_io_funcs, attr) == -1) {
        worker_die(path);
    }
}

/* ---- control node ------------------------------------------------------ */

static int compare_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;

    return (x > y) - (x < y);
}

static size_t build_status(char *buf, size_t size)
{
    static uint32_t sorted[LAT_SAMPLES];
    size_t          n = g_lat_count < LAT_SAMPLES ? (size_t)g_lat_count : LAT_SAMPLES;
    size_t          len;

    len = (size_t)snprintf(buf, size, "device  %s type=%s pid=%d uid=%d hung_now=%zu\n",
                           g_name, g_device->type, (int)getpid(), (int)getuid(), g_nheld);
    len = g_device->status(buf, size, len);
    if (n > 0 && len < size) {
        memcpy(sorted, g_lat_ns, n * sizeof(sorted[0]));
        qsort(sorted, n, sizeof(sorted[0]), compare_u32);
        len += (size_t)snprintf(buf + len, size - len,
                                "service p50=%.1fus p99=%.1fus max=%.1fus (last %zu)\n",
                                sorted[n / 2] / 1000.0, sorted[n * 99 / 100] / 1000.0,
                                sorted[n - 1] / 1000.0, n);
    }
    return fault_describe(&g_faults, buf, size, len);
}

static int run_command(char *line)
{
    bool clear  = strncmp(line, "clear", 5) == 0;
    int  status = fault_command(&g_faults, line);

    if (status == 0 && clear) {
        /* Once no hang is active, waiting clients may go at once. */
        for (size_t i = 0; i < g_faults.ntargets; i++) {
            if (g_faults.f[i][FAULT_HANG].active) {
                return 0;
            }
        }
        while (g_nheld > 0) {
            release_held(g_nheld - 1, ETIMEDOUT);
        }
    }
    return status;
}

/* ---- least privilege ---------------------------------------------------- */

/*
 * Registering paths needs root; serving them does not. Lock away the abilities
 * a hijacked driver would want, switch to an unprivileged user, then check
 * that the door is really closed.
 */
static void drop_privileges(uid_t uid, gid_t gid)
{
    static iofunc_attr_t probe;
    const unsigned       deny = PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK;
    resmgr_attr_t        rattr;
    int                  rc;

    rc = procmgr_ability(0, deny | PROCMGR_AID_SPAWN, deny | PROCMGR_AID_FORK,
                         deny | PROCMGR_AID_PATHSPACE, deny | PROCMGR_AID_SETUID,
                         PROCMGR_AID_EOL);
    if (rc != EOK) {
        errno = rc;
        worker_die("procmgr_ability");
    }
    if (setgroups(0, NULL) == -1 || setgid(gid) == -1 || setuid(uid) == -1) {
        worker_die("drop privileges");
    }

    memset(&rattr, 0, sizeof(rattr));
    iofunc_attr_init(&probe, S_IFCHR | 0600, NULL, NULL);
    if (setuid(0) == 0 ||
        resmgr_attach(g_dpp, &rattr, EKO_CTL_DIR "/sandbox-probe", _FTYPE_ANY, 0,
                      &g_connect_funcs, &g_io_funcs, &probe) != -1) {
        errno = EPERM;
        worker_die("sandbox check failed");
    }
}

/* ---- start-up ---------------------------------------------------------- */

static int usage(void)
{
    (void)fprintf(stderr, "usage: eko-worker [-t i2c|can] [-n name] [-c config.ini] "
                          "[-U uid:gid]\n");
    return EXIT_FAILURE;
}

int main(int argc, char *argv[])
{
    const char         *config = NULL;
    const char         *name = NULL;
    unsigned            uid = 0, gid = 0;
    char                path[64];
    dispatch_context_t *ctp;
    struct sigevent     ev;
    int                 opt, coid, code;

    g_device = &i2c_device;
    while ((opt = getopt(argc, argv, "t:n:c:U:")) != -1) {
        if (opt == 't' && strcmp(optarg, "i2c") == 0) {
            g_device = &i2c_device;
        } else if (opt == 't' && strcmp(optarg, "can") == 0) {
            g_device = &can_device;
        } else if (opt == 'n' && strlen(optarg) < sizeof(g_name) &&
                   strchr(optarg, '/') == NULL) {
            name = optarg;
        } else if (opt == 'c') {
            config = optarg;
        } else if (opt == 'U' && sscanf(optarg, "%u:%u", &uid, &gid) == 2 && uid > 0) {
            continue;
        } else {
            return usage();
        }
    }
    if (name != NULL) {
        (void)snprintf(g_name, sizeof(g_name), "%s", name);
    } else {
        (void)snprintf(g_name, sizeof(g_name), "%s0", g_device->type);
    }

    g_cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    fault_init(&g_faults, g_device->targets, g_device->ntargets, g_device->faults);

    g_dpp = dispatch_create();
    if (g_dpp == NULL) {
        worker_die("dispatch_create");
    }
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &g_connect_funcs,
                     _RESMGR_IO_NFUNCS, &g_io_funcs);
    g_io_funcs.devctl  = io_devctl;
    g_io_funcs.unblock = io_unblock;

    g_device->start(g_name, config);

    code = pulse_attach(g_dpp, MSG_FLAG_ALLOC_PULSE, 0, hang_tick, NULL);
    if (code == -1) {
        worker_die("pulse_attach");
    }
    coid = message_connect(g_dpp, MSG_FLAG_SIDE_CHANNEL);
    if (coid == -1) {
        worker_die("message_connect");
    }
    SIGEV_PULSE_INIT(&ev, coid, PULSE_PRIO, code, 0);
    if (timer_create(CLOCK_MONOTONIC, &ev, &g_hang_timer) == -1) {
        worker_die("timer_create");
    }

    /* Last: once the control node exists, the device is ready. */
    (void)snprintf(path, sizeof(path), EKO_CTL_DIR "/%s", g_name);
    if (ctl_attach(g_dpp, path, build_status, run_command) == -1) {
        worker_die(path);
    }

    if (uid > 0) {
        drop_privileges((uid_t)uid, (gid_t)gid);
    }

    ctp = dispatch_context_alloc(g_dpp);
    if (ctp == NULL) {
        worker_die("dispatch_context_alloc");
    }
    for (;;) {
        dispatch_context_t *next = dispatch_block(ctp);

        if (next == NULL) {
            worker_die("dispatch_block");
        }
        ctp = next;
        (void)dispatch_handler(ctp);
    }
}
