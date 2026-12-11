/* Minimal I2C client: checks both simulated sensors through /dev/i2c0. */
#include "proto.h"

#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <hw/i2c.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Returns EOK or an errno value, as devctl() does. */
static int read_regs(int fd, uint32_t addr, uint8_t reg, uint8_t *out, size_t len)
{
    struct {
        i2c_sendrecv_t hdr;
        uint8_t        data[IMU_BURST_LEN];
    } m;
    int received = 0;
    int rc;

    if (len > sizeof(m.data)) {
        return EINVAL;
    }
    memset(&m, 0, sizeof(m));
    m.hdr.slave.addr = addr;
    m.hdr.slave.fmt  = I2C_ADDRFMT_7BIT;
    m.hdr.send_len   = 1;
    m.hdr.recv_len   = (uint32_t)len;
    m.hdr.stop       = 1;
    m.data[0]        = reg;

    rc = devctl(fd, DCMD_I2C_SENDRECV, &m, sizeof(m), &received);
    if (rc == EOK && received != (int)len) {
        return EBADMSG;
    }
    if (rc == EOK) {
        memcpy(out, m.data, len);
    }
    return rc;
}

static int be16(const uint8_t *p)
{
    return (int16_t)(uint16_t)(((unsigned)p[0] << 8) | p[1]);
}

int main(int argc, char *argv[])
{
    const char *path = (argc > 1) ? argv[1] : EKO_I2C_PATH;
    uint8_t     id = 0, imu[IMU_BURST_LEN] = { 0 }, tmp[2] = { 0 };
    int         fd, rc, failures = 0;

    fd = open(path, O_RDWR);
    if (fd == -1) {
        perror(path);
        return 1;
    }

    rc = read_regs(fd, IMU_ADDR, IMU_REG_WHO_AM_I, &id, 1);
    if (rc == EOK && id == IMU_WHO_AM_I_VALUE) {
        printf("PASS  IMU identity 0x%02x\n", id);
    } else {
        printf("FAIL  IMU identity 0x%02x (%s)\n", id, strerror(rc));
        failures++;
    }

    rc = read_regs(fd, IMU_ADDR, IMU_REG_ACCEL_XOUT, imu, sizeof(imu));
    if (rc == EOK && be16(imu + 4) == (int)IMU_LSB_PER_G) {
        printf("PASS  IMU accel x=%+.3f y=%+.3f z=%+.3f g\n",
               be16(imu) / IMU_LSB_PER_G, be16(imu + 2) / IMU_LSB_PER_G,
               be16(imu + 4) / IMU_LSB_PER_G);
    } else {
        printf("FAIL  IMU accel (%s)\n", strerror(rc));
        failures++;
    }

    rc = read_regs(fd, TEMP_ADDR, TEMP_REG_VALUE, tmp, sizeof(tmp));
    if (rc == EOK && be16(tmp) / 256.0 > 19.0 && be16(tmp) / 256.0 < 31.0) {
        printf("PASS  temperature %.2f C\n", be16(tmp) / 256.0);
    } else {
        printf("FAIL  temperature (%s)\n", strerror(rc));
        failures++;
    }

    rc = read_regs(fd, 0x10, 0, tmp, sizeof(tmp));
    if (rc == EIO) {
        printf("PASS  absent slave 0x10 reports EIO\n");
    } else {
        printf("FAIL  absent slave 0x10 (%s)\n", strerror(rc));
        failures++;
    }

    (void)close(fd);
    return failures != 0;
}
