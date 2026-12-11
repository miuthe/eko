/* Sensor configuration file. Portable C11. */
#ifndef EKO_CONFIG_H
#define EKO_CONFIG_H

#include "sensor.h"

/* Returns 0, or -1 after printing the reason to stderr. */
int config_load(const char *file, bus_t *bus);

#endif
