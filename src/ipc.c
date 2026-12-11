#include "ipc.h"
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

int parse_word(const char *s, om_word *v)
{
    if (!s || !*s) return -1;
    om_word n = 0;
    for (; *s; ++s) {
        if (*s < '0' || *s > '9') return -1;
        unsigned digit = (unsigned)(*s - '0');
        if (n > (UINT32_MAX - digit) / 10) return -1;
        n = n * 10 + digit;
    }
    *v = n;
    return 0;
}

int parse_fd(const char *s)
{
    om_word fd;
    return parse_word(s, &fd) || fd > INT_MAX ? -1 : (int)fd;
}

int write_all(int fd, const void *data, size_t len)
{
    const char *p = data;
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int connect_daemon(void)
{
    const char *inherited = getenv("OM_CONTROL_FD");
    if (inherited) return dup(parse_fd(inherited));
    const char *path = getenv("OM_SOCKET");
    if (!path) path = OM_DEFAULT_SOCKET;
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (strlen(path) >= sizeof(addr.sun_path)) { errno = ENAMETOOLONG; return -1; }
    strcpy(addr.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0 && connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        int err = errno; close(fd); errno = err; return -1;
    }
    return fd;
}

int ipc_request(const char *line, char reply[OM_LINE])
{
    int fd = connect_daemon();
    if (fd < 0) return -1;
    struct timeval tv = {.tv_sec = 3};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    int rc = -1;
    if (write_all(fd, line, strlen(line)) || write_all(fd, "\n", 1)) goto out;
    for (size_t i = 0; i < OM_LINE - 1;) {
        ssize_t n = read(fd, reply + i, 1);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) goto out;
        if (!n) { errno = ECONNRESET; goto out; }
        if (reply[i] == '\n') { reply[i] = 0; rc = 0; goto out; }
        ++i;
    }
    errno = EMSGSIZE;
out:
    { int err = errno; close(fd); errno = err; }
    return rc;
}

int ipc_sample(struct sample *s)
{
    char buf[OM_LINE];
    if (ipc_request("show", buf)) return -1;
    int count = sscanf(buf, "OK rate=%u modulation=%u first=%u slots=%u generation=%u alarms=%u events=%u observed=%u rx_mdbm=%d osnr_mdb=%d",
        &s->rate, &s->modulation, &s->first, &s->slots, &s->generation,
        &s->alarms, &s->events, &s->observed, &s->rx_mdbm, &s->osnr_mdb);
    if (count != 10) { errno = EPROTO; return -1; }
    return 0;
}
