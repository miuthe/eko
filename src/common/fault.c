#include "fault.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const struct {
    const char *name;
    uint32_t    max;
} kinds[FAULT_KINDS] = {
    [FAULT_DELAY]   = { "delay",   1000000u },
    [FAULT_ERRNO]   = { "errno",   0u },
    [FAULT_BITFLIP] = { "bitflip", 64u },
    [FAULT_HANG]    = { "hang",    60000u },
    [FAULT_STUCK]   = { "stuck",   0u },
    [FAULT_DROP]    = { "drop",    0u },
};

static const struct {
    const char *name;
    int         value;
} errnos[] = {
    { "EIO", EIO }, { "ETIMEDOUT", ETIMEDOUT }, { "ENXIO", ENXIO }, { "EBUSY", EBUSY },
};

#define N_ERRNOS (sizeof(errnos) / sizeof(errnos[0]))

void fault_init(faults_t *fs, const fault_target_t *targets, size_t ntargets,
                unsigned supported)
{
    memset(fs, 0, sizeof(*fs));
    for (size_t i = 0; i < ntargets && i < FAULT_TARGETS; i++) {
        fs->target[fs->ntargets++] = targets[i];
    }
    fs->supported = supported;
    fs->rng = 0x2A5F17C3u;
}

/* xorshift32 */
static uint32_t next_random(faults_t *fs)
{
    fs->rng ^= fs->rng << 13;
    fs->rng ^= fs->rng >> 17;
    fs->rng ^= fs->rng << 5;
    return fs->rng;
}

static bool has_param(int kind)
{
    return kind != FAULT_STUCK && kind != FAULT_DROP;
}

/* Returns a bit mask of targets, 0 if the name is unknown. */
static unsigned parse_targets(const faults_t *fs, const char *s)
{
    if (strcmp(s, "all") == 0) {
        return (1u << fs->ntargets) - 1u;
    }
    for (size_t i = 0; i < fs->ntargets; i++) {
        if (strcmp(s, fs->target[i].name) == 0 || strcmp(s, fs->target[i].alias) == 0) {
            return 1u << i;
        }
    }
    return 0;
}

static bool parse_u32(const char *s, uint32_t min, uint32_t max, uint32_t *out)
{
    char         *end;
    unsigned long v;

    if (*s < '0' || *s > '9') {
        return false;
    }
    errno = 0;
    v = strtoul(s, &end, 10);
    if (errno != 0 || *end != '\0' || v < min || v > max) {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

static bool parse_param(fault_kind_t kind, const char *s, uint32_t *out)
{
    if (kind != FAULT_ERRNO) {
        return parse_u32(s, 1, kinds[kind].max, out);
    }
    for (size_t i = 0; i < N_ERRNOS; i++) {
        if (strcmp(s, errnos[i].name) == 0) {
            *out = (uint32_t)errnos[i].value;
            return true;
        }
    }
    return false;
}

static int cmd_fault(faults_t *fs, char **save)
{
    const char *dev = strtok_r(NULL, " \t\r\n", save);
    const char *kind_name = strtok_r(NULL, " \t\r\n", save);
    const char *opt;
    fault_t     f = { .active = true, .rate = 100 };
    unsigned    mask;
    int         kind = 0;

    if (dev == NULL || kind_name == NULL) {
        return EINVAL;
    }
    mask = parse_targets(fs, dev);
    while (kind < FAULT_KINDS && strcmp(kind_name, kinds[kind].name) != 0) {
        kind++;
    }
    if (mask == 0 || kind == FAULT_KINDS || !(fs->supported & FAULT_BIT(kind))) {
        return EINVAL;
    }
    if (has_param(kind)) {
        const char *param = strtok_r(NULL, " \t\r\n", save);

        if (param == NULL || !parse_param((fault_kind_t)kind, param, &f.param)) {
            return EINVAL;
        }
    }
    while ((opt = strtok_r(NULL, " \t\r\n", save)) != NULL) {
        bool ok = false;

        if (strncmp(opt, "rate=", 5) == 0) {
            ok = parse_u32(opt + 5, 1, 100, &f.rate);
        } else if (strncmp(opt, "count=", 6) == 0) {
            ok = parse_u32(opt + 6, 1, UINT32_MAX, &f.left);
        }
        if (!ok) {
            return EINVAL;
        }
    }
    for (size_t i = 0; i < fs->ntargets; i++) {
        if (mask & (1u << i)) {
            fs->f[i][kind] = f;
        }
    }
    return 0;
}

static int cmd_clear(faults_t *fs, char **save)
{
    const char *dev  = strtok_r(NULL, " \t\r\n", save);
    unsigned    mask = parse_targets(fs, dev != NULL ? dev : "all");

    if (mask == 0 || strtok_r(NULL, " \t\r\n", save) != NULL) {
        return EINVAL;
    }
    for (size_t i = 0; i < fs->ntargets; i++) {
        if (mask & (1u << i)) {
            for (int k = 0; k < FAULT_KINDS; k++) {
                fs->f[i][k].active = false;
            }
        }
    }
    return 0;
}

int fault_command(faults_t *fs, char *line)
{
    char       *save = NULL;
    const char *verb = strtok_r(line, " \t\r\n", &save);

    if (verb != NULL && strcmp(verb, "fault") == 0) {
        return cmd_fault(fs, &save);
    }
    if (verb != NULL && strcmp(verb, "clear") == 0) {
        return cmd_clear(fs, &save);
    }
    return EINVAL;
}

bool fault_hit(faults_t *fs, size_t target, fault_kind_t kind, uint32_t *param)
{
    fault_t *f = &fs->f[target][kind];

    if (!f->active) {
        return false;
    }
    if (f->rate < 100 && next_random(fs) % 100u >= f->rate) {
        return false;
    }
    if (f->left != 0 && --f->left == 0) {
        f->active = false;
    }
    f->hits++;
    *param = f->param;
    return true;
}

void fault_flip_bits(faults_t *fs, uint8_t *data, size_t len, uint32_t nbits)
{
    if (len == 0) {
        return;
    }
    while (nbits-- > 0) {
        uint32_t bit = next_random(fs) % (uint32_t)(len * 8u);

        data[bit / 8u] ^= (uint8_t)(1u << (bit % 8u));
    }
}

size_t fault_describe(const faults_t *fs, char *buf, size_t size, size_t len)
{
    bool none = true;

    for (size_t i = 0; i < fs->ntargets; i++) {
        for (int k = 0; k < FAULT_KINDS; k++) {
            const fault_t *f = &fs->f[i][k];
            char           param[16] = "";

            if (!f->active || len >= size) {
                continue;
            }
            none = false;
            if (has_param(k)) {
                (void)snprintf(param, sizeof(param), " %u", (unsigned)f->param);
            }
            for (size_t e = 0; k == FAULT_ERRNO && e < N_ERRNOS; e++) {
                if ((uint32_t)errnos[e].value == f->param) {
                    (void)snprintf(param, sizeof(param), " %s", errnos[e].name);
                }
            }
            len += (size_t)snprintf(buf + len, size - len,
                                    "fault   %s %s%s rate=%u%% hits=%llu\n",
                                    fs->target[i].name, kinds[k].name, param,
                                    (unsigned)f->rate, (unsigned long long)f->hits);
        }
    }
    if (none && len < size) {
        len += (size_t)snprintf(buf + len, size - len, "fault   none\n");
    }
    return len < size ? len : size - 1;
}
