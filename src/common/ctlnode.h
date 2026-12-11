/* A text control node: reading it shows a status, writing it runs a command. */
#ifndef EKO_CTLNODE_H
#define EKO_CTLNODE_H

#include <stddef.h>
#include <sys/dispatch.h>

#define CTL_STATUS_MAX 2048

/* Fills buf with at most size bytes and returns the length. */
typedef size_t (*ctl_status_fn)(char *buf, size_t size);

/* Runs a command (the buffer may be modified); returns EOK or an errno. */
typedef int (*ctl_command_fn)(char *line);

/* One node per process. Returns 0, or -1 with errno set. */
int ctl_attach(dispatch_t *dpp, const char *path, ctl_status_fn status,
               ctl_command_fn command);

#endif
