#include "modem.h"
#include "ipc.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

enum { MAX_CLIENTS = 32 };
struct client { char line[OM_LINE]; size_t used; };
static volatile sig_atomic_t stopping;
static void stop(int sig) { (void)sig; stopping = 1; }

static int listen_local(const char *path)
{
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (strlen(path) >= sizeof(addr.sun_path)) { errno = ENAMETOOLONG; return -1; }
    strcpy(addr.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    mode_t mask = umask(0177);
    int rc = bind(fd, (struct sockaddr *)&addr, sizeof(addr));
    umask(mask);
    if (!rc && listen(fd, MAX_CLIENTS) < 0) { unlink(path); rc = -1; }
    if (rc < 0) { int err = errno; close(fd); errno = err; return -1; }
    return fd;
}

/* Nonblocking client sockets: a peer that cannot take its short reply is dropped. */
static int serve(struct modem *m, int fd, struct client *c)
{
    char chunk[OM_LINE], reply[OM_LINE];
    ssize_t n = read(fd, chunk, sizeof(chunk));
    if (n < 0 && (errno == EINTR || errno == EAGAIN)) return 0;
    if (n <= 0) return -1;
    for (ssize_t i = 0; i < n; ++i) {
        if (chunk[i] == '\n') {
            c->line[c->used] = 0;
            dispatch(m, c->line, reply, sizeof(reply) - 1);
            strcat(reply, "\n");
            if (write_all(fd, reply, strlen(reply))) return -1;
            c->used = 0;
        } else {
            if (!chunk[i] || c->used == sizeof(c->line)-1) return -1;
            c->line[c->used++] = chunk[i];
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    struct pollfd p[MAX_CLIENTS + 1];
    struct client clients[MAX_CLIENTS + 1] = {0};
    for (int i = 0; i <= MAX_CLIENTS; ++i)
        p[i] = (struct pollfd){.fd = -1, .events = POLLIN};
    const char *path = getenv("OM_SOCKET"), *device = NULL;
    if (!path) path = OM_DEFAULT_SOCKET;
    int inherited = 0;
    for (int i = 1; i < argc; i += 2) {
        if (i + 1 >= argc) goto usage;
        if (!strcmp(argv[i], "--socket")) path = argv[i+1];
        else if (!strcmp(argv[i], "--device")) device = argv[i+1];
        else if (!strcmp(argv[i], "--fd") && inherited < MAX_CLIENTS) {
            int fd = parse_fd(argv[i+1]);
            if (fd < 0 || fcntl(fd, F_SETFL, O_NONBLOCK) < 0) goto usage;
            p[++inherited].fd = fd;
        } else goto usage;
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, stop);
    signal(SIGTERM, stop);
    struct modem m;
    int rc = modem_open(&m, device);
    if (rc) { errno = -rc; perror("register backend"); return 1; }
    if (!inherited && (p[0].fd = listen_local(path)) < 0) {
        perror("listen"); modem_close(&m); return 1;
    }
    while (!stopping) {
        int n = poll(p, MAX_CLIENTS + 1, 200);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { perror("poll"); rc = 1; break; }
        if (p[0].revents & POLLIN) {
            int fd = accept(p[0].fd, NULL, NULL);
            if (fd >= 0) {
                int i = 1;
                while (i <= MAX_CLIENTS && p[i].fd >= 0) ++i;
                if (i > MAX_CLIENTS || fcntl(fd, F_SETFL, O_NONBLOCK) < 0) close(fd);
                else p[i].fd = fd;
            }
        }
        int live = 0;
        for (int i = 1; i <= MAX_CLIENTS; ++i) {
            if (p[i].fd < 0) continue;
            if (p[i].revents && serve(&m, p[i].fd, &clients[i])) {
                close(p[i].fd); p[i].fd = -1; clients[i].used = 0;
            } else ++live;
        }
        if (inherited && !live) break;
    }
    for (int i = 0; i <= MAX_CLIENTS; ++i) if (p[i].fd >= 0) close(p[i].fd);
    if (!inherited) unlink(path);
    modem_close(&m);
    return rc != 0;
usage:
    fputs("usage: modemd [--device /dev/om-sim] [--socket PATH | --fd FD ...]\n", stderr);
    return 2;
}
