/*
 * Virtual CAN controller in internal loopback: a frame sent through
 * /dev/NAME/tx0 is received from /dev/NAME/rx0. Both answer the standard
 * <sys/can_dcmd.h> devctl() commands.
 */
#include "worker.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/can_dcmd.h>
#include <sys/neutrino.h>
#include <time.h>

#define QUEUE_LEN    64u
#define MAX_WAITERS  16u
#define BIT_RATE     500000u

static iofunc_attr_t    g_rx_attr, g_tx_attr;
static CAN_MSG          g_queue[QUEUE_LEN];
static size_t           g_head, g_count;
static rcvid_t          g_waiter[MAX_WAITERS];    /* oldest first */
static size_t           g_nwaiters;
static CAN_DEVCTL_STATS g_stats;
static uint64_t         g_dropped, g_errors;

static uint32_t now_ms(void)
{
    struct timespec ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

static void remove_waiter(size_t i)
{
    g_nwaiters--;
    memmove(&g_waiter[i], &g_waiter[i + 1], (g_nwaiters - i) * sizeof(g_waiter[0]));
}

static bool can_cancel(rcvid_t rcvid)
{
    for (size_t i = 0; i < g_nwaiters; i++) {
        if (g_waiter[i] == rcvid) {
            remove_waiter(i);
            return true;
        }
    }
    return false;
}

/* Hand the frame to the longest-waiting reader, or queue it. */
static void deliver(const CAN_MSG *frame)
{
    struct {
        struct _io_devctl_reply hdr;
        CAN_MSG                 frame;
    } reply;

    while (g_nwaiters > 0) {
        rcvid_t rcvid = g_waiter[0];

        remove_waiter(0);
        memset(&reply, 0, sizeof(reply));
        reply.hdr.nbytes = sizeof(reply.frame);
        reply.frame      = *frame;
        if (MsgReply(rcvid, EOK, &reply, sizeof(reply)) != -1) {
            g_stats.received_frames++;
            return;
        }
    }
    if (g_count == QUEUE_LEN) {
        g_stats.sw_receive_q_full++;
        return;
    }
    g_queue[(g_head + g_count++) % QUEUE_LEN] = *frame;
    g_stats.received_frames++;
}

/* QNX drivers also accept an 11-bit identifier in bits 18-28. */
static bool valid_mid(const CAN_MSG *m)
{
    if (m->ext.is_extended_mid) {
        return m->mid <= 0x1FFFFFFFu;
    }
    return m->mid <= 0x7FFu || (m->mid & ~0x1FFC0000u) == 0;
}

static int do_tx(resmgr_context_t *ctp, io_devctl_t *msg)
{
    CAN_MSG  frame;
    uint32_t param;
    int      status;

    if (!worker_has_payload(ctp, msg, sizeof(frame))) {
        return EINVAL;
    }
    memcpy(&frame, _IO_INPUT_PAYLOAD(msg), sizeof(frame));
    if (frame.len > CAN_MSG_DATA_MAX_CAN || !valid_mid(&frame)) {
        return EINVAL;
    }
    status = worker_common_faults(ctp, 0);
    if (status != EOK) {
        g_errors++;
        return status;
    }
    g_stats.transmitted_frames++;
    if (fault_hit(&g_faults, 0, FAULT_DROP, &param)) {
        g_dropped++;
        return EOK;
    }
    if (fault_hit(&g_faults, 0, FAULT_BITFLIP, &param)) {
        fault_flip_bits(&g_faults, frame.dat, frame.len, param);
    }
    frame.ext.timestamp = now_ms();
    deliver(&frame);
    return EOK;
}

static int do_rx(resmgr_context_t *ctp, io_devctl_t *msg, bool block)
{
    if (g_count > 0) {
        memcpy(_IO_OUTPUT_PAYLOAD(msg), &g_queue[g_head], sizeof(CAN_MSG));
        g_head = (g_head + 1u) % QUEUE_LEN;
        g_count--;
        return worker_reply(ctp, msg, sizeof(CAN_MSG), 0);
    }
    if (!block) {
        return EAGAIN;
    }
    if (g_nwaiters == MAX_WAITERS) {
        return EBUSY;
    }
    g_waiter[g_nwaiters++] = ctp->rcvid;
    return _RESMGR_NOREPLY;
}

static int can_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    CAN_DEVCTL_INFO         info;
    struct can_devctl_error error;   /* the typedef is shadowed by a macro */
    bool                    rx = ocb->attr == &g_rx_attr;

    switch ((unsigned)msg->i.dcmd) {
    case (unsigned)CAN_DEVCTL_TX_FRAME_RAW:
    case (unsigned)CAN_DEVCTL_WRITE_CANMSG_EXT:
        return rx ? EINVAL : do_tx(ctp, msg);

    case (unsigned)CAN_DEVCTL_RX_FRAME_RAW_BLOCK:
        return rx ? do_rx(ctp, msg, true) : EINVAL;

    case (unsigned)CAN_DEVCTL_RX_FRAME_RAW_NOBLOCK:
        return rx ? do_rx(ctp, msg, false) : EINVAL;

    case (unsigned)CAN_DEVCTL_READ_CANMSG_EXT:
        return rx ? do_rx(ctp, msg, !(ocb->ioflag & O_NONBLOCK)) : EINVAL;

    case (unsigned)CAN_DEVCTL_GET_STATS:
        memcpy(_IO_OUTPUT_PAYLOAD(msg), &g_stats, sizeof(g_stats));
        return worker_reply(ctp, msg, sizeof(g_stats), 0);

    case (unsigned)CAN_DEVCTL_ERROR:
        memset(&error, 0, sizeof(error));
        memcpy(_IO_OUTPUT_PAYLOAD(msg), &error, sizeof(error));
        return worker_reply(ctp, msg, sizeof(error), 0);

    case (unsigned)CAN_DEVCTL_GET_INFO:
        memset(&info, 0, sizeof(info));
        (void)snprintf(info.description, sizeof(info.description),
                       "eKo virtual CAN controller");
        info.msgq_size         = QUEUE_LEN;
        info.waitq_size        = MAX_WAITERS;
        info.mode              = CANDEV_MODE_RAW_FRAME;
        info.bit_rate          = BIT_RATE;
        info.num_tx_mboxes     = 1;
        info.num_rx_mboxes     = 1;
        info.loopback_internal = 1;
        memcpy(_IO_OUTPUT_PAYLOAD(msg), &info, sizeof(info));
        return worker_reply(ctp, msg, sizeof(info), 0);

    default:
        return ENOSYS;
    }
}

