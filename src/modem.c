#include "modem.h"
#include "om_model.h"
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/ioctl.h>
#endif

static int read_locked(struct modem *m, struct om_bank *b)
{
#ifdef __linux__
    if (m->device >= 0)
        return ioctl(m->device, OM_READ, b) < 0 ? -errno : 0;
#endif
    *b = m->sim;
    return 0;
}

static void *interrupts(void *arg)
{
    struct modem *m = arg;
    struct pollfd p[] = {{m->stop[0], POLLIN, 0},
                         {m->device >= 0 ? m->device : m->wake[0], POLLIN, 0}};
    for (;;) {
        int n = poll(p, 2, -1);
        if (n < 0 && errno == EINTR) continue;
        if (p[0].revents) return NULL;
        pthread_mutex_lock(&m->lock);
        int rc = n < 0 ? -errno : 0;
        if (!rc && !(p[1].revents & POLLIN)) rc = -EIO;
        if (!rc) {
#ifdef __linux__
            if (m->device >= 0) {
                if (ioctl(m->device, OM_ACK) < 0) rc = -errno;
            } else
#endif
            {
                char buf[256];
                while (read(m->wake[0], buf, sizeof(buf)) > 0) {}
            }
        }
        struct om_bank b;
        if (!rc) rc = read_locked(m, &b);
        if (!rc) m->observed = b.reg[OM_EVENTS];
        m->irq_failure = rc;
        pthread_mutex_unlock(&m->lock);
        if (rc) return NULL;
    }
}

static void release(struct modem *m)
{
    int fds[] = {m->device, m->wake[0], m->wake[1], m->stop[0], m->stop[1]};
    for (size_t i = 0; i < sizeof(fds)/sizeof(*fds); ++i)
        if (fds[i] >= 0) close(fds[i]);
    pthread_mutex_destroy(&m->lock);
}

int modem_open(struct modem *m, const char *device)
{
    memset(m, 0, sizeof(*m));
    m->device = m->wake[0] = m->wake[1] = m->stop[0] = m->stop[1] = -1;
    int rc = pthread_mutex_init(&m->lock, NULL);
    if (rc) return -rc;
    if (device) {
#ifdef __linux__
        m->device = open(device, O_RDWR | O_CLOEXEC);
        if (m->device < 0) goto fail;
#else
        errno = ENOTSUP;
        goto fail;
#endif
    } else {
        om_reset(&m->sim);
        if (pipe(m->wake) < 0 ||
            fcntl(m->wake[0], F_SETFL, O_NONBLOCK) < 0 ||
            fcntl(m->wake[1], F_SETFL, O_NONBLOCK) < 0) goto fail;
    }
    struct om_bank initial;
    rc = read_locked(m, &initial);
    if (rc) { release(m); return rc; }
    m->observed = initial.reg[OM_EVENTS];
    if (pipe(m->stop) < 0) goto fail;
    rc = pthread_create(&m->irq_thread, NULL, interrupts, m);
    if (rc) { release(m); return -rc; }
    return 0;
fail:
    rc = -errno;
    release(m);
    return rc;
}

void modem_close(struct modem *m)
{
    close(m->stop[1]); /* HUP also wakes the worker. */
    m->stop[1] = -1;
    pthread_join(m->irq_thread, NULL);
    release(m);
}

static void signal_change(struct modem *m, om_word before)
{
    if (m->sim.reg[OM_EVENTS] != before) {
        ssize_t n;
        do { n = write(m->wake[1], "!", 1); } while (n < 0 && errno == EINTR);
        /* A full pipe already holds a wakeup. */
    }
}

int modem_patch(struct modem *m, const struct om_config *cfg, unsigned fields)
{
    pthread_mutex_lock(&m->lock);
    struct om_bank b;
    int rc = read_locked(m, &b);
    if (!rc) {
        struct om_config c = {
            fields & 1 ? cfg->rate : b.reg[OM_RATE],
            fields & 2 ? cfg->modulation : b.reg[OM_MOD],
            fields & 4 ? cfg->first : b.reg[OM_FIRST],
            fields & 8 ? cfg->slots : b.reg[OM_SLOTS]
        };
#ifdef __linux__
        if (m->device >= 0)
            rc = ioctl(m->device, OM_APPLY, &c) < 0 ? -errno : 0;
        else
#endif
        {
            rc = om_commit(&m->sim, &c);
            signal_change(m, b.reg[OM_EVENTS]);
        }
    }
    pthread_mutex_unlock(&m->lock);
    return rc;
}

int modem_fault(struct modem *m, om_word fault)
{
    pthread_mutex_lock(&m->lock);
    int rc;
#ifdef __linux__
    if (m->device >= 0)
        rc = ioctl(m->device, OM_INJECT, &fault) < 0 ? -errno : 0;
    else
#endif
    {
        om_word before = m->sim.reg[OM_EVENTS];
        rc = om_fault_set(&m->sim, fault);
        signal_change(m, before);
    }
    pthread_mutex_unlock(&m->lock);
    return rc;
}

int modem_read(struct modem *m, struct om_bank *b, om_word *observed)
{
    pthread_mutex_lock(&m->lock);
    int rc = m->irq_failure ? m->irq_failure : read_locked(m, b);
    *observed = m->observed;
    pthread_mutex_unlock(&m->lock);
    return rc;
}
