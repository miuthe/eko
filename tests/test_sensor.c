/* Host-side checks of the portable code. */
#include "config.h"
#include "fault.h"
#include "proto.h"
#include "sensor.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static int failures;

static void check(int ok, const char *what)
{
    printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    failures += !ok;
}

static int be16(const uint8_t *p)
{
    return (int16_t)(uint16_t)(((unsigned)p[0] << 8) | p[1]);
}

int main(void)
{
    static bus_t    bus;
    static faults_t fs;
    char     cmd[80];
    uint32_t param = 0;
    slave_t *imu, *tmp;
    uint8_t  b[256];
    uint8_t  reg;
    uint8_t  wr[3] = { IMU_REG_WHO_AM_I, 0xAA, 0x55 };
    uint8_t  thigh[4] = { TEMP_REG_THIGH, 0x12, 0x34, 0x56 };

    bus_init(&bus);
    imu = bus_find(&bus, IMU_ADDR);
    tmp = bus_find(&bus, TEMP_ADDR);
    check(imu != NULL && tmp != NULL, "both slaves found");
    check(bus_find(&bus, 0x10) == NULL, "absent slave not found");
    if (imu == NULL || tmp == NULL) {
        return 1;
    }

    slave_write(imu, wr, sizeof(wr));
    check(imu->regs[0x76] == 0x55, "register pointer auto-increments");
    reg = IMU_REG_WHO_AM_I;
    slave_write(imu, &reg, 1);
    slave_read(imu, 0.0, b, 1);
    check(b[0] == IMU_WHO_AM_I_VALUE, "WHO_AM_I is read-only");

    reg = IMU_REG_ACCEL_XOUT;
    slave_write(imu, &reg, 1);
    slave_read(imu, 0.5, b, IMU_BURST_LEN);
    check(be16(b) == 4096, "accel x peaks at 0.25 g");
    check(be16(b + 4) == 16384, "accel z is 1 g");

    reg = 0xF0;
    slave_write(imu, &reg, 1);
    slave_read(imu, 0.0, b, sizeof(b));
    check(imu->ptr == 0xF0, "256-byte read wraps around");

    reg = TEMP_REG_VALUE;
    slave_write(tmp, &reg, 1);
    slave_read(tmp, 0.0, b, 2);
    check(b[0] == 25 && b[1] == 0, "temperature is 25 C at t=0");
    slave_write(tmp, thigh, sizeof(thigh));
    slave_read(tmp, 0.0, b, 2);
    check(b[0] == 0x12 && b[1] == 0x34, "THIGH is writable");

    {
        const fault_target_t targets[] = { { "imu", "0x68" }, { "temp", "0x48" } };

        fault_init(&fs, targets, 2, ~FAULT_BIT(FAULT_DROP));
    }
    strcpy(cmd, "fault imu drop");
    check(fault_command(&fs, cmd) == EINVAL, "unsupported kind rejected");
    strcpy(cmd, "fault 0x48 stuck count=1");
    check(fault_command(&fs, cmd) == 0 && fault_hit(&fs, 1, FAULT_STUCK, &param),
          "kind without parameter");
    strcpy(cmd, "fault imu errno ETIMEDOUT count=2\n");
    check(fault_command(&fs, cmd) == 0, "fault command accepted");
    check(!fault_hit(&fs, 1, FAULT_ERRNO, &param), "other slave unaffected");
    check(fault_hit(&fs, 0, FAULT_ERRNO, &param) && param == ETIMEDOUT, "fault hits");
    (void)fault_hit(&fs, 0, FAULT_ERRNO, &param);
    check(!fault_hit(&fs, 0, FAULT_ERRNO, &param), "count=2 expires");
    strcpy(cmd, "fault all hang -5");
    check(fault_command(&fs, cmd) == EINVAL, "bad parameter rejected");
    strcpy(cmd, "fault temp delay 500 rate=25");
    check(fault_command(&fs, cmd) == 0, "rate accepted");
    {
        int hits = 0;

        for (int i = 0; i < 10000; i++) {
            hits += fault_hit(&fs, 1, FAULT_DELAY, &param);
        }
        check(hits > 2300 && hits < 2700, "rate=25 hits about 25%");
    }
    strcpy(cmd, "clear");
    check(fault_command(&fs, cmd) == 0 && !fs.f[1][FAULT_DELAY].active, "clear");

    check(config_load("configs/i2c_demo.ini", &bus) == 0, "demo config loads");
    check(source_load_csv(&tmp->src, "configs/temp_replay.csv") == 0, "CSV loads");
    tmp->src.kind = SOURCE_CSV;
    check(source_value(&tmp->src, 6.5) == 28.0 && source_value(&tmp->src, 18.5) == 28.0,
          "CSV replay loops");

    return failures != 0;
}
