/* Register-level model of the simulated I2C slaves. Portable C11. */
#ifndef EKO_SENSOR_H
#define EKO_SENSOR_H

#include <stddef.h>
#include <stdint.h>

typedef enum { SLAVE_IMU, SLAVE_TEMP } slave_kind_t;

#define CSV_MAX_SAMPLES 1024

typedef enum { SOURCE_CONSTANT, SOURCE_SINE, SOURCE_CSV } source_kind_t;

/* Drives a sensor's main signal: IMU X acceleration (g) or temperature (C). */
typedef struct {
    source_kind_t kind;
    double        mean;        /* also the value of a constant source */
    double        amplitude;
    double        freq_hz;
    size_t        count;       /* CSV replay: samples held until the next one */
    double        time[CSV_MAX_SAMPLES];
    double        value[CSV_MAX_SAMPLES];
} source_t;

double source_value(const source_t *src, double t);

/* Loads "seconds,value" rows with increasing times; replay loops. 0 or -1. */
int    source_load_csv(source_t *src, const char *file);

typedef struct {
    slave_kind_t kind;
    uint8_t      addr;
    uint8_t      ptr;         /* register pointer, kept between transactions */
    uint8_t      regs[256];
    source_t     src;
} slave_t;

#define BUS_SLAVES 2

typedef struct {
    slave_t slave[BUS_SLAVES];
} bus_t;

void     bus_init(bus_t *bus);

/* Returns NULL when no slave answers at addr (a NACK on a real bus). */
slave_t *bus_find(bus_t *bus, uint32_t addr);

/* Master write: the first byte sets the register pointer, the rest is data. */
void     slave_write(slave_t *s, const uint8_t *data, size_t len);

/* Master read of len bytes, with sensor values sampled at time t (seconds). */
void     slave_read(slave_t *s, double t, uint8_t *out, size_t len);

#endif
