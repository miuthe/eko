/*
 * Virtual I2C master: answers the standard <hw/i2c.h> devctl() commands, so
 * clients written for a real I2C driver need no change.
 */
#include "worker.h"
#include "config.h"
#include "proto.h"
#include "sensor.h"

#include <errno.h>
#include <hw/i2c.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static bus_t         g_bus;
static iofunc_attr_t g_attr;
static uint64_t      g_transactions, g_errors, g_nacks;

static double now_seconds(void)
{
    struct timespec ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* The instant at which a sensor is sampled: a stuck sensor stops the clock. */
static double sample_time(size_t index)
{
    static bool   stuck[BUS_SLAVES];
    static double since[BUS_SLAVES];
    double        now = now_seconds();
    uint32_t      param;

    if (!fault_hit(&g_faults, index, FAULT_STUCK, &param)) {
        stuck[index] = false;
        return now;
    }
    if (!stuck[index]) {
        stuck[index] = true;
        since[index] = now;
    }
    return since[index];
}

/*
 * One bus transaction: write send_len bytes, then read recv_len bytes into the
 * same buffer, which follows a header of hdr_len bytes in the payload.
 */
static int transact(resmgr_context_t *ctp, io_devctl_t *msg, const i2c_addr_t *to,
                    size_t hdr_len, uint32_t send_len, uint32_t recv_len)
{
    uint8_t *data = (uint8_t *)_IO_INPUT_PAYLOAD(msg) + hdr_len;
    slave_t *s    = NULL;
    size_t   index;
    uint32_t param;
    int      status;

    if (send_len > EKO_I2C_MAX_DATA || recv_len > EKO_I2C_MAX_DATA ||
        !worker_has_payload(ctp, msg, hdr_len + send_len)) {
        return EINVAL;
    }
    g_transactions++;
    if (to->fmt == I2C_ADDRFMT_7BIT) {
        s = bus_find(&g_bus, to->addr);
    }
    if (s == NULL) {
        g_nacks++;
        return EIO;            /* nobody acknowledged the address */
    }
    index = (size_t)(s - g_bus.slave);

    status = worker_common_faults(ctp, index);
    if (status != EOK) {
        g_errors++;
        return status;
    }
    slave_write(s, data, send_len);
    if (recv_len == 0) {
        return EOK;
    }
    slave_read(s, sample_time(index), data, recv_len);
    if (fault_hit(&g_faults, index, FAULT_BITFLIP, &param)) {
        fault_flip_bits(&g_faults, data, recv_len, param);
    }
    /* isendrecv expects the received byte count in dev_info. */
    return worker_reply(ctp, msg, hdr_len + recv_len, recv_len);
}

static int i2c_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    const void       *payload = _IO_INPUT_PAYLOAD(msg);
    i2c_send_t        send;
    i2c_recv_t        recv;
    i2c_sendrecv_t    both;
    i2c_driver_info_t info;

    (void)ocb;
    switch ((unsigned)msg->i.dcmd) {
    case (unsigned)DCMD_I2C_SEND:
        if (!worker_has_payload(ctp, msg, sizeof(send))) {
            return EINVAL;
        }
        memcpy(&send, payload, sizeof(send));
        return transact(ctp, msg, &send.slave, sizeof(send), send.len, 0);

    case (unsigned)DCMD_I2C_RECV:
        if (!worker_has_payload(ctp, msg, sizeof(recv))) {
            return EINVAL;
        }
        memcpy(&recv, payload, sizeof(recv));
        return transact(ctp, msg, &recv.slave, sizeof(recv), 0, recv.len);

    case (unsigned)DCMD_I2C_SENDRECV:
        if (!worker_has_payload(ctp, msg, sizeof(both))) {
            return EINVAL;
        }
        memcpy(&both, payload, sizeof(both));
        return transact(ctp, msg, &both.slave, sizeof(both), both.send_len,
                        both.recv_len);

    case (unsigned)DCMD_I2C_DRIVER_INFO:
        memset(&info, 0, sizeof(info));
        info.speed_mode = I2C_SPEED_STANDARD | I2C_SPEED_FAST;
        info.addr_mode  = I2C_ADDRFMT_7BIT;
        memcpy(_IO_OUTPUT_PAYLOAD(msg), &info, sizeof(info));
        return worker_reply(ctp, msg, sizeof(info), 0);

    case (unsigned)DCMD_I2C_SET_BUS_SPEED:
    case (unsigned)DCMD_I2C_BUS_RESET:
        return EOK;            /* accepted: a virtual bus has no clock line */

    default:
        return ENOSYS;
    }
}

static void i2c_start(const char *name, const char *config)
{
    char path[32];

    bus_init(&g_bus);
    if (config != NULL && config_load(config, &g_bus) != 0) {
        exit(EXIT_FAILURE);
    }
    (void)snprintf(path, sizeof(path), "/dev/%s", name);
    worker_attach(path, &g_attr);
}

static size_t i2c_status(char *buf, size_t size, size_t len)
{
    return len + (size_t)snprintf(buf + len, size - len,
                                  "traffic transactions=%llu errors=%llu nacks=%llu\n",
                                  (unsigned long long)g_transactions,
                                  (unsigned long long)g_errors,
                                  (unsigned long long)g_nacks);
}

const device_t i2c_device = {
    .type     = "i2c",
    .start    = i2c_start,
    .devctl   = i2c_devctl,
    .status   = i2c_status,
    .targets  = { [SLAVE_IMU] = { "imu", "0x68" }, [SLAVE_TEMP] = { "temp", "0x48" } },
    .ntargets = BUS_SLAVES,
    .faults   = FAULT_BIT(FAULT_DELAY) | FAULT_BIT(FAULT_ERRNO) | FAULT_BIT(FAULT_BITFLIP) |
                FAULT_BIT(FAULT_HANG) | FAULT_BIT(FAULT_STUCK),
};
