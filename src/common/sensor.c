#include "sensor.h"
#include "proto.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define TWO_PI 6.283185307179586

static void put_be16(uint8_t *p, int v)
{
    uint16_t u = (uint16_t)v;

    p[0] = (uint8_t)(u >> 8);
    p[1] = (uint8_t)(u & 0xFFu);
}

static double clamp(double v, double lo, double hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

double source_value(const source_t *src, double t)
{
    if (src->kind == SOURCE_SINE) {
        return src->mean + src->amplitude * sin(TWO_PI * src->freq_hz * t);
    }
    if (src->kind == SOURCE_CSV && src->count > 0) {
        double end  = src->time[src->count - 1];
        double when = end > 0.0 ? fmod(t, end) : 0.0;
        size_t i    = 0;

        while (i + 1 < src->count && src->time[i + 1] <= when) {
            i++;
        }
        return src->value[i];
    }
    return src->mean;
}

int source_load_csv(source_t *src, const char *file)
{
    char  line[128];
    FILE *fp = fopen(file, "r");

    if (fp == NULL) {
        perror(file);
        return -1;
    }
    src->count = 0;
    while (src->count < CSV_MAX_SAMPLES && fgets(line, sizeof(line), fp) != NULL) {
        double t, v;

        if (line[0] == '#' || line[0] == '\n') {
            continue;
        }
        if (sscanf(line, "%lf,%lf", &t, &v) != 2 || !isfinite(t) || !isfinite(v) ||
            t < 0.0 || (src->count > 0 && t <= src->time[src->count - 1])) {
            src->count = 0;
            break;
        }
        src->time[src->count]  = t;
        src->value[src->count] = v;
        src->count++;
    }
    (void)fclose(fp);
    return src->count > 0 ? 0 : -1;
}

static void imu_sample(slave_t *s, double t)
{
    uint8_t *r = &s->regs[IMU_REG_ACCEL_XOUT];
    double   a = TWO_PI * 0.5 * t;    /* 0.5 Hz body motion */
    double   x = clamp(source_value(&s->src, t), -1.99, 1.99);

    put_be16(r + 0,  (int)lround(x * IMU_LSB_PER_G));
    put_be16(r + 2,  (int)lround(0.10 * cos(a) * IMU_LSB_PER_G));
    put_be16(r + 4,  (int)lround(IMU_LSB_PER_G));                   /* gravity */
    put_be16(r + 6,  (int)lround((30.0 - 36.53) * 340.0));          /* 30 C */
    put_be16(r + 8,  (int)lround(20.0 * cos(a) * IMU_LSB_PER_DPS));
    put_be16(r + 10, (int)lround(10.0 * sin(a) * IMU_LSB_PER_DPS));
    put_be16(r + 12, 0);
}

static void temp_sample(slave_t *s, double t)
{
    double celsius = clamp(source_value(&s->src, t), -55.0, 125.0);
    int    raw     = (int)lround(celsius / TEMP_C_PER_LSB);

    put_be16(&s->regs[TEMP_REG_VALUE * 2u], raw * 16);
}

void bus_init(bus_t *bus)
{
    slave_t *imu = &bus->slave[0];
    slave_t *tmp = &bus->slave[1];

    memset(bus, 0, sizeof(*bus));

    imu->kind = SLAVE_IMU;
    imu->addr = IMU_ADDR;
    imu->regs[IMU_REG_WHO_AM_I] = IMU_WHO_AM_I_VALUE;
    imu->src.kind = SOURCE_SINE;
    imu->src.amplitude = 0.25;
    imu->src.freq_hz = 0.5;

    tmp->kind = SLAVE_TEMP;
    tmp->addr = TEMP_ADDR;
    tmp->src.kind = SOURCE_SINE;
    tmp->src.mean = 25.0;
    tmp->src.amplitude = 5.0;
    tmp->src.freq_hz = 1.0 / 60.0;
    put_be16(&tmp->regs[TEMP_REG_CONFIG * 2u], 0x60A0);
    put_be16(&tmp->regs[TEMP_REG_TLOW * 2u], 0x4B00);    /* 75 C */
    put_be16(&tmp->regs[TEMP_REG_THIGH * 2u], 0x5000);   /* 80 C */
}

slave_t *bus_find(bus_t *bus, uint32_t addr)
{
    for (size_t i = 0; i < BUS_SLAVES; i++) {
        if (bus->slave[i].addr == addr) {
            return &bus->slave[i];
        }
    }
    return NULL;
}

void slave_write(slave_t *s, const uint8_t *data, size_t len)
{
    if (len == 0) {
        return;
    }

    if (s->kind == SLAVE_TEMP) {
        /* Four 16-bit registers; the value register is read-only. */
        s->ptr = data[0] & 0x03u;
        if (s->ptr != TEMP_REG_VALUE) {
            for (size_t i = 1; i < len && i <= 2; i++) {
                s->regs[s->ptr * 2u + i - 1u] = data[i];
            }
        }
        return;
    }

    s->ptr = data[0];
    for (size_t i = 1; i < len; i++) {
        if (s->ptr != IMU_REG_WHO_AM_I) {
            s->regs[s->ptr] = data[i];
        }
        s->ptr++;
    }
}

void slave_read(slave_t *s, double t, uint8_t *out, size_t len)
{
    if (s->kind == SLAVE_TEMP) {
        temp_sample(s, t);
        for (size_t i = 0; i < len; i++) {
            out[i] = s->regs[s->ptr * 2u + (i & 1u)];
        }
        return;
    }

    imu_sample(s, t);
    for (size_t i = 0; i < len; i++) {
        out[i] = s->regs[s->ptr++];
    }
}
