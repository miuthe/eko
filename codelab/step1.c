/* Codelab step 1: a program that owns a name under /dev. */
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
