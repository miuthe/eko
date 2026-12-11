/* Services shared by all virtual devices. One process hosts one device. */
#ifndef EKO_WORKER_H
#define EKO_WORKER_H

#include <sys/iofunc.h>    /* before dispatch.h: defines RESMGR_OCB_T */
#include <sys/dispatch.h>
#include <sys/resmgr.h>

#include "fault.h"

#include <devctl.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    const char *type;

    /* Register the device's paths, using worker_attach(). */
    void   (*start)(const char *name, const char *config);

    /* Handle one devctl(); returns as a resource manager handler does. */
    int    (*devctl)(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb);

    /* Forget a client blocked by the device itself, if it is one. Optional. */
    bool   (*cancel)(rcvid_t rcvid);

    /* Append device statistics; returns the new length. */
    size_t (*status)(char *buf, size_t size, size_t len);

    fault_target_t targets[FAULT_TARGETS];
    size_t         ntargets;
    unsigned       faults;             /* supported FAULT_BIT() mask */
} device_t;

extern const device_t i2c_device;
extern const device_t can_device;

extern faults_t g_faults;

void   worker_die(const char *what) __attribute__((noreturn));
void   worker_attach(const char *path, iofunc_attr_t *attr);

/* True when the client's message really contains need bytes of payload. */
bool   worker_has_payload(const resmgr_context_t *ctp, const io_devctl_t *msg,
                          size_t need);

/* Reply with nbytes of output payload; ret_val becomes devctl()'s dev_info. */
int    worker_reply(resmgr_context_t *ctp, io_devctl_t *msg, size_t nbytes,
                    size_t ret_val);

/*
 * Apply the faults common to every device: hang, delay, errno.
 * Returns EOK if the transaction may proceed, else the value to return.
 */
int    worker_common_faults(resmgr_context_t *ctp, size_t target);

#endif