static void can_start(const char *name, const char *config)
{
    char path[32];

    if (config != NULL) {
        (void)fprintf(stderr, "eko-worker: a CAN device takes no configuration file\n");
        exit(EXIT_FAILURE);
    }
    (void)snprintf(path, sizeof(path), "/dev/%s/rx0", name);
    worker_attach(path, &g_rx_attr);
    (void)snprintf(path, sizeof(path), "/dev/%s/tx0", name);
    worker_attach(path, &g_tx_attr);
}

static size_t can_status(char *buf, size_t size, size_t len)
{
    return len + (size_t)snprintf(buf + len, size - len,
                                  "traffic tx=%u rx=%u errors=%llu dropped=%llu "
                                  "queued=%zu overflow=%u\n",
                                  (unsigned)g_stats.transmitted_frames,
                                  (unsigned)g_stats.received_frames,
                                  (unsigned long long)g_errors,
                                  (unsigned long long)g_dropped, g_count,
                                  (unsigned)g_stats.sw_receive_q_full);
}

const device_t can_device = {
    .type     = "can",
    .start    = can_start,
    .devctl   = can_devctl,
    .cancel   = can_cancel,
    .status   = can_status,
    .targets  = { { "can", "bus" } },
    .ntargets = 1,
    .faults   = FAULT_BIT(FAULT_DELAY) | FAULT_BIT(FAULT_ERRNO) | FAULT_BIT(FAULT_BITFLIP) |
                FAULT_BIT(FAULT_HANG) | FAULT_BIT(FAULT_DROP),
};
