/* Fault-injection state and its text commands. Portable C11. */
#ifndef EKO_FAULT_H
#define EKO_FAULT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    FAULT_DELAY,      /* param: extra latency, microseconds */
    FAULT_ERRNO,      /* param: errno value returned to the client */
    FAULT_BITFLIP,    /* param: number of random bits flipped in read data */
    FAULT_HANG,       /* param: how long the reply is withheld, milliseconds */
    FAULT_STUCK,      /* no param: the sensor keeps repeating one sample */
    FAULT_DROP,       /* no param: the frame is accepted, then lost */
    FAULT_KINDS
} fault_kind_t;

typedef struct {
    bool     active;
    uint32_t param;
    uint32_t rate;    /* percentage of transactions affected, 1-100 */
    uint32_t left;    /* remaining hits, 0 = unlimited */
    uint64_t hits;
} fault_t;

#define FAULT_TARGETS 2
#define FAULT_BIT(kind) (1u << (kind))

/* What can fail: the slaves of a bus, or the bus itself. */
typedef struct {
    const char *name;
    const char *alias;
} fault_target_t;

typedef struct {
    fault_target_t target[FAULT_TARGETS];
    size_t         ntargets;
    unsigned       supported;          /* FAULT_BIT() mask */
    fault_t        f[FAULT_TARGETS][FAULT_KINDS];
    uint32_t       rng;                /* fixed seed, so every run is reproducible */
} faults_t;

void fault_init(faults_t *fs, const fault_target_t *targets, size_t ntargets,
                unsigned supported);

/*
 * Run one command (the buffer is modified):
 *   fault TARGET KIND [PARAM] [rate=PCT] [count=N]
 *   clear [TARGET]
 * Returns 0, or EINVAL if malformed or not supported by this device.
 */
int  fault_command(faults_t *fs, char *line);

/* True if this transaction must suffer the fault; sets *param and counts it. */
bool fault_hit(faults_t *fs, size_t target, fault_kind_t kind, uint32_t *param);

void fault_flip_bits(faults_t *fs, uint8_t *data, size_t len, uint32_t nbits);

/* Appends a description of the active faults; returns the new length. */
size_t fault_describe(const faults_t *fs, char *buf, size_t size, size_t len);

#endif
