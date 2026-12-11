#include <sys/iofunc.h>    /* first: defines RESMGR_OCB_T for resmgr.h */

#include "ctlnode.h"

#include <errno.h>
#include <string.h>
#include <sys/resmgr.h>
#include <sys/stat.h>

static resmgr_connect_funcs_t connect_funcs;
static resmgr_io_funcs_t      io_funcs;
static iofunc_attr_t          attr;
static ctl_status_fn          status_fn;
static ctl_command_fn         command_fn;
static char                   text[CTL_STATUS_MAX];
static size_t                 text_len;

static int ctl_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    size_t offset, n;
    int    status = iofunc_read_verify(ctp, msg, ocb, NULL);

    if (status != EOK) {
        return status;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }
    if (ocb->offset == 0) {
        text_len = status_fn(text, sizeof(text));
    }
    offset = (size_t)ocb->offset;
    n = (size_t)_IO_READ_GET_NBYTES(msg);
    if (offset >= text_len) {
        n = 0;
    } else if (n > text_len - offset) {
        n = text_len - offset;
    }
    _IO_SET_READ_NBYTES(ctp, (long)n);
    if (n == 0) {
        return _RESMGR_NPARTS(0);
    }
    ocb->offset += (off_t)n;
    return _RESMGR_PTR(ctp, text + offset, n);
}

static int ctl_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
    char   line[128];
    size_t n;
    int    status = iofunc_write_verify(ctp, msg, ocb, NULL);

    if (status != EOK) {
        return status;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }
    n = (size_t)_IO_WRITE_GET_NBYTES(msg);
    if (n == 0 || n >= sizeof(line) ||
        resmgr_msgget(ctp, line, n, sizeof(msg->i)) != (ssize_t)n) {
        return EINVAL;
    }
    line[n] = '\0';
    status = command_fn(line);
    if (status != EOK) {
        return status;
    }
    _IO_SET_WRITE_NBYTES(ctp, (long)n);
    return _RESMGR_NPARTS(0);
}

int ctl_attach(dispatch_t *dpp, const char *path, ctl_status_fn status,
               ctl_command_fn command)
{
    resmgr_attr_t rattr;

    status_fn  = status;
    command_fn = command;
    memset(&rattr, 0, sizeof(rattr));
    rattr.nparts_max   = 1;
    rattr.msg_max_size = 2048;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs,
                     _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.read  = ctl_read;
    io_funcs.write = ctl_write;
    /* Only root may inject faults. */
    iofunc_attr_init(&attr, S_IFCHR | 0660, NULL, NULL);
    return resmgr_attach(dpp, &rattr, path, _FTYPE_ANY, 0, &connect_funcs,
                         &io_funcs, &attr) == -1 ? -1 : 0;
}
