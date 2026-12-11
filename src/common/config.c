#include "config.h"
#include "ini.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int set_number(double *dst, const char *value)
{
    char  *end;
    double v = strtod(value, &end);

    if (end == value || *end != '\0' || !isfinite(v)) {
        return -1;
    }
    *dst = v;
    return 0;
}

static int set_source(source_t *src, const char *key, const char *value)
{
    if (strcmp(key, "source") == 0) {
        if (strcmp(value, "constant") == 0) {
            src->kind = SOURCE_CONSTANT;
        } else if (strcmp(value, "sine") == 0) {
            src->kind = SOURCE_SINE;
        } else if (strcmp(value, "csv") == 0) {
            src->kind = SOURCE_CSV;
        } else {
            return -1;
        }
        return 0;
    }
    if (strcmp(key, "value") == 0) {
        return set_number(&src->mean, value);
    }
    if (strcmp(key, "amplitude") == 0) {
        return set_number(&src->amplitude, value);
    }
    if (strcmp(key, "freq_hz") == 0) {
        return set_number(&src->freq_hz, value);
    }
    if (strcmp(key, "file") == 0) {
        return source_load_csv(src, value);
    }
    return -1;
}

static int set_value(void *ctx, const char *section, const char *key,
                     const char *value)
{
    bus_t *bus = ctx;

    if (strcmp(section, "imu") == 0) {
        return set_source(&bus->slave[SLAVE_IMU].src, key, value);
    }
    if (strcmp(section, "temp") == 0) {
        return set_source(&bus->slave[SLAVE_TEMP].src, key, value);
    }
    return -1;
}

int config_load(const char *file, bus_t *bus)
{
    if (ini_parse(file, set_value, bus) != 0) {
        return -1;
    }
    for (size_t i = 0; i < BUS_SLAVES; i++) {
        if (bus->slave[i].src.kind == SOURCE_CSV && bus->slave[i].src.count == 0) {
            (void)fprintf(stderr, "%s: source = csv needs file = PATH\n", file);
            return -1;
        }
    }
    return 0;
}
