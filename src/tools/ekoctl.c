/* Command-line front end of the control nodes in /dev/eko. */
#include "proto.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define MAX_NODES 8

typedef char node_t[16];

static int usage(void)
{
    (void)fprintf(stderr,
        "usage: ekoctl [-d device] COMMAND\n"
        "  status                 show every device\n"
        "  watch                  show every device, twice a second\n"
        "  fault TARGET KIND      inject a fault, optionally with rate=PCT count=N\n"
        "  clear [TARGET]         remove faults (all of them by default)\n"
        "  kill DEVICE            kill a device's driver; ekod restarts it\n"
        "TARGET: imu | temp | all (device i2c0), can (device can0)\n"
        "KIND:   delay US | hang MS | bitflip N | errno EIO|ETIMEDOUT|ENXIO|EBUSY\n"
        "        stuck (I2C only) | drop (CAN only)\n");
    return 2;
}

static void node_path(char *path, size_t size, const char *node)
{
    (void)snprintf(path, size, EKO_CTL_DIR "/%s", node);
}

/* Lists the control nodes, the supervisor's first. */
static size_t list_nodes(node_t *nodes)
{
    DIR           *dir = opendir(EKO_CTL_DIR);
    struct dirent *e;
    size_t         n = 0;

    if (dir == NULL) {
        return 0;
    }
    while ((e = readdir(dir)) != NULL && n < MAX_NODES) {
        if (e->d_name[0] == '.' || strlen(e->d_name) >= sizeof(node_t)) {
            continue;
        }
        (void)snprintf(nodes[n], sizeof(node_t), "%s", e->d_name);
        if (strcmp(nodes[n], EKO_SUPERVISOR) == 0 && n > 0) {
            memcpy(nodes[n], nodes[0], sizeof(node_t));
            (void)snprintf(nodes[0], sizeof(node_t), "%s", EKO_SUPERVISOR);
        }
        n++;
    }
    (void)closedir(dir);
    return n;
}

static int show(const char *node)
{
    char    path[64], buf[1024];
    ssize_t n;
    int     fd;

    node_path(path, sizeof(path), node);
    fd = open(path, O_RDONLY);
    if (fd == -1) {
        perror(path);
        return 1;
    }
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        (void)fwrite(buf, 1, (size_t)n, stdout);
    }
    (void)close(fd);
    return n < 0;
}

static int show_all(const char *device)
{
    node_t nodes[MAX_NODES];
    size_t n;
    int    rc = 0;

    if (device != NULL) {
        return show(device);
    }
    n = list_nodes(nodes);
    if (n == 0) {
        (void)fprintf(stderr, "ekoctl: no virtual device is running\n");
        return 1;
    }
    for (size_t i = 0; i < n; i++) {
        if (i > 0) {
            printf("\n");
        }
        rc |= show(nodes[i]);
    }
    return rc;
}

static int send_command(const char *node, const char *command)
{
    char path[64];
    int  fd, rc = 0;

    node_path(path, sizeof(path), node);
    fd = open(path, O_WRONLY);
    if (fd == -1) {
        perror(path);
        return 1;
    }
    if (write(fd, command, strlen(command)) == -1) {
        (void)fprintf(stderr, "ekoctl: %s: %s\n", node, strerror(errno));
        rc = 1;
    }
    (void)close(fd);
    return rc;
}

int main(int argc, char *argv[])
{
    const char *device = NULL;
    const char *verb, *arg;
    char        command[128];
    size_t      len = 0;
    int         opt, rc = 0;

    while ((opt = getopt(argc, argv, "d:")) != -1) {
        if (opt != 'd') {
            return usage();
        }
        device = optarg;
    }
    if (optind >= argc) {
        return usage();
    }
    verb = argv[optind];
    arg  = optind + 1 < argc ? argv[optind + 1] : NULL;

    if (strcmp(verb, "status") == 0) {
        return show_all(device);
    }
    if (strcmp(verb, "watch") == 0) {
        for (;;) {
            printf("\033[H\033[2J");
            rc = show_all(device);
            (void)fflush(stdout);
            (void)usleep(500000);
        }
    }

    for (int i = optind; i < argc; i++) {
        int w = snprintf(command + len, sizeof(command) - len, "%s%s", len ? " " : "",
                         argv[i]);

        if (w < 0 || (size_t)w >= sizeof(command) - len) {
            return usage();
        }
        len += (size_t)w;
    }

    if (strcmp(verb, "kill") == 0 && arg != NULL) {
        rc = send_command(EKO_SUPERVISOR, command);
    } else if (strcmp(verb, "fault") == 0 && arg != NULL) {
        if (device == NULL) {
            device = strcmp(arg, "can") == 0 ? "can0" : "i2c0";
        }
        rc = send_command(device, command);
    } else if (strcmp(verb, "clear") == 0) {
        node_t nodes[MAX_NODES];
        size_t n = 0;

        if (device == NULL && arg != NULL) {
            device = strcmp(arg, "can") == 0 ? "can0" : "i2c0";
        }
        if (device != NULL) {
            rc = send_command(device, command);
        } else {
            n = list_nodes(nodes);
        }
        for (size_t i = 0; i < n; i++) {
            if (strcmp(nodes[i], EKO_SUPERVISOR) != 0) {
                rc |= send_command(nodes[i], command);
            }
        }
    } else {
        return usage();
    }
    if (rc == 0) {
        printf("ok: %s\n", command);
    }
    return rc;
}
