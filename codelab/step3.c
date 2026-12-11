/* Codelab step 3: a sensor that breaks on command. */
#include <sys/iofunc.h>     /* must come before dispatch.h */
#include <sys/dispatch.h>
#include <sys/resmgr.h>

#include <devctl.h>
#include <errno.h>
#include <hw/i2c.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define PATH "/dev/i2c7"

static resmgr_connect_funcs_t connect_funcs;
static resmgr_io_funcs_t      io_funcs;
static iofunc_attr_t          attr;

#define SENSOR_ADDR 0x48
#define MAX_DATA    256

/* 25.5 C in TMP102 format: 1/256 of a degree, most significant byte first. */
static const uint8_t temperature[2] = { 0x19, 0x80 };

static int broken;

/* "echo break" or "echo fix" into the device. */
static int io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
    char   word[16] = "";
    size_t n;
    int    status = iofunc_write_verify(ctp, msg, ocb, NULL);

    if (status != EOK) {
        return status;
    }
    n = _IO_WRITE_GET_NBYTES(msg);
    if (n >= sizeof(word) ||
        resmgr_msgget(ctp, word, n, sizeof(msg->i)) != (ssize_t)n) {
        return EINVAL;
    }
    if (strncmp(word, "break", 5) == 0) {
        broken = 1;
    } else if (strncmp(word, "fix", 3) == 0) {
        broken = 0;
    } else {
        return EINVAL;
    }
    _IO_SET_WRITE_NBYTES(ctp, (long)n);
    return _RESMGR_NPARTS(0);
}

/* One I2C transaction: write send_len bytes, then read recv_len bytes. */
static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    i2c_sendrecv_t req;
    uint8_t       *data;
    int            status = iofunc_devctl_default(ctp, msg, ocb);

    if (status != (int)_RESMGR_DEFAULT) {
        return status;
    }
    if ((unsigned)msg->i.dcmd != (unsigned)DCMD_I2C_SENDRECV) {
        return ENOSYS;
    }

    /* Never trust the client: is the whole request really there? */
    if ((size_t)ctp->info.msglen < ctp->offset + sizeof(msg->i) + sizeof(req)) {
        return EINVAL;
    }
    memcpy(&req, _IO_INPUT_PAYLOAD(msg), sizeof(req));
    if (req.recv_len > MAX_DATA) {
        return EINVAL;
    }
    if (req.slave.addr != SENSOR_ADDR) {
        return EIO;                 /* nobody at this address */
    }
    if (broken) {
        return EIO;                 /* the wire is cut */
    }

    /* The answer goes right after the request header. */
    data = (uint8_t *)_IO_OUTPUT_PAYLOAD(msg) + sizeof(req);
    for (uint32_t i = 0; i < req.recv_len; i++) {
        data[i] = i < sizeof(temperature) ? temperature[i] : 0xFF;
    }
    memset(&msg->o, 0, sizeof(msg->o));
    msg->o.nbytes  = sizeof(req) + req.recv_len;
    msg->o.ret_val = req.recv_len;
    return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + msg->o.nbytes);
}

int main(void)
{
    resmgr_attr_t       rattr;
    dispatch_t         *dpp = dispatch_create();
    dispatch_context_t *ctp;

    if (dpp == NULL) {
        perror("dispatch_create");
        return EXIT_FAILURE;
    }

    /* Start from the default behaviour of a file... */
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs,
                     _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.devctl = io_devctl;
    io_funcs.write  = io_write;

    /* ...and take over a name under /dev. */
    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);
    memset(&rattr, 0, sizeof(rattr));
    rattr.nparts_max   = 1;
    rattr.msg_max_size = 2048;
    if (resmgr_attach(dpp, &rattr, PATH, _FTYPE_ANY, 0,
                      &connect_funcs, &io_funcs, &attr) == -1) {
        perror(PATH);
        return EXIT_FAILURE;
    }

    /* Serve clients forever. */
    ctp = dispatch_context_alloc(dpp);
    while (ctp != NULL && (ctp = dispatch_block(ctp)) != NULL) {
        dispatch_handler(ctp);
    }
    perror("dispatch");
    return EXIT_FAILURE;
}
