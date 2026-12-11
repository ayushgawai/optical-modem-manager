#ifndef MODEM_H
#define MODEM_H
#include <pthread.h>
#include <stddef.h>
#include "om_regs.h"
struct modem {
    /* ponytail: one lock guards bank, device and IRQ state; split it only if a
     * backend call ever blocks long enough to stall the CLI. */
    pthread_mutex_t lock;
    pthread_t irq_thread;
    struct om_bank sim;
    int device, wake[2], stop[2];
    om_word observed;
    int irq_failure;
};
int modem_open(struct modem *m, const char *device);
void modem_close(struct modem *m);
int modem_patch(struct modem *m, const struct om_config *cfg, unsigned fields);
int modem_fault(struct modem *m, om_word fault);
int modem_read(struct modem *m, struct om_bank *b, om_word *observed);
void dispatch(struct modem *m, const char *line, char *reply, size_t capacity);
#endif
