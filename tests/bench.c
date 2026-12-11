/* Sanity benchmark against the user-space register simulator:
 *   1. locked config commits + reads from 4 threads,
 *   2. fault-injection -> interrupt-thread acknowledgement latency,
 *   3. CLI-protocol round trips through a real modemd over a socketpair. */
#include "ipc.h"
#include "modem.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { THREADS = 4, OPS = 250000, IRQS = 1000, ROUNDS = 2000 };

static double now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static int cmp(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void *commits(void *arg)
{
    struct modem *m = arg;
    for (int i = 0; i < OPS; ++i) {
        struct om_config c = i & 1 ? (struct om_config){400, 16, 0, 16}
                                   : (struct om_config){100, 4, (om_word)(i % 13), 4};
        struct om_bank b;
        om_word observed;
        if (modem_patch(m, &c, 15) || modem_read(m, &b, &observed)) abort();
    }
    return NULL;
}

static int ipc_rounds(const char *modemd)
{
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        char fd[16];
        close(sv[0]);
        snprintf(fd, sizeof(fd), "%d", sv[1]);
        execl(modemd, modemd, "--fd", fd, (char *)NULL);
        _exit(127);
    }
    close(sv[1]);
    char fd[16], reply[OM_LINE];
    snprintf(fd, sizeof(fd), "%d", sv[0]);
    setenv("OM_CONTROL_FD", fd, 1);
    double *lat = malloc(ROUNDS * sizeof(*lat));
    int rc = pid < 0 || !lat ? -1 : 0;
    for (int i = 0; !rc && i < ROUNDS; ++i) {
        double t = now_us();
        rc = ipc_request(i & 1 ? "set 200 qam16 0 8" : "show", reply);
        lat[i] = now_us() - t;
    }
    close(sv[0]);
    int status = 0;
    if (pid > 0) waitpid(pid, &status, 0);
    if (!rc && !status) {
        qsort(lat, ROUNDS, sizeof(*lat), cmp);
        printf("ipc round trips   : %d requests  p50 %.1f us  p99 %.1f us\n",
               ROUNDS, lat[ROUNDS / 2], lat[ROUNDS * 99 / 100]);
    }
    free(lat);
    return rc || status ? -1 : 0;
}

int main(int argc, char **argv)
{
    struct modem m;
    if (modem_open(&m, NULL)) return 1;

    pthread_t t[THREADS];
    double start = now_us();
    for (int i = 0; i < THREADS; ++i) pthread_create(&t[i], NULL, commits, &m);
    for (int i = 0; i < THREADS; ++i) pthread_join(t[i], NULL);
    double secs = (now_us() - start) / 1e6;
    printf("locked commits    : %d threads x %d commit+read  %.2f s  %.0f ops/s\n",
           THREADS, OPS, secs, THREADS * OPS * 2 / secs);

    static double lat[IRQS];
    for (int i = 0; i < IRQS; ++i) {
        double t0 = now_us();
        modem_fault(&m, i & 1 ? OM_LINK_UP : OM_LINK_DOWN);
        for (;;) {
            struct om_bank b;
            om_word observed;
            if (modem_read(&m, &b, &observed)) return 1;
            if (observed == b.reg[OM_EVENTS]) break;
        }
        lat[i] = now_us() - t0;
    }
    qsort(lat, IRQS, sizeof(*lat), cmp);
    printf("alarm irq latency : %d link transitions  p50 %.1f us  p99 %.1f us\n",
           IRQS, lat[IRQS / 2], lat[IRQS * 99 / 100]);
    modem_close(&m);

    if (argc > 1 && ipc_rounds(argv[1])) { fputs("ipc benchmark failed\n", stderr); return 1; }
    return 0;
}
